package ingest

import (
	"bytes"
	"context"
	"crypto/sha256"
	"errors"
	"fmt"
	"io"
	"math"
	"os"
	"path"
	"path/filepath"
	"sort"
	"sync"
	"time"

	"okphotos/internal/cache"
	"okphotos/internal/catalog"
	"okphotos/internal/server/events"
	"okphotos/internal/sqlite"
)

// Failure codes of a file (the `error` of a `failed` entry).
const (
	FailRead          = "read_error"     // the source could not be read
	FailSourceChanged = "source_changed" // size, mtime or content differ from the scan
	FailNoSpace       = "no_space"       // the file does not fit under the inbox high-water mark even with an empty inbox
)

// Run performs (or resumes) the import importID with durable per-file state:
//
//  1. leftovers in inbox/<id>/tmp/ are removed; a file recorded as copied whose inbox copy is
//     missing goes back to pending; an inbox file no row accounts for is removed;
//  2. files already in the inbox are catalogued and handed off first, then the pending files
//     are copied one at a time in source order (a card or USB drive reads best sequentially),
//     each one pausing at the inbox high-water mark until the store operations drain it;
//  3. each copied file gets its first decode (out of process), thumbnail and preview, its
//     catalog row, and is handed to the Storer, by Config.Workers workers;
//  4. RAW+JPEG pairs are stacked, the import is marked done and its result returned.
//
// After a crash or kill at any point, Run on the same id continues without copying finished
// files again and without creating duplicates. When ctx is cancelled Run stops and returns
// ctx.Err(); the import stays resumable (see Cancel to end it for good). A Storer error leaves
// the hand-off pending: Run finishes everything else, returns the result with an error, and the
// import is not done (run it again).
func (in *Ingester) Run(ctx context.Context, importID string, p Progress) (*Result, error) {
	if in.cfg.Storer == nil {
		return nil, errors.New("ingest: Config.Storer is not set")
	}
	if p == nil {
		p = nopProgress{}
	}
	source, _, state, rows, err := in.loadRows(ctx, importID)
	if err != nil {
		return nil, err
	}
	if state != importRunning {
		return in.Result(ctx, importID)
	}
	r := &runner{in: in, id: importID, source: source, rows: rows, p: p,
		dir: filepath.Join(in.InboxDir(), importID), inflight: map[[32]byte]int{}}
	r.tmp = filepath.Join(r.dir, "tmp")
	if err := r.prepareInbox(ctx); err != nil {
		return nil, err
	}
	p.SetUnit("files")
	runErr := r.run(ctx)
	r.flushAssets(true)
	if runErr != nil {
		r.publishImport("copy", true)
		return nil, runErr
	}
	// Every file is copied and handed to the store operation: phase "store" (API.md 2) until the
	// import is marked done. `stored` keeps counting files verified on the working root.
	r.publishImport("store", true)
	if err := r.stack(ctx); err != nil {
		return nil, err
	}
	finished, cancelled, err := r.finish(ctx)
	if err != nil {
		return nil, err
	}
	res, err := in.Result(ctx, importID)
	if err != nil {
		return nil, err
	}
	r.publishImport("done", true)
	switch {
	case !finished:
		return res, fmt.Errorf("ingest: %s: %d hand-off(s) to the store operation failed; run the import again", importID, r.handoffFailed)
	case cancelled:
		p.Infof("import %s cancelled: %d imported", importID, res.Imported)
	default:
		p.Infof("import %s done: %d imported, %d duplicates, %d damaged, %d failed", importID, res.Imported,
			res.Duplicates, len(res.Damaged), len(res.Failed))
	}
	return res, nil
}

// Cancel ends an import for good: files not copied yet are marked cancelled (reported as
// excluded), and the files already in the inbox are catalogued and handed off (they may be the
// only copy), which Run does here. The import ends in state cancelled.
func (in *Ingester) Cancel(ctx context.Context, importID string, p Progress) (*Result, error) {
	err := in.cat.Update(ctx, func(tx *catalog.Tx) error {
		return tx.Conn().Exec("UPDATE import_files SET state = 'cancelled' WHERE import_id = ? AND state = 'pending'", importID)
	})
	if err != nil {
		return nil, err
	}
	return in.Run(ctx, importID, p)
}

type runner struct {
	in       *Ingester
	id       string
	source   string
	rows     []*fileRow
	p        Progress
	dir, tmp string

	buffers  [3][]byte        // reused by the sequential copier
	inflight map[[32]byte]int // sha → idx of the file of this import holding it (finisher only)

	mu            sync.Mutex
	done, total   int64
	bytesDone     int64
	bytesTotal    int64
	paused        bool
	handoffFailed int
	stored        int64
	storedAt      time.Time
	ids           []int64
	folderIDs     map[int64]bool
	newFolder     bool
	anyInserted   bool
	flushedAt     time.Time
}

// prepareInbox creates inbox/<id>/tmp, empties tmp, and reconciles the rows with the inbox.
func (r *runner) prepareInbox(ctx context.Context) error {
	if err := os.MkdirAll(r.tmp, 0o700); err != nil {
		return err
	}
	ents, err := os.ReadDir(r.tmp)
	if err != nil {
		return err
	}
	for _, e := range ents {
		if err := os.RemoveAll(filepath.Join(r.tmp, e.Name())); err != nil {
			return err
		}
	}
	keep := map[string]bool{}
	var reset []*fileRow
	for _, f := range r.rows {
		if !f.hasSHA {
			continue
		}
		name := shaHex(f.sha) + "." + inboxExt(f.rel)
		switch f.state {
		case stateCopied:
			if st, err := os.Stat(filepath.Join(r.dir, name)); err != nil || st.Size() != f.size {
				reset = append(reset, f) // the crash came between recording the copy and the rename
				continue
			}
			keep[name] = true
		case stateInserted, stateStored:
			keep[name] = true
		}
	}
	if len(reset) > 0 {
		err := r.in.cat.Update(ctx, func(tx *catalog.Tx) error {
			for _, f := range reset {
				if err := tx.Conn().Exec("UPDATE import_files SET state = 'pending', sha = NULL WHERE import_id = ? AND idx = ?", r.id, f.idx); err != nil {
					return err
				}
			}
			return nil
		})
		if err != nil {
			return err
		}
		for _, f := range reset {
			f.state, f.hasSHA = statePending, false
		}
	}
	ents, err = os.ReadDir(r.dir)
	if err != nil {
		return err
	}
	removed := 0
	for _, e := range ents {
		if e.Name() == "tmp" || keep[e.Name()] {
			continue
		}
		if err := os.RemoveAll(filepath.Join(r.dir, e.Name())); err != nil {
			return err
		}
		removed++
	}
	if removed > 0 {
		syncDir(r.dir)
		r.p.Infof("removed %d inbox file(s) of %s that no imported file accounts for", removed, r.id)
	}
	for _, f := range r.rows {
		if f.hasSHA && (f.state == stateCopied || f.state == stateInserted || f.state == stateStored) {
			r.inflight[f.sha] = f.idx
		}
	}
	return nil
}

// run drives the copier and the workers.
func (r *runner) run(ctx context.Context) error {
	ctx, cancel := context.WithCancelCause(ctx)
	defer cancel(nil)
	var queued, pending []*fileRow
	for _, f := range r.rows {
		switch f.state {
		case statePending:
			pending = append(pending, f)
			r.bytesTotal += f.size
			r.total++
		case stateCopied, stateInserted:
			queued = append(queued, f)
			r.total++
			if f.state == stateInserted && f.assetID > 0 && r.in.cfg.OnCommitted != nil {
				r.in.cfg.OnCommitted(f.assetID)
			}
		case stateStored, stateFailed:
			r.total++
			r.done++
			if f.state == stateStored && f.assetID > 0 && r.in.cfg.OnCommitted != nil {
				r.in.cfg.OnCommitted(f.assetID)
			}
		case stateDuplicate:
			if f.status != string(StatusDuplicate) { // found while copying
				r.total++
				r.done++
			}
		}
	}
	r.progress("")
	work := make(chan *fileRow, 2*r.in.cfg.Workers)
	var wg sync.WaitGroup
	fatal := func(err error) {
		if err != nil && ctx.Err() == nil {
			cancel(err)
		}
	}
	for w := 0; w < r.in.cfg.Workers; w++ {
		wg.Add(1)
		go func() {
			defer wg.Done()
			for f := range work {
				if ctx.Err() != nil {
					continue
				}
				fatal(r.process(ctx, f))
			}
		}()
	}
	// copier → finisher → workers. The finisher makes file N durable and names it while the
	// copier reads file N+1; the channel between them holds one file, so at most two tmp files
	// exist at a time (both count against the inbox high-water mark).
	toFinish := make(chan *copied, 1)
	go func() {
		defer close(toFinish)
		for _, f := range pending {
			if ctx.Err() != nil {
				return
			}
			c, err := r.copyOne(ctx, f)
			if err != nil {
				fatal(err)
				return
			}
			if c == nil {
				continue
			}
			select {
			case toFinish <- c:
			case <-ctx.Done():
				c.out.Close()
				return
			}
		}
	}()
	go func() {
		defer close(work)
		for _, f := range queued {
			select {
			case work <- f:
			case <-ctx.Done():
				for c := range toFinish {
					c.out.Close()
				}
				return
			}
		}
		for c := range toFinish {
			if ctx.Err() != nil {
				c.out.Close()
				continue
			}
			ok, err := r.finishOne(ctx, c)
			if err != nil {
				fatal(err)
				continue
			}
			if !ok {
				continue
			}
			select {
			case work <- c.f:
			case <-ctx.Done():
			}
		}
	}()
	wg.Wait()
	if err := context.Cause(ctx); err != nil {
		return err
	}
	return nil
}

// progress reports the job progress and the import event.
func (r *runner) progress(msg string) {
	r.mu.Lock()
	done, total := r.done, r.total
	r.mu.Unlock()
	r.p.Progress(done, total, msg)
	r.publishImport("copy", false)
}

func (r *runner) fileDone(f *fileRow) {
	r.mu.Lock()
	r.done++
	r.mu.Unlock()
	r.progress(path.Base(f.rel))
}

func (r *runner) publishImport(phase string, final bool) {
	r.mu.Lock()
	now := time.Now()
	refresh := final || now.Sub(r.storedAt) >= time.Second
	r.mu.Unlock()
	var stored int64
	if refresh {
		_ = r.in.cat.View(context.Background(), func(conn *sqlite.Conn) error {
			n, err := conn.QueryInt64("SELECT count(*) FROM assets WHERE import_id = ? AND tier <> ''", r.id)
			stored = n
			return err
		})
	}
	r.mu.Lock()
	if refresh {
		r.stored, r.storedAt = stored, now
	}
	d := events.ImportData{ImportID: r.id, JobID: r.p.ID(), Phase: phase, FilesDone: r.done, FilesTotal: r.total,
		BytesDone: r.bytesDone, BytesTotal: r.bytesTotal, Stored: r.stored, InboxPaused: r.paused}
	r.mu.Unlock()
	r.in.cfg.Events.Publish(events.Import(d))
}

// setState records a file's new state (and optional fields) in its own transaction.
func (r *runner) setState(ctx context.Context, f *fileRow, state string, sets string, args ...any) error {
	q := "UPDATE import_files SET state = ?"
	if sets != "" {
		q += ", " + sets
	}
	q += " WHERE import_id = ? AND idx = ?"
	all := append(append([]any{state}, args...), r.id, f.idx)
	err := r.in.cat.Update(ctx, func(tx *catalog.Tx) error { return tx.Conn().Exec(q, all...) })
	if err == nil {
		f.state = state
	}
	return err
}

func (r *runner) failFile(ctx context.Context, f *fileRow, code, msg string) error {
	r.p.Warnf("%s: %s: %s", f.rel, code, msg)
	if err := r.setState(ctx, f, stateFailed, "error = ?, message = ?", code, msg); err != nil {
		return err
	}
	f.errCode, f.message = code, msg
	r.fileDone(f)
	return nil
}

// ---- copy --------------------------------------------------------------------------------

// errNoRoom: the file does not fit even with an empty inbox.
var errNoRoom = errors.New("no room under the inbox high-water mark")

// waitRoom blocks until a file of size bytes fits under the inbox high-water mark.
func (r *runner) waitRoom(ctx context.Context, size int64) error {
	cfg := &r.in.cfg
	for {
		free, err := cfg.FreeBytes(cfg.StateDir)
		if err != nil {
			return err
		}
		if free-size >= cfg.InboxMinFree {
			r.setPaused(false)
			return nil
		}
		used, err := dirBytes(r.in.InboxDir())
		if err != nil {
			return err
		}
		if used == 0 {
			r.setPaused(false)
			return errNoRoom
		}
		r.setPaused(true)
		t := time.NewTimer(cfg.PollInterval)
		select {
		case <-ctx.Done():
			t.Stop()
			return ctx.Err()
		case <-t.C:
		}
	}
}

func (r *runner) setPaused(v bool) {
	r.mu.Lock()
	changed := r.paused != v
	r.paused = v
	r.mu.Unlock()
	if changed {
		if v {
			r.p.Infof("inbox at its high-water mark: copying paused until stored files leave it")
		}
		r.publishImport("copy", false)
	}
}

// dirBytes sums the sizes of the regular files below dir.
func dirBytes(dir string) (int64, error) {
	var n int64
	err := filepath.WalkDir(dir, func(p string, d os.DirEntry, err error) error {
		if err != nil {
			if errors.Is(err, os.ErrNotExist) {
				return nil
			}
			return err
		}
		if d.Type().IsRegular() {
			if info, err := d.Info(); err == nil {
				n += info.Size()
			}
		}
		return nil
	})
	return n, err
}

// copied is a file whose bytes are in its tmp file (not yet fsynced) with their hash.
type copied struct {
	f   *fileRow
	out *os.File
	tmp string
	sha [32]byte
}

// copyOne copies a pending file into inbox/<id>/tmp/ while hashing it, reading ahead so the
// source read overlaps hashing and writing. It returns the open tmp file for finishOne; a
// per-file problem is recorded on the row and gives (nil, nil); an error is fatal for the run.
func (r *runner) copyOne(ctx context.Context, f *fileRow) (*copied, error) {
	if err := r.waitRoom(ctx, f.size); err != nil {
		if errors.Is(err, errNoRoom) {
			return nil, r.failFile(ctx, f, FailNoSpace, fmt.Sprintf("%d bytes do not fit under the inbox high-water mark", f.size))
		}
		return nil, err
	}
	src, err := openSource(f.sourcePath)
	if err != nil {
		return nil, r.failFile(ctx, f, FailRead, err.Error())
	}
	defer src.Close()
	st, err := src.Stat()
	if err != nil {
		return nil, r.failFile(ctx, f, FailRead, err.Error())
	}
	if !st.Mode().IsRegular() || st.Size() != f.size || st.ModTime().UnixNano() != f.mtimeNS {
		return nil, r.failFile(ctx, f, FailSourceChanged, "size or modification time differ from the scan")
	}
	tmp := filepath.Join(r.tmp, fmt.Sprintf("%d.part", f.idx))
	out, err := os.OpenFile(tmp, os.O_WRONLY|os.O_CREATE|os.O_EXCL, 0o600)
	if err != nil {
		return nil, err
	}
	h := sha256.New()
	n, rerr, werr := r.copyAhead(ctx, out, h, src, f.size, func(n int64) {
		r.mu.Lock()
		r.bytesDone += n
		r.mu.Unlock()
	}, func() { hook("copy_mid", f.idx) })
	if ctx.Err() != nil || rerr != nil || werr != nil || n != f.size {
		out.Close()
		os.Remove(tmp)
		switch {
		case ctx.Err() != nil:
			return nil, ctx.Err()
		case werr != nil:
			return nil, werr // inbox write error: fatal
		case rerr != nil && !errors.Is(rerr, io.EOF):
			return nil, r.failFile(ctx, f, FailRead, rerr.Error())
		case n < f.size:
			return nil, r.failFile(ctx, f, FailSourceChanged, "the file became shorter")
		default:
			return nil, r.failFile(ctx, f, FailSourceChanged, "the file grew")
		}
	}
	c := &copied{f: f, out: out, tmp: tmp}
	copy(c.sha[:], h.Sum(nil))
	return c, nil
}

// copyAhead copies size bytes (and detects one more) from src to dst and h, with a reader
// goroutine filling buffers ahead of the writer. progress is called with each chunk's length;
// half once, after the first half of the file has been written.
func (r *runner) copyAhead(ctx context.Context, dst io.Writer, h io.Writer, src io.Reader, size int64, progress func(int64), half func()) (n int64, rerr, werr error) {
	const bufSize = 1 << 20
	type chunk struct {
		b   []byte
		err error
	}
	free := make(chan []byte, len(r.buffers))
	for i := range r.buffers {
		if r.buffers[i] == nil {
			r.buffers[i] = make([]byte, bufSize)
		}
		free <- r.buffers[i]
	}
	full := make(chan chunk, len(r.buffers))
	stop := make(chan struct{})
	// Join even on early return: the reader must relinquish its buffer before
	// the next file. Never read more than the one extra byte needed to detect growth.
	defer func() {
		close(stop)
		for range full {
		}
	}()
	go func() {
		remaining := size
		defer close(full)
		for {
			var b []byte
			select {
			case b = <-free:
			case <-stop:
				return
			}
			if err := ctx.Err(); err != nil {
				full <- chunk{err: err}
				return
			}
			if remaining < int64(len(b)) {
				b = b[:remaining+1]
			}
			k, err := io.ReadFull(src, b)
			remaining -= int64(k)
			if err == io.ErrUnexpectedEOF {
				err = io.EOF
			}
			select {
			case full <- chunk{b: b[:k], err: err}:
			case <-stop:
				return
			}
			if err != nil || remaining < 0 {
				return
			}
		}
	}()
	halfDone := size == 0
	for c := range full {
		if err := ctx.Err(); err != nil {
			return n, err, nil
		}
		// The lookahead byte detects growth. Never publish or count it as copied.
		grew := int64(len(c.b)) > size-n
		if grew {
			c.b = c.b[:size-n]
		}
		buf := c.b
		if len(c.b) > 0 {
			if !halfDone && n+int64(len(c.b)) > size/2 {
				// write up to the half, report it, then the rest (a kill point of the tests)
				k := size/2 - n
				if k < 0 {
					k = 0
				}
				if werr = writeBoth(dst, h, c.b[:k]); werr != nil {
					return n, nil, werr
				}
				n += k
				half()
				halfDone = true
				if err := ctx.Err(); err != nil {
					return n, err, nil
				}
				c.b = c.b[k:]
			}
			if werr = writeBoth(dst, h, c.b); werr != nil {
				return n, nil, werr
			}
			n += int64(len(c.b))
			progress(int64(len(buf)))
		}
		if grew {
			return n + 1, nil, nil
		}
		if c.err != nil {
			if c.err == io.EOF {
				return n, nil, nil
			}
			return n, c.err, nil
		}
		free <- buf[:cap(buf)]
	}
	return n, nil, nil
}

func writeBoth(dst, h io.Writer, b []byte) error {
	h.Write(b)
	n, err := dst.Write(b)
	if err == nil && n != len(b) {
		return io.ErrShortWrite
	}
	return err
}

// finishOne makes a copied file durable and gives it its inbox name, in the crash-safe order:
// fsync the tmp file; drop it if it duplicates the library or an earlier file of this import;
// record the hash on the row ("copied"); rename to inbox/<id>/<sha>.<ext>; fsync the directory.
// ok reports that the file must now be processed.
func (r *runner) finishOne(ctx context.Context, c *copied) (ok bool, err error) {
	f, tmp, sha := c.f, c.tmp, c.sha
	if err := c.out.Sync(); err != nil {
		c.out.Close()
		os.Remove(tmp)
		return false, err
	}
	if err := c.out.Close(); err != nil {
		os.Remove(tmp)
		return false, err
	}
	if f.hasScanSHA && sha != f.scanSHA {
		os.Remove(tmp)
		return false, r.failFile(ctx, f, FailSourceChanged, "content differs from the scan")
	}
	// Duplicates found by content now: of an earlier file of this import, or of the library.
	dupOf := int64(0)
	isDup := false
	if j, seen := r.inflight[sha]; seen && j != f.idx {
		isDup = true
		r.mu.Lock()
		dupOf = r.rows[j].assetID
		r.mu.Unlock()
	} else if a, err := r.in.cat.AssetByFileSHA(ctx, sha); err == nil {
		isDup, dupOf = true, a.ID
	} else if !errors.Is(err, catalog.ErrNotFound) {
		os.Remove(tmp)
		return false, err
	}
	if isDup {
		os.Remove(tmp)
		var d any
		if dupOf != 0 {
			d = dupOf
		}
		if err := r.setState(ctx, f, stateDuplicate, "sha = ?, dup_of = ?", sha[:], d); err != nil {
			return false, err
		}
		f.sha, f.hasSHA, f.dupOf = sha, true, dupOf
		r.fileDone(f)
		return false, nil
	}
	// Record the hash before the inbox file gets its name, so no inbox file is ever unaccounted
	// for: a crash between the two leaves a "copied" row without its file, which the next run
	// turns back into pending.
	if err := r.setState(ctx, f, stateCopied, "sha = ?", sha[:]); err != nil {
		os.Remove(tmp)
		return false, err
	}
	f.sha, f.hasSHA = sha, true
	hook("copied", f.idx)
	final := filepath.Join(r.dir, shaHex(sha)+"."+inboxExt(f.rel))
	if err := os.Rename(tmp, final); err != nil {
		return false, err
	}
	if err := syncDir(r.dir); err != nil {
		return false, err
	}
	r.inflight[sha] = f.idx
	hook("renamed", f.idx)
	return true, nil
}

// syncDir fsyncs a directory so a rename in it is durable.
func syncDir(dir string) error {
	d, err := os.Open(dir)
	if err != nil {
		return err
	}
	defer d.Close()
	return d.Sync()
}

// ---- decode, renditions, catalog, hand-off ----------------------------------------------

// process catalogues a copied file and hands it off (or only hands off an inserted one).
func (r *runner) process(ctx context.Context, f *fileRow) error {
	if f.state == stateCopied {
		inserted, err := r.catalogue(ctx, f)
		if err != nil || !inserted {
			return err
		}
		hook("inserted", f.idx)
	}
	if f.state != stateInserted {
		return nil
	}
	inboxPath := filepath.Join(r.dir, shaHex(f.sha)+"."+inboxExt(f.rel))
	if err := r.in.cfg.Storer.Store(ctx, f.assetID, inboxPath); err != nil {
		if ctx.Err() != nil {
			return ctx.Err()
		}
		r.mu.Lock()
		r.handoffFailed++
		r.mu.Unlock()
		r.p.Warnf("%s: hand-off to the store operation failed: %v", f.rel, err)
		r.fileDone(f)
		return nil
	}
	hook("handed", f.idx)
	if err := r.setState(ctx, f, stateStored, ""); err != nil {
		return err
	}
	hook("stored", f.idx)
	r.fileDone(f)
	return nil
}

// catalogue runs the first decode, makes the renditions and inserts the asset. inserted is false
// when the file turned out to be a duplicate.
func (r *runner) catalogue(ctx context.Context, f *fileRow) (inserted bool, err error) {
	inboxPath := filepath.Join(r.dir, shaHex(f.sha)+"."+inboxExt(f.rel))
	meta, hasEmbedded, problem, problemMsg, err := r.describe(ctx, f, inboxPath)
	if err != nil {
		return false, err
	}
	return r.insert(ctx, f, meta, hasEmbedded, problem, problemMsg)
}

// describe runs the first decode of the local copy of f at localPath and makes its renditions
// in the cache (thumbnail and preview at rev 0, the embedded JPEG). It writes nothing to the
// catalog. problem is a decode problem code ("" when none).
func (r *runner) describe(ctx context.Context, f *fileRow, inboxPath string) (meta *Meta, hasEmbedded bool, problem, problemMsg string, err error) {
	cfg := &r.in.cfg
	embedded, rendered := "", ""
	switch {
	case f.format.containerParsed():
		out := filepath.Join(r.tmp, fmt.Sprintf("%d.embedded.jpg", f.idx))
		fd, err := r.in.ctl.decodeFirst(ctx, inboxPath, out)
		if err != nil {
			return nil, false, "", "", err
		}
		meta = fd.meta
		if fd.problem != nil {
			problem, problemMsg = fd.problem.Code, fd.problem.Error()
		}
		if fd.preview != "" {
			embedded = fd.preview
			defer os.Remove(embedded)
		}
		if fd.rendered != "" {
			rendered = fd.rendered
			defer os.Remove(rendered)
		}
	case f.format == FormatJPEG:
		if fh, err := os.Open(inboxPath); err == nil {
			meta, err = readJPEGMeta(fh)
			fh.Close()
			if err != nil {
				meta = nil
			}
		}
	}
	key := shaHex(f.sha)
	// Renditions are keyed by (sha, edit_rev). A new asset starts at edit_rev 0 (catalog
	// default), so these are exactly the entries GET /img/thumb|preview/{sha}/0 and
	// /img/embedded/{sha} read (internal/server/libraryapi/images.go).
	const newAssetRev = 0
	orientation := 1
	if meta != nil {
		orientation = meta.Orientation
	}
	c := cfg.Cache
	haveRend := c.Contains(cache.Thumbs, cache.Key{SHA: key, Rev: newAssetRev}) &&
		(c.Cap(cache.Previews) == 0 || c.Contains(cache.Previews, cache.Key{SHA: key, Rev: newAssetRev}))
	if !haveRend {
		var rend *Renditions
		// WP-A4 HOOK: rendered previews for RAWs whose embedded JPEG is missing or small.
		if cfg.Render != nil && f.format == FormatRAW && meta != nil && meta.Developable &&
			(embedded == "" || meta.Preview == nil || max(meta.Preview.Width, meta.Preview.Height) < PreviewSize) {
			if img, err := r.in.renderPreview(ctx, inboxPath, meta); err == nil {
				if rr, err := renditionsOfRGBA(img, cfg.Encoder); err == nil {
					rend = &rr
				}
			} else if ctx.Err() != nil {
				return nil, false, "", "", ctx.Err()
			} else {
				r.p.Warnf("%s: rendered preview failed, using the embedded JPEG: %v", f.rel, err)
			}
		}
		src, srcOrientation := embedded, orientation
		if f.format == FormatJPEG {
			src = inboxPath
		}
		if rendered != "" {
			src, srcOrientation = rendered, 1 // already upright
		}
		if rend == nil && src != "" {
			rr, err := renditionsOfFile(src, srcOrientation, cfg.Encoder)
			if err != nil {
				r.p.Warnf("%s: no preview: %v", f.rel, err)
				if problem == "" {
					problem, problemMsg = "no_preview", err.Error()
				}
			} else {
				rend = &rr
				if meta != nil && f.format == FormatJPEG && meta.Width == 0 {
					meta.Width, meta.Height = rr.Width, rr.Height
				}
			}
		}
		if rend != nil {
			if _, err := c.Put(cache.Thumbs, cache.Key{SHA: key, Rev: newAssetRev}, bytes.NewReader(rend.Thumb)); err != nil {
				r.p.Warnf("%s: thumbnail not cached: %v", f.rel, err)
			}
			if c.Cap(cache.Previews) != 0 {
				if _, err := c.Put(cache.Previews, cache.Key{SHA: key, Rev: newAssetRev}, bytes.NewReader(rend.Preview)); err != nil {
					r.p.Warnf("%s: preview not cached: %v", f.rel, err)
				}
			}
		}
	}
	if embedded != "" && c.Cap(cache.Embedded) != 0 && !c.Contains(cache.Embedded, cache.Key{SHA: key}) {
		if fh, err := os.Open(embedded); err == nil {
			if _, err := c.Put(cache.Embedded, cache.Key{SHA: key}, fh); err != nil {
				r.p.Warnf("%s: embedded JPEG not cached: %v", f.rel, err)
			}
			fh.Close()
		}
	}
	if problem != "" && problem != "no_preview" {
		r.p.Warnf("%s: imported without metadata or preview: %s", f.rel, problemMsg)
	}
	return meta, embedded != "", problem, problemMsg, nil
}

// newAsset builds the catalog row of a file.
func (r *runner) newAsset(f *fileRow, meta *Meta, hasEmbedded bool, problem string) (catalog.NewAsset, string) {
	n := catalog.NewAsset{SHA256: f.sha, Size: f.size, Kind: f.format.CatalogKind(), SourcePath: f.sourcePath,
		ImportID: r.id, DevelopReason: f.format.developReason()}
	damaged := f.damaged
	if meta != nil {
		if meta.Truncated {
			damaged = DamagedTruncated
		}
		if meta.CapturedAt != nil && catalog.ValidCapturedAt(*meta.CapturedAt) {
			n.CapturedAt = *meta.CapturedAt
			if meta.UTCOffset != nil && validOffset(*meta.UTCOffset) {
				n.CapturedOffset = *meta.UTCOffset
			}
		}
		str := func(p *string) string {
			if p == nil {
				return ""
			}
			return *p
		}
		num := func(p *float64) float64 {
			if p == nil || *p < 0 || math.IsNaN(*p) || math.IsInf(*p, 0) {
				return 0
			}
			return *p
		}
		n.Make, n.Model, n.Lens = str(meta.Make), str(meta.Model), str(meta.Lens)
		n.ISO = int(math.Round(math.Min(num(meta.ISO), 1e9)))
		n.Shutter, n.Aperture, n.Focal = num(meta.Shutter), num(meta.Aperture), num(meta.Focal)
		if meta.Width > 0 && meta.Height > 0 {
			n.Width, n.Height = meta.Width, meta.Height
		}
		n.Orientation = meta.Orientation
		if hasEmbedded && meta.Preview != nil {
			n.EmbeddedWidth, n.EmbeddedHeight = meta.Preview.Width, meta.Preview.Height
		}
	}
	if f.format == FormatRAW {
		switch {
		case damaged == DamagedTruncated:
			n.DevelopReason = "damaged"
		case meta == nil || problem != "" && problem != "no_preview":
			n.DevelopReason = "unsupported_raw"
		case meta.Reason == nil:
			n.DevelopReason = ""
		case *meta.Reason == "truncated":
			n.DevelopReason = "damaged"
		case *meta.Reason == "not_raw":
			n.DevelopReason = "tiff"
		default:
			n.DevelopReason = "unsupported_raw"
		}
	}
	n.Damaged = damaged == DamagedTruncated
	return n, damaged
}

// insert adds the asset and records the row as inserted in one transaction. A name taken since
// the plan gets the next free suffix; a hash found in the library makes the file a duplicate.
func (r *runner) insert(ctx context.Context, f *fileRow, meta *Meta, hasEmbedded bool, problem, problemMsg string) (bool, error) {
	n, damaged := r.newAsset(f, meta, hasEmbedded, problem)
	var assetID, folderID, dupOf int64
	var name string
	newFolder := false
	err := r.in.cat.Update(ctx, func(tx *catalog.Tx) error {
		assetID, dupOf, name, newFolder = 0, 0, "", false
		conn := tx.Conn()
		// A restore or another import can race the copy. Recheck under the writer
		// lock before allocating a folder, name or independent rendition key.
		id, err := tx.CheckImport(&n)
		if err != nil {
			return err
		}
		if id != 0 {
			dupOf = id
			return conn.Exec("UPDATE import_files SET state = 'duplicate', dup_of = ? WHERE import_id = ? AND idx = ?", id, r.id, f.idx)
		}
		before, err := conn.QueryInt64("SELECT count(*) FROM folders")
		if err != nil {
			return err
		}
		folder, err := tx.EnsureFolderPath(f.folder)
		if err != nil {
			return err
		}
		after, err := conn.QueryInt64("SELECT count(*) FROM folders")
		if err != nil {
			return err
		}
		newFolder = after != before
		folderID = folder.ID
		n.FolderID = folder.ID
		orig := cleanName(path.Base(f.rel))
		cand := f.destName
		for k := 2; ; k++ {
			n.Name = cand
			id, err := tx.InsertAsset(n)
			var ce *catalog.ConflictError
			switch {
			case err == nil:
				assetID, name = id, cand
			case errors.As(err, &ce) && ce.Code == "conflict":
				if cand = withSuffix(orig, k); catalog.Fold(cand) == catalog.Fold(f.destName) {
					cand = withSuffix(orig, k+1)
					k++
				}
				continue
			default:
				return err
			}
			break
		}
		var dmg, code, msg any
		if damaged != "" {
			dmg = damaged
		}
		if problem != "" {
			code, msg = problem, problemMsg
		}
		return conn.Exec(`UPDATE import_files SET state = 'inserted', asset_id = ?, dest_name = ?, damaged = ?, error = ?, message = ?
			WHERE import_id = ? AND idx = ?`, assetID, name, dmg, code, msg, r.id, f.idx)
	})
	if err != nil {
		return false, err
	}
	if dupOf != 0 {
		f.state, f.dupOf = stateDuplicate, dupOf
		os.Remove(filepath.Join(r.dir, shaHex(f.sha)+"."+inboxExt(f.rel)))
		r.fileDone(f)
		return false, nil
	}
	r.mu.Lock()
	f.state, f.assetID, f.destName, f.damaged = stateInserted, assetID, name, damaged
	f.errCode, f.message = problem, problemMsg
	r.mu.Unlock()
	if key := n.RenditionSHA(); key != f.sha {
		r.in.cfg.Cache.SeedRenditions(shaHex(f.sha), shaHex(key))
	}
	r.noteAsset(assetID, folderID, newFolder)
	if r.in.cfg.OnCommitted != nil {
		r.in.cfg.OnCommitted(assetID)
	}
	return true, nil
}

// noteAsset batches `assets` events (reason import) and sends `folders` when one was created.
func (r *runner) noteAsset(id, folderID int64, newFolder bool) {
	r.mu.Lock()
	r.ids = append(r.ids, id)
	if r.folderIDs == nil {
		r.folderIDs = map[int64]bool{}
	}
	r.folderIDs[folderID] = true
	r.newFolder = r.newFolder || newFolder
	r.anyInserted = true
	flush := len(r.ids) >= events.MaxAssetIDs || time.Since(r.flushedAt) >= time.Second
	r.mu.Unlock()
	if flush {
		r.flushAssets(false)
	}
}

func (r *runner) flushAssets(final bool) {
	r.mu.Lock()
	ids := r.ids
	var folders []int64
	for id := range r.folderIDs {
		folders = append(folders, id)
	}
	newFolder := r.newFolder
	anyInserted := r.anyInserted
	r.ids, r.folderIDs, r.newFolder, r.flushedAt = nil, nil, false, time.Now()
	if final {
		r.anyInserted = false
	}
	r.mu.Unlock()
	if newFolder {
		r.in.cfg.Events.Publish(events.Folders(events.FoldersImport))
	}
	if len(ids) > 0 {
		sort.Slice(folders, func(i, j int) bool { return folders[i] < folders[j] })
		r.in.cfg.Events.Publish(events.Assets(events.ReasonImport, ids, folders))
	}
	if final && (newFolder || anyInserted) {
		r.in.cfg.Events.Publish(events.Folders(events.FoldersCounts))
	}
}

// ---- stacks and completion ---------------------------------------------------------------

// stack makes RAW+JPEG pairs of this import one stack, RAW on top: a JPEG and a RAW with the
// same base name (final names, case-insensitive) in the same folder, at least one of them
// imported now and neither already stacked. Running it again changes nothing.
func (r *runner) stack(ctx context.Context) error {
	return r.in.cat.Update(ctx, func(tx *catalog.Tx) error {
		conn := tx.Conn()
		type member struct {
			id      int64
			name    string
			kind    string
			stacked bool
			mine    bool
		}
		groups := map[string][]member{}
		var keys []string
		q := conn.Query(`SELECT id, folder_id, name, kind, stack_id IS NOT NULL, ifnull(import_id, '') = ? FROM assets
			WHERE trashed_at IS NULL AND copy_of IS NULL AND kind IN ('raw', 'jpeg') AND folder_id IN (SELECT DISTINCT folder_id FROM assets WHERE import_id = ?)
			ORDER BY folder_id, name`, r.id, r.id)
		for q.Next() {
			base, _ := splitExt(q.Text(2))
			k := fmt.Sprintf("%d\x00%s", q.Int64(1), catalog.Fold(base))
			if _, ok := groups[k]; !ok {
				keys = append(keys, k)
			}
			groups[k] = append(groups[k], member{q.Int64(0), q.Text(2), q.Text(3), q.Int(4) != 0, q.Int(5) != 0})
		}
		if err := q.Err(); err != nil {
			return err
		}
		for _, k := range keys {
			var raw, jpg *member
			for i := range groups[k] {
				m := &groups[k][i]
				if m.stacked {
					continue
				}
				if m.kind == "raw" && raw == nil {
					raw = m
				}
				if m.kind == "jpeg" && jpg == nil {
					jpg = m
				}
			}
			if raw == nil || jpg == nil || !(raw.mine || jpg.mine) {
				continue
			}
			if err := tx.SetStack(raw.id, jpg.id); err != nil {
				return err
			}
		}
		return nil
	})
}

// finish marks the import done (or cancelled) when no file is left to copy, catalogue or hand
// off, and tidies its inbox directory.
func (r *runner) finish(ctx context.Context) (finished, cancelled bool, err error) {
	for _, f := range r.rows {
		switch f.state {
		case statePending, stateCopied, stateInserted:
			return false, false, nil
		case stateCancelled:
			cancelled = true
		}
	}
	state := importDone
	if cancelled {
		state = importCancelled
	}
	err = r.in.cat.Update(ctx, func(tx *catalog.Tx) error {
		// Duplicates of an earlier file of this import were found before that file had its asset:
		// link them now, so a later scan recognises them without reading them.
		if err := tx.Conn().Exec(`UPDATE import_files SET dup_of = (SELECT id FROM assets
				WHERE copy_of IS NULL AND trashed_at IS NULL
				AND ((file_sha256 IS NULL AND sha256 = import_files.sha) OR file_sha256 = import_files.sha) ORDER BY id LIMIT 1)
			WHERE import_id = ? AND state = 'duplicate' AND dup_of IS NULL AND sha IS NOT NULL`, r.id); err != nil {
			return err
		}
		return tx.Conn().Exec("UPDATE imports SET state = ?, finished_at = ? WHERE import_id = ?", state,
			catalog.FormatTime(tx.Now()), r.id)
	})
	if err != nil {
		return false, false, err
	}
	os.Remove(r.tmp)
	os.Remove(r.dir) // only when empty: files handed off stay until their store operation adopts them
	return true, cancelled, nil
}
