package cache

import (
	"crypto/sha256"
	"encoding/hex"
	"errors"
	"fmt"
	"hash"
	"io"
	"os"
	"path/filepath"
	"syscall"
)

// Writer streams one entry into CACHE/tmp/ while hashing it. Nothing is visible under the
// entry's name until Commit. Exactly one of Commit, CommitPinned or Abort must be called.
// A Writer is not safe for concurrent use.
type Writer struct {
	c    *Cache
	kind Kind
	key  Key
	name string
	f    *os.File
	h    hash.Hash
	n    int64
	err  error // first write error
	done bool
}

// Create starts writing the entry (kind, key).
func (c *Cache) Create(kind Kind, key Key) (*Writer, error) {
	key, err := kind.normalize(key)
	if err != nil {
		return nil, err
	}
	f, err := os.CreateTemp(c.tmpDir(), kind.String()+"-*")
	if err != nil {
		return nil, fmt.Errorf("cache: %w", err)
	}
	return &Writer{c: c, kind: kind, key: key, name: kind.name(key), f: f, h: sha256.New()}, nil
}

// Write appends to the temp file and the running hash.
func (w *Writer) Write(p []byte) (int, error) {
	if w.done {
		return 0, ErrWriterClosed
	}
	if w.err != nil {
		return 0, w.err
	}
	n, err := w.f.Write(p)
	w.h.Write(p[:n])
	w.n += int64(n)
	if err != nil {
		w.err = fmt.Errorf("cache: %w", err)
		return n, w.err
	}
	return n, nil
}

// Sum returns the SHA-256 of the bytes written so far.
func (w *Writer) Sum() [32]byte {
	var s [32]byte
	copy(s[:], w.h.Sum(nil))
	return s
}

// Size returns the number of bytes written so far.
func (w *Writer) Size() int64 { return w.n }

// Abort discards the temp file. It is a no-op after Commit.
func (w *Writer) Abort() {
	if w.done {
		return
	}
	w.done = true
	w.f.Close()
	os.Remove(w.f.Name())
}

// Commit makes the entry visible: fsync, close, verify, rename into place, fsync the directory.
// An Originals entry must hash to its key's SHA, otherwise the file is discarded and the error
// wraps ErrHashMismatch. An existing entry with the same name is replaced. The new entry is the
// most recently used of its kind; it is not pinned, so an entry larger than the whole cap may be
// evicted at once (use CommitPinned to keep it). Writing a thumbnail or preview with rev N
// removes the unpinned ones of the same asset with a lower rev.
func (w *Writer) Commit() (Entry, error) {
	return w.commit(nil)
}

// CommitPinned is Commit returning a pinned Handle, so the entry cannot be evicted before the
// caller has used it.
func (w *Writer) CommitPinned() (*Handle, error) {
	var h *Handle
	if _, err := w.commit(func(e Entry) {
		w.c.pins[pinKey{e.Kind, e.Name}]++
		h = w.c.newHandle(e)
	}); err != nil {
		return nil, err
	}
	return h, nil
}

// commit does the work of Commit. underLock, if not nil, runs with the cache lock held after the
// entry is indexed and before eviction, so pins it takes protect the new entry.
func (w *Writer) commit(underLock func(Entry)) (Entry, error) {
	if w.done {
		return Entry{}, ErrWriterClosed
	}
	w.done = true
	tmp := w.f.Name()
	fail := func(err error) (Entry, error) {
		os.Remove(tmp)
		return Entry{}, err
	}
	if w.err != nil {
		w.f.Close()
		return fail(w.err)
	}
	if err := w.f.Sync(); err != nil {
		w.f.Close()
		return fail(fmt.Errorf("cache: fsync: %w", err))
	}
	if err := w.f.Close(); err != nil {
		return fail(fmt.Errorf("cache: close: %w", err))
	}
	if w.kind == Originals {
		if got := hex.EncodeToString(w.h.Sum(nil)); got != w.key.SHA {
			return fail(fmt.Errorf("%w: %s: got %s after %d bytes", ErrHashMismatch, w.name, got, w.n))
		}
	}
	c := w.c
	final := c.path(w.kind, w.name)
	dir := filepath.Dir(final)
	if err := c.mkdirFor(dir, w.kind); err != nil {
		return fail(fmt.Errorf("cache: %w", err))
	}
	c.mu.Lock()
	if err := c.renameFn(tmp, final); err != nil {
		if errors.Is(err, syscall.EXDEV) {
			c.mu.Unlock()
			localTmp, cerr := copyToDir(tmp, dir, ".cache-exdev-*")
			if cerr != nil {
				return fail(fmt.Errorf("cache: %w", cerr))
			}
			c.mu.Lock()
			if rerr := c.renameFn(localTmp, final); rerr != nil {
				c.mu.Unlock()
				_ = os.Remove(localTmp)
				return fail(fmt.Errorf("cache: %w", rerr))
			}
			_ = os.Remove(tmp)
		} else {
			c.mu.Unlock()
			return fail(fmt.Errorf("cache: %w", err))
		}
	}
	e := Entry{Kind: w.kind, Key: w.key, Name: w.name, Bytes: w.n, LastUsed: c.now()}
	c.idx.Add(e)
	c.dropOlderRevsLocked(w.kind, w.key)
	if underLock != nil {
		underLock(e)
	}
	_, evicted := c.evictLocked(w.kind, c.caps[w.kind])
	fn := c.onEvict
	c.mu.Unlock()
	notifyEvicted(fn, evicted)
	// The entry is complete under its name; an fsync error leaves only the durability of the
	// rename in doubt, and a cache entry lost in a crash is fetched again.
	_ = syncCacheDir(dir, w.kind)
	e.Path = final
	return e, nil
}

// Put writes r as the entry (kind, key) and commits it. See Writer.Commit.
func (c *Cache) Put(kind Kind, key Key, r io.Reader) (Entry, error) {
	w, err := c.Create(kind, key)
	if err != nil {
		return Entry{}, err
	}
	if _, err := io.Copy(w, r); err != nil {
		w.Abort()
		return Entry{}, err
	}
	return w.Commit()
}

// copyToDir copies src into a new fsynced temp file inside dir (for EXDEV fallback when TempDir
// lives on another filesystem than CACHE).
func copyToDir(src, dir, pattern string) (string, error) {
	in, err := os.Open(src)
	if err != nil {
		return "", err
	}
	defer in.Close()
	out, err := os.CreateTemp(dir, pattern)
	if err != nil {
		return "", err
	}
	name := out.Name()
	fail := func(err error) (string, error) {
		_ = out.Close()
		_ = os.Remove(name)
		return "", err
	}
	if _, err := io.Copy(out, in); err != nil {
		return fail(err)
	}
	if err := out.Sync(); err != nil {
		return fail(err)
	}
	if err := out.Close(); err != nil {
		_ = os.Remove(name)
		return "", err
	}
	return name, nil
}

// SeedRenditions gives a re-import its own revision-zero thumbnail and preview
// from the first decode. Never copy edited revisions. As with other cache writes,
// a miss or a failed put is harmless: the image can be generated on demand.
func (c *Cache) SeedRenditions(fileSHA, renditionSHA string) {
	for _, kind := range []Kind{Thumbs, Previews} {
		h, err := c.Get(kind, Key{SHA: fileSHA})
		if err != nil {
			continue
		}
		if f, err := h.Open(); err == nil {
			_, _ = c.Put(kind, Key{SHA: renditionSHA}, f)
			f.Close()
		}
		h.Release()
	}
}
