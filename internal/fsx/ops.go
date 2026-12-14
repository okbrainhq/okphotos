package fsx

import (
	"context"
	"crypto/sha256"
	"errors"
	"fmt"
	"io"
	"io/fs"
	"os"
	"sort"
	"strconv"
	"syscall"
	"time"
)

// Steps lists every step name a call can run, in no particular order. Faults and kill points
// (Faulty) name these; a crash matrix can iterate over them.
var Steps = []string{
	"marker",
	"put.check", "put.create", "put.write", "put.sync", "put.close", "put.mtime", "put.recheck",
	"put.rename", "put.syncdir", "put.cleanup",
	"fetch.open", "fetch.read", "fetch.close",
	"stat",
	"rename.stat", "rename.check", "rename.rename", "rename.syncdir",
	"remove.stat", "remove.unlink",
	"mkdir.stat", "mkdir.mkdir",
	"walk.stat", "walk.readdir", "walk.lstat",
	"statfs",
	"probe.rmdir",
}

// ---- Put ----------------------------------------------------------------------------------

// Put writes a new file at rel (STORAGE.md 5.2): `.<name>.part-x<8 hex>` with O_EXCL, size bytes
// front to back in 1 MiB blocks, fsync, close, mtime (best effort; zero skips it), a fresh
// marker check and a check that rel (or a case-folded twin) is still absent, then a rename that
// does not replace. On any failure the temp file is removed, best effort. The parent directory
// must exist.
func (d *Dir) Put(rel string, src io.Reader, size int64, mtime time.Time) error {
	return d.putTok("put", rel, randomToken(), src, size, mtime)
}

// PutPart is Put whose temp name carries the operation id: `.<name>.part-<op>`.
func (d *Dir) PutPart(op int64, rel string, src io.Reader, size int64, mtime time.Time) error {
	if op < 0 {
		return d.wrap("put", rel, "", fmt.Errorf("%w: negative op id", ErrBadPath))
	}
	return d.putTok("put", rel, strconv.FormatInt(op, 10), src, size, mtime)
}

func (d *Dir) putTok(method, rel, tok string, src io.Reader, size int64, mtime time.Time) error {
	if err := ValidRel(rel); err != nil {
		return d.wrap(method, rel, "", err)
	}
	if IsPartName(rel) {
		return d.wrap(method, rel, "", fmt.Errorf("%w: a temp name is not a destination", ErrBadPath))
	}
	if src == nil || size < 0 {
		return d.wrap(method, rel, "", fmt.Errorf("%w: no source or negative size", ErrBadPath))
	}
	return d.run(method, rel, callOpts{transfer: true, mutate: true}, func(c *call) error {
		if d.Path().IsOKDisk() {
			return c.putRemote(rel, src, size)
		}
		return d.put(c, rel, tok, src, size, mtime, true)
	})
}

func (d *Dir) put(c *call, rel, tok string, src io.Reader, size int64, mtime time.Time, marker bool) error {
	dir, _ := splitRel(rel)
	partRel := partNameToken(rel, tok)
	_, partName := splitRel(partRel)
	partAbs, finalAbs := d.abs(partRel), d.abs(rel)

	if err := c.checkAbsent("put.check", rel, ""); err != nil {
		return err
	}
	var f *os.File
	if err := c.step("put.create", partAbs, func(inject) error {
		var err error
		f, err = d.openFile(partAbs, os.O_WRONLY|os.O_CREATE|os.O_EXCL, 0o644)
		return err
	}); err != nil {
		if errors.Is(err, fs.ErrExist) {
			return c.stepErr("put.create", fmt.Errorf("%w: leftover temp file %s (RemovePart first)", ErrExists, partName))
		}
		return err
	}
	committed, closed := false, false
	defer func() {
		if committed {
			return
		}
		if !closed {
			f.Close()
		}
		// No new system call on a root the watchdog gave up on; verify finds the leftover.
		if !c.abandoned.Load() {
			_ = c.step("put.cleanup", partAbs, func(inject) error { return os.Remove(partAbs) })
		}
	}()

	bs := int64(BlockSize)
	if size < bs {
		bs = size
	}
	buf := make([]byte, bs)
	var done int64
	for done < size {
		want := size - done
		if want > bs {
			want = bs
		}
		m, rerr := io.ReadFull(src, buf[:want])
		if m > 0 {
			chunk := buf[:m]
			if err := c.step("put.write", partAbs, func(in inject) error {
				if in.short && len(chunk) > 1 {
					if _, err := f.Write(chunk[:len(chunk)/2]); err != nil {
						return err
					}
					return io.ErrShortWrite
				}
				n, err := f.Write(chunk)
				if err == nil && n < len(chunk) {
					err = io.ErrShortWrite
				}
				return err
			}); err != nil {
				return err
			}
			done += int64(m)
		}
		if rerr != nil {
			if rerr == io.EOF || rerr == io.ErrUnexpectedEOF {
				return c.stepErr("put.write", fmt.Errorf("%w: the source ended after %d of %d bytes", ErrShortWrite, done, size))
			}
			return userError{fmt.Errorf("fsx: reading the source: %w", rerr)}
		}
	}
	var one [1]byte
	if n, _ := io.ReadFull(src, one[:]); n > 0 {
		return c.stepErr("put.write", fmt.Errorf("%w: the source is longer than %d bytes", ErrShortWrite, size))
	}
	if err := c.step("put.sync", partAbs, func(inject) error { return syncFile(f) }); err != nil {
		return err
	}
	closed = true
	if err := c.step("put.close", partAbs, func(inject) error { return f.Close() }); err != nil {
		return err
	}
	if !mtime.IsZero() {
		// Best effort: a mount may not pass mtime on. An error here is ignored.
		if err := c.step("put.mtime", partAbs, func(inject) error { return os.Chtimes(partAbs, mtime, mtime) }); errors.Is(err, errAbandoned) {
			return err
		}
	}
	if err := c.checkAbsent("put.recheck", rel, partName); err != nil {
		return err
	}
	if marker {
		// The file becomes visible next: the marker must still be there (I8).
		if err := c.checkMarker(true); err != nil {
			return err
		}
	}
	if err := c.step("put.rename", finalAbs, func(inject) error { return renameNoReplace(partAbs, finalAbs) }); err != nil {
		return renameFailed(err)
	}
	committed = true
	_ = c.step("put.syncdir", d.abs(dir), func(inject) error { return syncDir(d.abs(dir)) })
	return nil
}

// renameFailed marks a rename error permanent (ErrRenameFailed) unless the destination existed.
func renameFailed(err error) error {
	var fe *Error
	if errors.As(err, &fe) && fe.Kind == nil {
		fe.Kind = ErrRenameFailed
	}
	return err
}

// checkAbsent returns ErrExists when rel, or a name in its directory equal to its name under
// case folding (other than skip), exists. A missing parent directory is ErrNotExist.
func (c *call) checkAbsent(step, rel, skip string) error {
	d := c.d
	dir, name := splitRel(rel)
	return c.step(step, d.abs(rel), func(inject) error {
		if _, err := os.Lstat(d.abs(rel)); err == nil {
			// On case-insensitive volumes Lstat also finds the source of a
			// case-only rename. Check the actual directory entries below;
			// a distinct entry (even a hard link) is still a collision.
			if skip == "" || skip == name || !SameName(skip, name) {
				return fmt.Errorf("%w: %s", ErrExists, name)
			}
		} else if !errors.Is(err, fs.ErrNotExist) {
			return err
		}
		names, err := d.readNames(d.abs(dir))
		if err != nil {
			if errors.Is(err, fs.ErrNotExist) {
				return fmt.Errorf("%w: parent directory %q", ErrNotExist, dir)
			}
			return err
		}
		for _, n := range names {
			if n != skip && SameName(n, name) {
				return fmt.Errorf("%w: %s (same name as %s under case folding)", ErrExists, n, name)
			}
		}
		return nil
	})
}

func (d *Dir) readNames(dirAbs string) ([]string, error) {
	f, err := d.openFile(dirAbs, os.O_RDONLY|syscall.O_DIRECTORY, 0)
	if err != nil {
		return nil, err
	}
	defer f.Close()
	return f.Readdirnames(-1)
}

// ---- Fetch --------------------------------------------------------------------------------

// Fetch opens rel read-only and streams it once, front to back in 1 MiB blocks, into dst while
// hashing. It returns the SHA-256 and the byte count. Fewer (or more) bytes than the open file's
// size is ErrShortRead. An error from dst is returned as it is, inside an *Error.
func (d *Dir) Fetch(rel string, dst io.Writer) (sha [32]byte, n int64, err error) {
	return d.fetchCtx(context.Background(), rel, dst)
}

// FetchContext is like Volume.Fetch, propagating ctx cancellation through transfer queue waits,
// OKDisk HTTP requests/streams, and local block reads without marking the volume offline on
// cancellation. It preserves the Volume interface and works with *Dir, *Faulty, wrappers
// implementing FetchContext or Unwrap() Volume, and custom Volume implementations.
func FetchContext(ctx context.Context, v Volume, rel string, dst io.Writer) (sha [32]byte, n int64, err error) {
	if isNilVolume(v) {
		return sha, 0, &Error{Op: "fetch", Rel: rel, Kind: ErrBadPath, Err: errors.New("nil volume")}
	}
	if ctx == nil {
		ctx = context.Background()
	}
	if fc, ok := v.(interface {
		FetchContext(ctx context.Context, rel string, dst io.Writer) ([32]byte, int64, error)
	}); ok {
		return fc.FetchContext(ctx, rel, dst)
	}
	if d, ok := unwrapDir(v); ok {
		return d.fetchCtx(ctx, rel, dst)
	}
	if err := ValidRel(rel); err != nil {
		return sha, 0, &Error{Op: "fetch", Role: v.Role(), Rel: rel, Kind: ErrBadPath, Err: err}
	}
	if dst == nil {
		return sha, 0, &Error{Op: "fetch", Role: v.Role(), Rel: rel, Kind: ErrBadPath, Err: fmt.Errorf("%w: no destination", ErrBadPath)}
	}
	if err := ctx.Err(); err != nil {
		return sha, 0, err
	}
	sum, n, err := v.Fetch(rel, ctxWriter{ctx: ctx, w: dst})
	if err != nil {
		if cerr := ctx.Err(); cerr != nil && !errors.Is(err, cerr) {
			return sha, 0, cerr
		}
		return sha, 0, err
	}
	return sum, n, nil
}

type ctxWriter struct {
	ctx context.Context
	w   io.Writer
}

func (cw ctxWriter) Write(p []byte) (int, error) {
	if err := cw.ctx.Err(); err != nil {
		return 0, err
	}
	return cw.w.Write(p)
}

func (d *Dir) fetchCtx(ctx context.Context, rel string, dst io.Writer) (sha [32]byte, n int64, err error) {
	if err := ValidRel(rel); err != nil {
		return sha, 0, d.wrap("fetch", rel, "", err)
	}
	if dst == nil {
		return sha, 0, d.wrap("fetch", rel, "", fmt.Errorf("%w: no destination", ErrBadPath))
	}
	var sum [32]byte
	var result int64
	err = d.run("fetch", rel, callOpts{ctx: ctx, transfer: true}, func(c *call) error {
		if err := c.ctx.Err(); err != nil {
			return err
		}
		if d.Path().IsOKDisk() {
			var e error
			sum, result, e = c.fetchRemote(rel, dst)
			return e
		}
		abs := d.abs(rel)
		var f *os.File
		var size int64
		if err := c.step("fetch.open", abs, func(inject) error {
			var err error
			f, err = d.openFile(abs, os.O_RDONLY|syscall.O_NOFOLLOW, 0)
			if err != nil {
				if errors.Is(err, syscall.ELOOP) {
					return fmt.Errorf("%w: symbolic link", ErrBadPath)
				}
				return err
			}
			fi, err := f.Stat()
			if err != nil {
				f.Close()
				return err
			}
			if !fi.Mode().IsRegular() {
				f.Close()
				return fmt.Errorf("%w: not a regular file", ErrBadPath)
			}
			size = fi.Size()
			return nil
		}); err != nil {
			return err
		}
		closed := false
		defer func() {
			if !closed {
				f.Close()
			}
		}()
		h := sha256.New()
		var total int64
		bs := int64(BlockSize)
		if size < bs && size > 0 {
			bs = size
		}
		buf := make([]byte, bs)
		for {
			if err := c.ctx.Err(); err != nil {
				return err
			}
			var m int
			var eof bool
			if err := c.step("fetch.read", abs, func(in inject) error {
				if in.short {
					eof = true
					return nil
				}
				var rerr error
				m, rerr = io.ReadFull(f, buf)
				if rerr == io.EOF || rerr == io.ErrUnexpectedEOF {
					eof = true
					return nil
				}
				return rerr
			}); err != nil {
				return err
			}
			if m > 0 {
				if err := c.ctx.Err(); err != nil {
					return err
				}
				h.Write(buf[:m])
				if _, werr := dst.Write(buf[:m]); werr != nil {
					return userError{fmt.Errorf("fsx: writing the destination: %w", werr)}
				}
				total += int64(m)
				c.tick()
			}
			if eof {
				break
			}
		}
		closed = true
		_ = c.step("fetch.close", abs, func(inject) error { return f.Close() })
		if total != size {
			return c.stepErr("fetch.read", fmt.Errorf("%w: read %d bytes, the file has %d", ErrShortRead, total, size))
		}
		copy(sum[:], h.Sum(nil))
		result = total
		return nil
	})
	if err != nil {
		return sha, 0, err
	}
	return sum, result, nil
}

// ---- Stat ---------------------------------------------------------------------------------

// Stat makes one lstat. A missing file is ErrNotExist; a directory or symbolic link is
// ErrBadPath.
func (d *Dir) Stat(rel string) (size int64, mtime time.Time, err error) {
	if err := ValidRel(rel); err != nil {
		return 0, time.Time{}, d.wrap("stat", rel, "", err)
	}
	err = d.run("stat", rel, callOpts{}, func(c *call) error {
		if d.Path().IsOKDisk() {
			s, e := c.statRemote(rel)
			if e != nil {
				return e
			}
			if *s.Dir {
				return ErrBadPath
			}
			size, mtime = *s.Size, time.Unix(*s.Mtime, 0)
			return nil
		}
		return c.step("stat", d.abs(rel), func(inject) error {
			fi, err := os.Lstat(d.abs(rel))
			if err != nil {
				return err
			}
			if !fi.Mode().IsRegular() {
				return fmt.Errorf("%w: not a regular file", ErrBadPath)
			}
			size, mtime = fi.Size(), fi.ModTime()
			return nil
		})
	})
	if err != nil {
		return 0, time.Time{}, err
	}
	return size, mtime, nil
}

// ---- Rename -------------------------------------------------------------------------------

// Rename renames a file inside this root. It never overwrites: ErrExists when newRel, or a
// case-folded twin of it, exists. The parent of newRel must exist. ErrNotExist when oldRel is
// missing. Any other failure (EXDEV included) is ErrRenameFailed, permanent, reported as is.
func (d *Dir) Rename(oldRel, newRel string) error {
	for _, r := range []string{oldRel, newRel} {
		if err := ValidRel(r); err != nil {
			return d.wrap("rename", oldRel, "", err)
		}
	}
	if IsPartName(newRel) {
		return d.wrap("rename", oldRel, "", fmt.Errorf("%w: a temp name is not a destination", ErrBadPath))
	}
	return d.run("rename", oldRel, callOpts{mutate: true}, func(c *call) error {
		if d.Path().IsOKDisk() {
			return c.post("rename", oldRel, newRel, nil, 0)
		}
		oldAbs, newAbs := d.abs(oldRel), d.abs(newRel)
		if err := c.step("rename.stat", oldAbs, func(inject) error {
			fi, err := os.Lstat(oldAbs)
			if err != nil {
				return err
			}
			if !fi.Mode().IsRegular() {
				return fmt.Errorf("%w: not a regular file", ErrBadPath)
			}
			return nil
		}); err != nil {
			return err
		}
		skip := ""
		od, on := splitRel(oldRel)
		if nd, _ := splitRel(newRel); od == nd {
			skip = on // a case-only rename does not collide with itself
		}
		if err := c.checkAbsent("rename.check", newRel, skip); err != nil {
			return err
		}
		if err := c.step("rename.rename", newAbs, func(inject) error { return renameNoReplace(oldAbs, newAbs) }); err != nil {
			return renameFailed(err)
		}
		nd, _ := splitRel(newRel)
		_ = c.step("rename.syncdir", d.abs(nd), func(inject) error { return syncDir(d.abs(nd)) })
		return nil
	})
}

// ---- Remove -------------------------------------------------------------------------------

// Remove removes one file. A missing file is success (after a fresh marker check, so an
// unmounted root is reported offline rather than "already removed"). It never removes a
// directory.
func (d *Dir) Remove(rel string) error {
	if err := ValidRel(rel); err != nil {
		return d.wrap("remove", rel, "", err)
	}
	return d.remove("remove", rel)
}

// RemovePart removes the temp file `.<name>.part-<op>` of a Put of rel by operation op.
func (d *Dir) RemovePart(op int64, rel string) error {
	if err := ValidRel(rel); err != nil {
		return d.wrap("remove_part", rel, "", err)
	}
	if op < 0 {
		return d.wrap("remove_part", rel, "", fmt.Errorf("%w: negative op id", ErrBadPath))
	}
	if d.Path().IsOKDisk() {
		return nil
	} // OKDisk owns and cleans its staging files.
	return d.remove("remove_part", PartName(rel, op))
}

func (d *Dir) remove(method, rel string) error {
	return d.run(method, rel, callOpts{mutate: true}, func(c *call) error {
		if d.Path().IsOKDisk() {
			err := c.post("remove", rel, "", nil, 0)
			if errors.Is(err, ErrNotExist) {
				return nil
			}
			return err
		}
		abs := d.abs(rel)
		missing := false
		if err := c.step("remove.stat", abs, func(inject) error {
			fi, err := os.Lstat(abs)
			if errors.Is(err, fs.ErrNotExist) {
				missing = true
				return nil
			}
			if err != nil {
				return err
			}
			if fi.IsDir() {
				return fmt.Errorf("%w: a directory", ErrBadPath)
			}
			return nil
		}); err != nil {
			return err
		}
		if !missing {
			err := c.step("remove.unlink", abs, func(inject) error { return os.Remove(abs) })
			if err == nil || !errors.Is(err, fs.ErrNotExist) {
				return err
			}
		}
		// "Already gone" is only true if the root is really there.
		return c.checkMarker(true)
	})
}

// ---- MkdirAll -----------------------------------------------------------------------------

// MkdirAll creates the directory rel and its parents. Existing directories are success.
func (d *Dir) MkdirAll(rel string) error {
	if err := ValidRel(rel); err != nil {
		return d.wrap("mkdir", rel, "", err)
	}
	return d.run("mkdir", rel, callOpts{mutate: true}, func(c *call) error {
		if d.Path().IsOKDisk() {
			return c.post("mkdir", rel, "", nil, 0)
		}
		exists := false
		if err := c.step("mkdir.stat", d.abs(rel), func(inject) error {
			fi, err := os.Lstat(d.abs(rel))
			if errors.Is(err, fs.ErrNotExist) {
				return nil
			}
			if err != nil {
				return err
			}
			if !fi.IsDir() {
				return fmt.Errorf("%w: exists and is not a directory", ErrBadPath)
			}
			exists = true
			return nil
		}); err != nil || exists {
			return err
		}
		cur := ""
		for _, seg := range splitAll(rel) {
			cur = joinRel(cur, seg)
			p := d.abs(cur)
			if err := c.step("mkdir.mkdir", p, func(inject) error {
				err := os.Mkdir(p, 0o755)
				if err == nil || !errors.Is(err, fs.ErrExist) {
					return err
				}
				fi, serr := os.Lstat(p)
				if serr != nil {
					return serr
				}
				if !fi.IsDir() {
					return fmt.Errorf("%w: %s exists and is not a directory", ErrBadPath, cur)
				}
				return nil
			}); err != nil {
				return err
			}
		}
		return nil
	})
}

func splitAll(rel string) []string {
	var out []string
	for rel != "" {
		i := 0
		for i < len(rel) && rel[i] != '/' {
			i++
		}
		out = append(out, rel[:i])
		if i == len(rel) {
			break
		}
		rel = rel[i+1:]
	}
	return out
}

// ---- Walk ---------------------------------------------------------------------------------

type walkEnt struct {
	name    string
	dir     bool
	regular bool
	size    int64
	mtime   time.Time
}

// Walk calls fn for every regular file under rel ("" is the whole root), depth first, names
// sorted within a directory on local disks (OKDisk streams in server order). It skips `.okphotos/` at the top of the root and reports `.part-`
// files like any other. Each directory is read as one watched call; fn runs outside the
// watchdog. An error from fn stops the walk and is returned as it is.
func (d *Dir) Walk(rel string, fn func(rel string, size int64, mtime time.Time) error) error {
	if err := cleanRelForWalk(rel); err != nil {
		return d.wrap("walk", rel, "", err)
	}
	if fn == nil {
		return d.wrap("walk", rel, "", fmt.Errorf("%w: no callback", ErrBadPath))
	}
	if d.Path().IsOKDisk() {
		return d.run("walk", rel, callOpts{}, func(c *call) error { return c.walkRemote(rel, fn) })
	}
	if rel != "" {
		err := d.run("walk", rel, callOpts{}, func(c *call) error {
			return c.step("walk.stat", d.abs(rel), func(inject) error {
				fi, err := os.Lstat(d.abs(rel))
				if err != nil {
					return err
				}
				if !fi.IsDir() {
					return fmt.Errorf("%w: not a directory", ErrBadPath)
				}
				return nil
			})
		})
		if err != nil {
			return err
		}
	}
	return d.walkDir(rel, fn)
}

func (d *Dir) walkDir(rel string, fn func(string, int64, time.Time) error) error {
	var ents []walkEnt
	err := d.run("walk", rel, callOpts{}, func(c *call) error {
		var names []string
		if err := c.step("walk.readdir", d.abs(rel), func(inject) error {
			var err error
			names, err = d.readNames(d.abs(rel))
			return err
		}); err != nil {
			return err
		}
		sort.Strings(names)
		for _, n := range names {
			if rel == "" && n == MarkerDir {
				continue
			}
			p := d.abs(joinRel(rel, n))
			var e walkEnt
			gone := false
			if err := c.step("walk.lstat", p, func(inject) error {
				fi, err := os.Lstat(p)
				if errors.Is(err, fs.ErrNotExist) {
					gone = true // removed since the listing
					return nil
				}
				if err != nil {
					return err
				}
				e = walkEnt{name: n, dir: fi.IsDir(), regular: fi.Mode().IsRegular(), size: fi.Size(), mtime: fi.ModTime()}
				return nil
			}); err != nil {
				return err
			}
			if !gone {
				ents = append(ents, e)
			}
		}
		return nil
	})
	if err != nil {
		return err
	}
	for _, e := range ents {
		child := joinRel(rel, e.name)
		switch {
		case e.dir:
			if err := d.walkDir(child, fn); err != nil {
				return err
			}
		case e.regular:
			if err := fn(child, e.size, e.mtime); err != nil {
				return err
			}
		}
	}
	return nil
}

// ---- free space ---------------------------------------------------------------------------

// FreeSpace returns the free space the file system reports for unprivileged users. A hint only:
// a network mount may report nonsense.
func (d *Dir) FreeSpace() (int64, error) {
	if d.Path().IsOKDisk() {
		return 0, errors.ErrUnsupported
	}
	var free int64
	err := d.run("statfs", "", callOpts{}, func(c *call) error {
		return c.step("statfs", d.root, func(inject) error {
			var err error
			free, err = statfsFree(d.root)
			return err
		})
	})
	if err != nil {
		return 0, err
	}
	return free, nil
}

// removeDir removes an empty directory (the probe's own directory only).
func (d *Dir) removeDir(rel string) error {
	return d.run("rmdir", rel, callOpts{mutate: true}, func(c *call) error {
		if d.Path().IsOKDisk() {
			return c.post("rmdir", rel, "", nil, 0)
		}
		return c.step("probe.rmdir", d.abs(rel), func(inject) error { return syscall.Rmdir(d.abs(rel)) })
	})
}
