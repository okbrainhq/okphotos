package storage

import (
	"bytes"
	"context"
	"crypto/sha256"
	"encoding/hex"
	"errors"
	"fmt"
	"io"
	"os"
	"path/filepath"
	"time"

	"okphotos/internal/cache"
	"okphotos/internal/catalog"
	"okphotos/internal/fsx"
	"okphotos/internal/server/events"
	"okphotos/internal/sqlite"
)

// The state machines of STORAGE.md section 8. Each step function does the step's work on the
// root (first checking whether the effect already exists) and then records the result and the
// next step in one catalog transaction (Engine.advance). A crash between the two replays the
// step, which finds its effect and moves on.

func (e *Engine) step(op *Op) error {
	if IsRepairKind(op.Kind) {
		return e.stepRepair(op)
	}
	var a asset
	err := e.cat.View(bg, func(conn *sqlite.Conn) error {
		var err error
		a, err = loadAsset(conn, op.assetID())
		return err
	})
	if errors.Is(err, errNoAsset) {
		return permanent(CodeSourceGone, "the asset of this operation no longer exists")
	}
	if err != nil {
		return err
	}
	switch op.Kind {
	case KindStore:
		return e.stepStore(op, &a)
	case KindPromote, KindDemote:
		return e.stepTier(op, &a)
	case KindMove:
		e.trashMu.RLock()
		defer e.trashMu.RUnlock()
		return e.stepMove(op, &a)
	case KindTrash:
		e.trashMu.RLock()
		defer e.trashMu.RUnlock()
		return e.stepTrash(op, &a)
	case KindSidecarPut:
		return e.stepSidecarPut(op, &a)
	}
	return permanent(CodeInternal, "no executor for kind %q", op.Kind)
}

func (e *Engine) root(role string) (fsx.Volume, error) {
	v, ok := e.roots[role]
	if !ok {
		return nil, permanent(CodeInternal, "no root with role %q", role)
	}
	return v, nil
}

func mkdirParent(root fsx.Volume, rel string) error {
	if dir, _ := splitRel(rel); dir != "" {
		return root.MkdirAll(dir)
	}
	return nil
}

func (e *Engine) assetsEvent(reason string, a *asset) {
	e.pub.Publish(events.Assets(reason, []int64{a.ID}, []int64{a.FolderID}))
}

// ctxReader makes a transfer stop when the engine does: fsx.Put then fails, removes its temp
// file, and the step is replayed by the next Start.
type ctxReader struct {
	ctx context.Context
	r   io.Reader
}

func (c *ctxReader) Read(p []byte) (int, error) {
	if err := c.ctx.Err(); err != nil {
		return 0, err
	}
	return c.r.Read(p)
}

// ctxDiscard is io.Discard that stops with the engine (verify reads a whole original).
type ctxDiscard struct{ ctx context.Context }

func (c ctxDiscard) Write(p []byte) (int, error) {
	if err := c.ctx.Err(); err != nil {
		return 0, err
	}
	return len(p), nil
}

// capturedTime is the mtime given to a stored original: the capture time, best effort
// (STORAGE.md 2). Nothing depends on it.
func capturedTime(a *asset) time.Time {
	if a.CapturedAt == "" {
		return time.Time{}
	}
	if a.CapturedOffset != "" {
		if t, err := time.Parse(catalog.CapturedLayout+"Z07:00", a.CapturedAt+a.CapturedOffset); err == nil {
			return t
		}
	}
	t, err := time.ParseInLocation(catalog.CapturedLayout, a.CapturedAt, time.Local)
	if err != nil {
		return time.Time{}
	}
	return t
}

// ---- shared steps of store, promote and demote ----------------------------------------------

// putOriginal is the `put` step. Already done when the destination exists with the asset's
// size (verify then decides whether it really is the asset). A destination with another size is
// a foreign file: it is never overwritten.
func (e *Engine) putOriginal(op *Op, root fsx.Volume, dst string, a *asset, open func() (*os.File, error)) error {
	if err := root.RemovePart(op.ID, dst); err != nil {
		return err
	}
	size, _, err := root.Stat(dst)
	switch {
	case err == nil && size == a.Size:
		return e.advance(op, StepVerify, func(n *Op) { n.detail.Wrote = false }, nil)
	case err == nil:
		return permanent(CodeDestExists, "%s:%s exists with %d bytes (the asset has %d); it is not overwritten", root.Role(), dst, size, a.Size)
	case !errors.Is(err, fsx.ErrNotExist):
		return err
	}
	f, err := open()
	if err != nil {
		return err
	}
	defer f.Close()
	fi, err := f.Stat()
	if err != nil {
		return err
	}
	if fi.Size() != a.Size {
		return permanent(CodeHashMismatch, "the local copy %s has %d bytes, the asset has %d", f.Name(), fi.Size(), a.Size)
	}
	if err := root.PutPart(op.ID, dst, &ctxReader{e.ctx, f}, a.Size, capturedTime(a)); err != nil {
		return err
	}
	return e.advance(op, StepVerify, func(n *Op) { n.detail.Wrote = true }, nil)
}

// verifyOriginal is the `verify` step (STORAGE.md 5.4): the destination is read back and
// compared with the asset's SHA-256 and size (or only its size, with the setting verify=size).
//
// This is where a write that the mount acknowledged and then lost is caught, with the source
// still in place: a copy that vanished sends the operation back to `put`; a copy that this
// operation wrote and that now reads differently is moved aside into the trash directory and
// written again (onBadWrite says from which step, after dropping whatever local copy fed it).
// A mismatching file that this operation did not write is a name collision with a foreign
// file: a permanent error, the file is not touched.
func (e *Engine) verifyOriginal(op *Op, root fsx.Volume, dst string, a *asset, onBadWrite func() (string, error)) error {
	err := verifyCopy(e.ctx, root, dst, e.settings().Verify, a)
	switch {
	case err == nil:
		return e.advance(op, StepCommit, nil, nil)
	case errors.Is(err, fsx.ErrNotExist):
		return &opErr{class: fsx.ClassRetryable, code: CodeHashMismatch, back: StepPut,
			msg: fmt.Sprintf("the copy at %s:%s vanished after a clean write; writing it again", root.Role(), dst),
			mut: func(n *Op) { n.detail.Wrote = false }}
	case errors.Is(err, fsx.ErrMismatch):
		if !op.detail.Wrote {
			return permanent(CodeDestExists, "a different file is already at %s:%s; it is not overwritten (%v)", root.Role(), dst, err)
		}
		if qerr := e.quarantine(root, dst, op); qerr != nil {
			return qerr
		}
		back, berr := onBadWrite()
		if berr != nil {
			return berr
		}
		return &opErr{class: fsx.ClassRetryable, code: CodeHashMismatch, back: back,
			msg: fmt.Sprintf("the copy written to %s:%s does not read back correctly (%v); writing it again", root.Role(), dst, err),
			mut: func(n *Op) { n.detail.Wrote = false }}
	}
	return err
}

func verifyCopy(ctx context.Context, root fsx.Volume, rel string, mode fsx.VerifyMode, a *asset) error {
	if mode == fsx.VerifySize {
		return fsx.Verify(root, rel, mode, a.SHA, a.Size)
	}
	got, n, err := fsx.Hash(ctx, root, rel, ctxDiscard{ctx})
	if err != nil {
		return err
	}
	if n != a.Size || got != a.SHA {
		return fmt.Errorf("%w: %s has %d bytes and sha256 %x, want %d bytes and %x", fsx.ErrMismatch, rel, n, got[:8], a.Size, a.SHA[:8])
	}
	return nil
}

// quarantine moves a bad copy that this operation wrote out of the way, into the trash
// directory of the same root. It is never deleted here: Empty trash does that.
func (e *Engine) quarantine(root fsx.Volume, rel string, op *Op) error {
	target := fsx.TrashPath(rel, op.CreatedAt) + fmt.Sprintf(".bad-%d-%d", op.ID, op.Attempts)
	if err := mkdirParent(root, target); err != nil {
		return err
	}
	err := root.Rename(rel, target)
	if err == nil || errors.Is(err, fsx.ErrNotExist) {
		return nil
	}
	if errors.Is(err, fsx.ErrExists) {
		// A replay of the same attempt: the earlier bad copy is already there.
		target += fmt.Sprintf("-%d", e.clock.Now().UnixNano())
		if err = root.Rename(rel, target); err == nil || errors.Is(err, fsx.ErrNotExist) {
			return nil
		}
	}
	return err
}

// putSidecar writes the sidecar at rel, or leaves none when the metadata is all default. A
// sidecar that is already there is removed first: it cannot be tied to a recorded revision
// (STORAGE.md 8.3).
func putSidecar(op *Op, root fsx.Volume, rel string, body []byte) error {
	if err := root.RemovePart(op.ID, rel); err != nil {
		return err
	}
	if err := root.Remove(rel); err != nil {
		return err
	}
	if body == nil {
		return nil
	}
	if err := root.PutPart(op.ID, rel, bytes.NewReader(body), int64(len(body)), time.Time{}); err != nil {
		return err
	}
	size, _, err := root.Stat(rel)
	switch {
	case errors.Is(err, fsx.ErrNotExist):
		return retryable(CodeHashMismatch, "the sidecar %s:%s vanished after a clean write", root.Role(), rel)
	case err != nil:
		return err
	case size != int64(len(body)):
		return retryable(CodeHashMismatch, "the sidecar %s:%s has %d bytes after a clean write of %d", root.Role(), rel, size, len(body))
	}
	return nil
}

// ---- store (STORAGE.md 8.1) -----------------------------------------------------------------

func (e *Engine) inboxFile(op *Op) string {
	return filepath.Join(e.inbox, filepath.FromSlash(op.srcPath()))
}

func (e *Engine) stepStore(op *Op, a *asset) error {
	root := e.roots[RootWorking]
	dst := op.dstPath()
	switch op.Step {
	case StepMkdir:
		// Nobody reviewed this destination: follow the folder if it was renamed meanwhile.
		if a.Tier == "" {
			dst = a.WantPath
		}
		if err := mkdirParent(root, dst); err != nil {
			return err
		}
		return e.advance(op, StepPut, func(n *Op) { n.Dst = &Loc{Root: RootWorking, Path: dst} }, nil)

	case StepPut:
		return e.putOriginal(op, root, dst, a, func() (*os.File, error) {
			f, err := os.Open(e.inboxFile(op))
			if errors.Is(err, os.ErrNotExist) {
				return nil, permanent(CodeSourceGone, "the inbox copy %s is missing", op.srcPath())
			}
			return f, err
		})

	case StepVerify:
		return e.verifyOriginal(op, root, dst, a, func() (string, error) {
			// The copy we wrote is bad. If the inbox copy itself no longer hashes to the
			// asset, writing it again cannot help.
			sum, err := hashFile(e.ctx, e.inboxFile(op))
			if err != nil {
				return "", err
			}
			if sum != a.SHA {
				return "", permanent(CodeHashMismatch, "the inbox copy %s no longer matches its SHA-256", op.srcPath())
			}
			return StepPut, nil
		})

	case StepCommit:
		// The commit point: from here on the working root holds the verified copy.
		err := e.advance(op, StepUnpin, nil, func(tx *catalog.Tx, n *Op) error {
			if err := tx.Conn().Exec(`UPDATE assets SET tier = 'working', stored_path = ?, stored_verified_at = ?,
				local_state = 'cached' WHERE id = ? AND tier = ''`, dst, catalog.FormatTime(tx.Now()), a.ID); err != nil {
				return err
			}
			return tx.Conn().Exec(`UPDATE assets SET tier = 'working', local_state = 'cached' WHERE copy_of = ?`, a.ID)
		})
		if err == nil {
			e.assetsEvent(events.ReasonStorage, a)
		}
		return err

	case StepUnpin:
		return e.storeUnpin(op, root, dst, a)
	}
	return permanent(CodeInternal, "store has no step %q", op.Step)
}

// storeUnpin lets go of the inbox copy: it becomes the cache copy, or is removed when the
// originals cap has no room (STORAGE.md 6). Before that, the stored copy is looked at once
// more (exists, size), as the release phase of a promote does: if the mount lost it since
// verify, the commit is taken back and the file is written again from the inbox copy, which is
// still there.
func (e *Engine) storeUnpin(op *Op, root fsx.Volume, dst string, a *asset) error {
	inbox := e.inboxFile(op)
	_, serr := os.Stat(inbox)
	if serr != nil && !errors.Is(serr, os.ErrNotExist) {
		return serr
	}
	key := originalKey(a)
	local := "cached"
	if serr != nil {
		// Already moved by an earlier run of this step.
		if !e.cache.Contains(cache.Originals, key) {
			local = "none"
		}
	} else {
		size, _, err := root.Stat(dst)
		if err != nil && !errors.Is(err, fsx.ErrNotExist) {
			return err
		}
		if err != nil || size != a.Size {
			if err == nil && op.detail.Wrote {
				if qerr := e.quarantine(root, dst, op); qerr != nil {
					return qerr
				}
			}
			// Take the commit back in one transaction, then retry from `put` with backoff.
			n := *op
			n.Step, n.detail = StepPut, opDetail{}
			if err := e.save(op, n, func(tx *catalog.Tx, _ *Op) error {
				if err := tx.Conn().Exec(`UPDATE assets SET tier = '', stored_path = '', stored_verified_at = NULL,
					local_state = 'inbox' WHERE id = ? AND tier = 'working' AND stored_path = ?`, a.ID, dst); err != nil {
					return err
				}
				return tx.Conn().Exec(`UPDATE assets SET tier = '', local_state = 'inbox' WHERE copy_of = ?`, a.ID)
			}); err != nil {
				return err
			}
			e.assetsEvent(events.ReasonStorage, a)
			return retryable(CodeHashMismatch, "the stored copy %s:%s was lost after it was verified; storing it again from the inbox", root.Role(), dst)
		}
		_, err = e.cache.Adopt(inbox, key)
		switch {
		case err == nil:
		case errors.Is(err, cache.ErrNoRoom), errors.Is(err, cache.ErrHashMismatch):
			// No room under the cap (or the inbox copy went bad after the root copy was
			// verified): the inbox copy is simply removed.
			if rerr := os.Remove(inbox); rerr != nil && !errors.Is(rerr, os.ErrNotExist) {
				return rerr
			}
			local = "none"
		default:
			return err
		}
		if dir := filepath.Dir(inbox); dir != e.inbox {
			_ = os.Remove(dir) // best effort: drops the empty inbox/<import-id>/ once drained
		}
	}
	err := e.advance(op, StepUnpin, func(n *Op) { n.State = StateDone }, func(tx *catalog.Tx, _ *Op) error {
		if err := tx.Conn().Exec("UPDATE assets SET local_state = ? WHERE id = ? AND tier <> ''", local, a.ID); err != nil {
			return err
		}
		return tx.Conn().Exec("UPDATE assets SET local_state = ? WHERE copy_of = ?", local, a.ID)
	})
	if err == nil {
		e.assetsEvent(events.ReasonStorage, a)
	}
	return err
}

func hashFile(ctx context.Context, path string) ([32]byte, error) {
	var sum [32]byte
	f, err := os.Open(path)
	if err != nil {
		return sum, err
	}
	defer f.Close()
	h := sha256.New()
	if _, err := io.Copy(h, &ctxReader{ctx, f}); err != nil {
		return sum, err
	}
	copy(sum[:], h.Sum(nil))
	return sum, nil
}

// ---- promote and demote (STORAGE.md 8.2) ----------------------------------------------------

func originalKey(a *asset) cache.Key {
	return cache.Key{SHA: hex.EncodeToString(a.SHA[:]), Ext: OriginalExt(a.Name)}
}

// localCopy returns the pinned local copy of the asset, fetching it from the source root on a
// cache miss (one sequential pass, hash checked by the cache). The pin lives in e.pins until
// the copy phase of the operation ends; after a restart it is simply taken again.
func (e *Engine) localCopy(op *Op, a *asset) (*cache.Handle, error) {
	key := originalKey(a)
	e.mu.Lock()
	h := e.pins[op.ID]
	e.mu.Unlock()
	if h != nil && e.cache.Contains(cache.Originals, key) {
		return h, nil
	}
	src, err := e.root(op.srcRoot())
	if err != nil {
		return nil, err
	}
	nh, err := e.cache.GetOrFetch(e.ctx, cache.Originals, key, func(ctx context.Context, w io.Writer) error {
		_, _, err := src.Fetch(op.srcPath(), &ctxWriter{ctx, w})
		return err
	})
	if err != nil {
		if errors.Is(err, cache.ErrHashMismatch) {
			return nil, permanent(CodeHashMismatch, "the copy at %s:%s does not match the asset's SHA-256; it needs verify (%v)", op.srcRoot(), op.srcPath(), err)
		}
		return nil, err
	}
	e.mu.Lock()
	old := e.pins[op.ID]
	e.pins[op.ID] = nh
	e.mu.Unlock()
	if old != nil {
		old.Release()
	}
	return nh, nil
}

type ctxWriter struct {
	ctx context.Context
	w   io.Writer
}

func (c *ctxWriter) Write(p []byte) (int, error) {
	if err := c.ctx.Err(); err != nil {
		return 0, err
	}
	return c.w.Write(p)
}

func (e *Engine) stepTier(op *Op, a *asset) error {
	srcRoot, err := e.root(op.srcRoot())
	if err != nil {
		return err
	}
	dstRoot, err := e.root(op.dstRoot())
	if err != nil {
		return err
	}
	src, dst := op.srcPath(), op.dstPath()
	switch op.Step {
	case StepLocal:
		if _, err := e.localCopy(op, a); err != nil {
			return err
		}
		return e.advance(op, StepMkdir, nil, func(tx *catalog.Tx, _ *Op) error {
			return tx.Conn().Exec("UPDATE assets SET local_state = 'cached' WHERE id = ? AND local_state = 'none'", a.ID)
		})

	case StepMkdir:
		if err := mkdirParent(dstRoot, dst); err != nil {
			return err
		}
		return e.advance(op, StepPut, nil, nil)

	case StepPut:
		return e.putOriginal(op, dstRoot, dst, a, func() (*os.File, error) {
			h, err := e.localCopy(op, a)
			if err != nil {
				return nil, err
			}
			return h.Open()
		})

	case StepVerify:
		return e.verifyOriginal(op, dstRoot, dst, a, func() (string, error) {
			// The copy we wrote is bad: do not trust the local copy that fed it either. The
			// next attempt fetches the source again and checks its hash.
			e.releasePin(op.ID)
			if err := e.cache.Remove(cache.Originals, originalKey(a)); err != nil && !errors.Is(err, cache.ErrPinned) {
				return "", err
			}
			return StepLocal, nil
		})

	case StepCommit:
		// THE COMMIT POINT (I2). The destination copy is verified; this transaction makes it
		// the asset's copy. The old location stays in ops.src for the release phase. There is
		// no sidecar beside the new copy yet: sidecar_rev_stored says so (the current revision
		// when the metadata is all default and needs none, otherwise 0), so a sidecar that the
		// `sidecar` step never manages to write shows up in the plan.
		err := e.advance(op, StepSidecar, nil, func(tx *catalog.Tx, n *Op) error {
			cur, err := loadAsset(tx.Conn(), a.ID)
			if err != nil {
				return err
			}
			if cur.Tier == op.dstRoot() && cur.StoredPath == dst {
				n.detail.Committed = true
				return nil // already committed
			}
			if cur.Tier != op.srcRoot() || cur.StoredPath != src {
				return permanent(CodeInternal, "the asset is at %s:%s, not at %s:%s where this %s started", cur.Tier, cur.StoredPath, op.srcRoot(), src, op.Kind)
			}
			n.detail.Committed = true
			n.detail.PrevSidecarRev = cur.SidecarRevStored
			var rev int64
			if cur.metaDefault() {
				rev = cur.MetaRev
			}
			if err := tx.Conn().Exec(`UPDATE assets SET tier = ?, stored_path = ?, stored_verified_at = ?, sidecar_rev_stored = ?
				WHERE id = ?`, op.dstRoot(), dst, catalog.FormatTime(tx.Now()), rev, a.ID); err != nil {
				return err
			}
			return tx.Conn().Exec(`UPDATE assets SET tier = ? WHERE copy_of = ?`, op.dstRoot(), a.ID)
		})
		if err == nil {
			e.assetsEvent(events.ReasonStorage, a)
		}
		return err

	case StepSidecar:
		var built builtSidecar
		if err := e.cat.View(bg, func(conn *sqlite.Conn) error {
			var err error
			built, err = buildSidecar(conn, a.ID, e.clock.Now())
			return err
		}); err != nil {
			return err
		}
		if err := putSidecar(op, dstRoot, SidecarName(dst), built.json); err != nil {
			return err
		}
		err := e.advance(op, StepRecheck, nil, func(tx *catalog.Tx, _ *Op) error {
			return tx.Conn().Exec("UPDATE assets SET sidecar_rev_stored = ? WHERE id = ?", built.rev, a.ID)
		})
		if err == nil {
			// The copy phase of this operation is over; the local copy is no longer needed.
			e.releasePin(op.ID)
			if !e.cache.Contains(cache.Originals, originalKey(a)) {
				_ = e.cat.Update(bg, func(tx *catalog.Tx) error {
					return tx.Conn().Exec("UPDATE assets SET local_state = 'none' WHERE id = ? AND local_state = 'cached'", a.ID)
				})
			}
		}
		return err

	case StepRecheck:
		// Phase 2 begins: every copy of the batch is done. Look at the destination again
		// before the only other copy goes away.
		size, _, err := dstRoot.Stat(dst)
		if err != nil && !errors.Is(err, fsx.ErrNotExist) {
			return err
		}
		if err == nil && size == a.Size {
			return e.advance(op, StepRelease, nil, nil)
		}
		what := "is missing"
		if err == nil {
			what = fmt.Sprintf("has %d bytes instead of %d", size, a.Size)
		}
		return e.takeBack(op, a, dstRoot, err == nil, fmt.Sprintf("the copy at %s:%s %s; the source at %s:%s stays", op.dstRoot(), dst, what, op.srcRoot(), src))

	case StepRelease:
		// I2: the source goes only now, after the destination was verified, the commit that
		// records it is durable, and the destination was re-checked.
		if a.Tier != op.dstRoot() || a.StoredPath != dst || !op.detail.Committed {
			return permanent(CodeInternal, "refusing to release %s:%s: the catalog does not record the copy at %s:%s", op.srcRoot(), src, op.dstRoot(), dst)
		}
		if err := srcRoot.Remove(src); err != nil {
			return err
		}
		if err := srcRoot.Remove(SidecarName(src)); err != nil {
			return err
		}
		return e.advance(op, StepDone, nil, nil)

	case StepDone:
		e.releasePin(op.ID)
		localNone := !e.cache.Contains(cache.Originals, originalKey(a))
		return e.advance(op, StepDone, func(n *Op) { n.State = StateDone }, func(tx *catalog.Tx, _ *Op) error {
			if !localNone {
				return nil
			}
			return tx.Conn().Exec("UPDATE assets SET local_state = 'none' WHERE id = ? AND local_state = 'cached'", a.ID)
		})
	}
	return permanent(CodeInternal, "%s has no step %q", op.Kind, op.Step)
}

// takeBack is the failed recheck of STORAGE.md 8.2: the destination copy is gone or wrong
// although it was verified. The source was never touched, so the catalog is put back to it and
// the operation stops as failed, at its first step (a retry copies again). The asset loses its
// verification time, which flags it for verify.
func (e *Engine) takeBack(op *Op, a *asset, dstRoot fsx.Volume, present bool, msg string) error {
	if present && op.detail.Wrote {
		if err := e.quarantine(dstRoot, op.dstPath(), op); err != nil {
			return err
		}
	}
	// The sidecar this operation wrote beside the lost copy is of no use; best effort.
	_ = dstRoot.Remove(SidecarName(op.dstPath()))
	n := *op
	prev := op.detail.PrevSidecarRev
	n.Step, n.State, n.detail, n.NextTryAt = StepLocal, StateFailed, opDetail{}, nil
	n.LastError = &OpError{Code: CodeHashMismatch, Message: msg}
	if err := e.save(op, n, func(tx *catalog.Tx, _ *Op) error {
		if err := tx.Conn().Exec(`UPDATE assets SET tier = ?, stored_path = ?, stored_verified_at = NULL, sidecar_rev_stored = ?
			WHERE id = ? AND tier = ? AND stored_path = ?`, op.srcRoot(), op.srcPath(), prev, a.ID, op.dstRoot(), op.dstPath()); err != nil {
			return err
		}
		return tx.Conn().Exec(`UPDATE assets SET tier = ? WHERE copy_of = ?`, op.srcRoot(), a.ID)
	}); err != nil {
		return err
	}
	e.logf("storage: %s: %s", op, msg)
	e.assetsEvent(events.ReasonStorage, a)
	return nil
}

// ---- move and trash (STORAGE.md 8.5, 8.4) ---------------------------------------------------

// renameOriginal is the `rename` step. Already done when the source is absent and the
// destination is present with the asset's size. A destination that exists while the source
// also exists is a permanent error.
func renameOriginal(root fsx.Volume, src, dst string, a *asset) error {
	_, _, err := root.Stat(src)
	switch {
	case err == nil:
		err = root.Rename(src, dst)
		if err == nil {
			return nil
		}
		if errors.Is(err, fsx.ErrExists) {
			return permanent(CodeDestExists, "%s:%s exists while the source %s also exists; nothing is overwritten", root.Role(), dst, src)
		}
		if fsx.Classify(err) != fsx.ClassPermanent {
			return err
		}
		// A rename that reports failure may still have happened behind a network mount.
		// Look before calling it refused: with the source still there it was refused (a
		// permanent error, reported as it is); with the source gone the checks below decide.
		if _, _, serr := root.Stat(src); serr == nil {
			return err
		} else if !errors.Is(serr, fsx.ErrNotExist) {
			return serr
		}
	case !errors.Is(err, fsx.ErrNotExist):
		return err
	}
	size, _, err := root.Stat(dst)
	switch {
	case err == nil && size == a.Size:
		return nil
	case err == nil:
		return permanent(CodeSourceGone, "%s:%s is missing and %s has %d bytes, not the asset's %d", root.Role(), src, dst, size, a.Size)
	case errors.Is(err, fsx.ErrNotExist):
		return permanent(CodeSourceGone, "%s:%s is missing, and so is the destination %s", root.Role(), src, dst)
	}
	return err
}

// renameSidecar is the `rename_sidecar` step. The catalog does not record whether a sidecar
// exists (only which revision the root reflects), so the root is asked: a missing source means
// there is none, or it was already moved. A stale sidecar at the destination cannot be tied to
// a recorded revision and gives way.
func renameSidecar(root fsx.Volume, from, to string) error {
	err := root.Rename(from, to)
	if errors.Is(err, fsx.ErrExists) {
		if rerr := root.Remove(to); rerr != nil {
			return rerr
		}
		err = root.Rename(from, to)
	}
	if errors.Is(err, fsx.ErrNotExist) {
		return nil
	}
	return err
}

func (e *Engine) stepMove(op *Op, a *asset) error {
	root, err := e.root(op.dstRoot())
	if err != nil {
		return err
	}
	src, dst := op.srcPath(), op.dstPath()
	switch op.Step {
	case StepMkdir:
		if err := mkdirParent(root, dst); err != nil {
			return err
		}
		return e.advance(op, StepRename, nil, nil)
	case StepRename:
		if err := renameOriginal(root, src, dst, a); err != nil {
			return err
		}
		return e.recordRename(op, a)
	case StepRenameSidecar:
		if err := renameSidecar(root, SidecarName(src), SidecarName(dst)); err != nil {
			return e.sidecarLeftBehind(op, a, root, err)
		}
		return e.advance(op, StepCommit, nil, nil)
	case StepCommit:
		return e.commitPath(op, a, events.ReasonMove)
	}
	return permanent(CodeInternal, "move has no step %q", op.Step)
}

// recordRename records the result of the `rename` step of a move or trash. The original is at
// ops.dst from now on, so the catalog says so in this same transaction: stored_path follows
// the file at once, not only when the sidecar has followed too. (The `commit` step then finds
// it recorded and ends the operation.) Whatever happens to the sidecar rename afterwards, a
// root that goes away, a refusal, a cancel, the catalog never points at a place the original
// has left.
func (e *Engine) recordRename(op *Op, a *asset) error {
	return e.advance(op, StepRenameSidecar, func(n *Op) { n.detail.Renamed = true }, func(tx *catalog.Tx, _ *Op) error {
		return tx.Conn().Exec("UPDATE assets SET stored_path = ? WHERE id = ? AND stored_path = ?", op.dstPath(), a.ID, op.srcPath())
	})
}

// sidecarLeftBehind handles an error of the `rename_sidecar` step. A retryable or offline
// error is returned as it is. A permanent one (the root refuses the rename) ends the operation
// as failed, reported, but the original has moved and the catalog already says so; what is
// left to repair is the sidecar. It is derived from the catalog, so it is not chased: the
// stale one is removed where it was (best effort) and sidecar_rev_stored goes to 0, which puts
// a sidecar_put for the new place into the next plan.
func (e *Engine) sidecarLeftBehind(op *Op, a *asset, root fsx.Volume, err error) error {
	class, oerr := classify(err)
	if class != fsx.ClassPermanent {
		return err
	}
	_ = root.Remove(SidecarName(op.srcPath()))
	n := *op
	n.Step, n.State, n.NextTryAt = StepCommit, StateFailed, nil
	oerr.Message = "the original was moved, its sidecar was not: " + oerr.Message
	n.LastError = oerr
	return e.save(op, n, func(tx *catalog.Tx, _ *Op) error {
		return tx.Conn().Exec("UPDATE assets SET sidecar_rev_stored = 0 WHERE id = ? AND stored_path = ?", a.ID, op.dstPath())
	})
}

// commitPath is the commit point of move and trash: stored_path = ops.dst. The transaction of
// the rename step has normally recorded it already (recordRename); this makes sure and ends
// the operation.
func (e *Engine) commitPath(op *Op, a *asset, reason string) error {
	err := e.advance(op, StepCommit, func(n *Op) { n.State = StateDone }, func(tx *catalog.Tx, _ *Op) error {
		return tx.Conn().Exec("UPDATE assets SET stored_path = ? WHERE id = ? AND stored_path = ?", op.dstPath(), a.ID, op.srcPath())
	})
	if err == nil {
		e.assetsEvent(reason, a)
	}
	return err
}

func (e *Engine) stepTrash(op *Op, a *asset) error {
	root, err := e.root(op.dstRoot())
	if err != nil {
		return err
	}
	src, dst := op.srcPath(), op.dstPath()
	switch op.Step {
	case StepMkdir:
		// The trash name is fixed here, before anything is renamed: if it is taken on the
		// root, `.<op>` is appended (STORAGE.md 8.4).
		if _, _, err := root.Stat(dst); err == nil {
			if _, _, serr := root.Stat(src); serr == nil {
				dst = fsx.TrashClashPath(src, op.CreatedAt, op.ID)
			}
		} else if !errors.Is(err, fsx.ErrNotExist) {
			return err
		}
		if err := mkdirParent(root, dst); err != nil {
			return err
		}
		return e.advance(op, StepRename, func(n *Op) { n.Dst = &Loc{Root: op.dstRoot(), Path: dst} }, nil)
	case StepRename:
		if err := renameOriginal(root, src, dst, a); err != nil {
			return err
		}
		return e.recordRename(op, a)
	case StepRenameSidecar:
		if err := renameSidecar(root, SidecarName(src), SidecarName(dst)); err != nil {
			return e.sidecarLeftBehind(op, a, root, err)
		}
		return e.advance(op, StepCommit, nil, nil)
	case StepCommit:
		return e.commitPath(op, a, events.ReasonTrash)
	}
	return permanent(CodeInternal, "trash has no step %q", op.Step)
}

// ---- sidecar_put (STORAGE.md 8.3) -----------------------------------------------------------

func (e *Engine) stepSidecarPut(op *Op, a *asset) error {
	build := func() (builtSidecar, error) {
		var b builtSidecar
		err := e.cat.View(bg, func(conn *sqlite.Conn) error {
			var err error
			b, err = buildSidecar(conn, a.ID, e.clock.Now())
			return err
		})
		return b, err
	}
	switch op.Step {
	case StepBuild:
		// Where the sidecar goes is decided now: beside the original, wherever a move that
		// ran before this operation has put it.
		b, err := build()
		if err != nil {
			return err
		}
		if b.rel == "" {
			return permanent(CodeInternal, "the asset is not stored yet")
		}
		return e.advance(op, StepRemove, func(n *Op) {
			n.Dst = &Loc{Root: b.tier, Path: b.rel}
			n.metaRev = &b.rev
			n.Bytes = int64(len(b.json))
		}, nil)
	case StepRemove:
		root, err := e.root(op.dstRoot())
		if err != nil {
			return err
		}
		if err := root.RemovePart(op.ID, op.dstPath()); err != nil {
			return err
		}
		if err := root.Remove(op.dstPath()); err != nil {
			return err
		}
		return e.advance(op, StepPut, nil, nil)
	case StepPut:
		root, err := e.root(op.dstRoot())
		if err != nil {
			return err
		}
		// Built again from the catalog, at the revision the catalog has now; that revision is
		// what the commit records.
		b, err := build()
		if err != nil {
			return err
		}
		if err := putSidecar(op, root, op.dstPath(), b.json); err != nil {
			return err
		}
		return e.advance(op, StepCommit, func(n *Op) { n.metaRev = &b.rev; n.Bytes = int64(len(b.json)) }, nil)
	case StepCommit:
		if op.metaRev == nil {
			return permanent(CodeInternal, "sidecar_put reached commit without a built revision")
		}
		rev := *op.metaRev
		return e.advance(op, StepCommit, func(n *Op) { n.State = StateDone }, func(tx *catalog.Tx, _ *Op) error {
			return tx.Conn().Exec("UPDATE assets SET sidecar_rev_stored = ? WHERE id = ?", rev, a.ID)
		})
	}
	return permanent(CodeInternal, "sidecar_put has no step %q", op.Step)
}
