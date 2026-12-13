package cache

import (
	"errors"
	"fmt"
	"io"
	"os"
	"path/filepath"
	"syscall"
)

// Adopt turns a verified inbox file into the cache copy of an original (STORAGE.md 6, end of
// the store operation). src must be a file whose SHA-256 the caller has already verified to be
// key.SHA.
//
//   - Same file system: src is renamed into originals/ (no copy) and both directories are
//     fsynced. The bytes are trusted, not re-hashed.
//   - Different file systems: src is copied through tmp/ (hashed, fsynced, verified, renamed),
//     then src is removed and its directory fsynced. A hash mismatch returns ErrHashMismatch and
//     leaves src in place.
//   - If the originals cap cannot hold the file even after evicting every unpinned original,
//     Adopt returns ErrNoRoom and leaves src untouched; the caller then simply removes the inbox
//     copy.
//
// The adopted entry is the most recently used original. It is not pinned.
func (c *Cache) Adopt(src string, key Key) (Entry, error) {
	key, err := Originals.normalize(key)
	if err != nil {
		return Entry{}, err
	}
	name := Originals.name(key)
	info, err := os.Stat(src)
	if err != nil {
		return Entry{}, fmt.Errorf("cache: adopt: %w", err)
	}
	if !info.Mode().IsRegular() {
		return Entry{}, fmt.Errorf("cache: adopt: %s is not a regular file", src)
	}
	size := info.Size()

	c.mu.Lock()
	capb := c.caps[Originals]
	room := capb == Unlimited || (capb > 0 && size <= capb-c.pinnedBytesLocked(Originals, name))
	c.mu.Unlock()
	if !room {
		return Entry{}, ErrNoRoom
	}

	final := c.path(Originals, name)
	dir := filepath.Dir(final)
	if err := c.mkdirDurable(dir); err != nil {
		return Entry{}, fmt.Errorf("cache: adopt: %w", err)
	}

	c.mu.Lock()
	err = c.renameFn(src, final)
	if err == nil {
		e := Entry{Kind: Originals, Key: key, Name: name, Bytes: size, LastUsed: c.now()}
		c.idx.Add(e)
		_, evicted := c.evictLocked(Originals, c.caps[Originals])
		fn := c.onEvict
		c.mu.Unlock()
		notifyEvicted(fn, evicted)
		_ = syncDir(dir)
		_ = syncDir(filepath.Dir(src))
		e.Path = final
		return e, nil
	}
	c.mu.Unlock()
	if !errors.Is(err, syscall.EXDEV) {
		return Entry{}, fmt.Errorf("cache: adopt: %w", err)
	}

	// Different file systems: copy, verify, then remove the source.
	in, err := os.Open(src)
	if err != nil {
		return Entry{}, fmt.Errorf("cache: adopt: %w", err)
	}
	defer in.Close()
	w, err := c.Create(Originals, key)
	if err != nil {
		return Entry{}, err
	}
	if _, err := io.Copy(w, in); err != nil {
		w.Abort()
		return Entry{}, fmt.Errorf("cache: adopt: %w", err)
	}
	e, err := w.Commit()
	if err != nil {
		return Entry{}, err
	}
	if err := os.Remove(src); err != nil && !os.IsNotExist(err) {
		return e, fmt.Errorf("cache: adopt: copied, but removing the inbox copy failed: %w", err)
	}
	_ = syncDir(filepath.Dir(src))
	return e, nil
}
