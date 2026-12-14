package cache

import (
	"errors"
	"fmt"
	"os"
	"path/filepath"
	"runtime"
	"sort"
	"strings"
	"sync"
	"syscall"
	"time"
)

// GB is a decimal gigabyte, the unit of the caps in PLAN.md.
const GB int64 = 1_000_000_000

// Unlimited as a cap means the kind is never evicted.
const Unlimited int64 = -1

// MaxOriginalsCap is the upper bound of the default originals cap (STORAGE.md 6).
const MaxOriginalsCap = 100 * GB

// DefaultCaps are the caps used for kinds missing from Config.Caps. The originals default is
// computed at Open by DefaultOriginalsCap; thumbnails are always Unlimited.
var DefaultCaps = map[Kind]int64{
	Previews: 10 * GB,
	Embedded: 5 * GB,
	Proxies:  20 * GB,
}

// Errors.
var (
	ErrNotFound      = errors.New("cache: no such entry")
	ErrPinned        = errors.New("cache: entry is pinned")
	ErrHashMismatch  = errors.New("cache: content does not match its SHA-256")
	ErrNoRoom        = errors.New("cache: no room under the cap")
	ErrNotEvictable  = errors.New("cache: kind is not evictable")
	ErrWriterClosed  = errors.New("cache: writer already committed or aborted")
	errFetchAbandons = errors.New("cache: fetch did not complete")
)

// Config configures Open.
type Config struct {
	// Dir is the CACHE directory. It is created (mode 0700) if missing. One Cache per
	// directory: the daemon's STATE lock makes the process the only owner.
	Dir string
	// Caps holds byte caps per kind. A missing kind gets DefaultCaps, or for Originals
	// DefaultOriginalsCap(Dir); Unlimited disables eviction. The Thumbs entry is ignored.
	// The originals default is meant to be computed once, when the library is created, and
	// persisted by the caller (config.json); Stats reports the value in use.
	Caps map[Kind]int64
	// Index mirrors the entries; nil means NewMemIndex().
	Index Index
	// OnEvict, when set, is called (outside the cache lock) after an entry is evicted or removed.
	OnEvict func(kind Kind, key Key)
	// TempDir, when set, returns the directory used for temporary staging files instead of
	// CACHE/tmp. External directories are never bulk-cleaned by Open.
	TempDir func() string
}

// Cache is the SSD cache. It is safe for concurrent use.
type Cache struct {
	dir     string
	now     func() time.Time
	tempDir func() string

	mu       sync.Mutex
	idx      Index
	caps     [numKinds]int64
	pins     map[pinKey]int
	inflight map[pinKey]*flight
	onEvict  func(kind Kind, key Key)

	// test hooks
	renameFn func(oldpath, newpath string) error
}

type pinKey struct {
	kind Kind
	name string
}

// Open creates or opens the cache at cfg.Dir: makes the directories, empties tmp/ (leftovers of
// a crash), scans the entries into the index, and evicts down to the caps.
func Open(cfg Config) (*Cache, error) {
	if cfg.Dir == "" {
		return nil, errors.New("cache: Config.Dir is empty")
	}
	dir, err := filepath.Abs(cfg.Dir)
	if err != nil {
		return nil, err
	}
	c := &Cache{
		dir:      dir,
		now:      time.Now,
		tempDir:  cfg.TempDir,
		idx:      cfg.Index,
		pins:     map[pinKey]int{},
		inflight: map[pinKey]*flight{},
		onEvict:  cfg.OnEvict,
		renameFn: os.Rename,
	}
	if c.idx == nil {
		c.idx = NewMemIndex()
	}
	if err := os.MkdirAll(dir, 0o700); err != nil {
		return nil, fmt.Errorf("cache: %w", err)
	}
	for _, k := range Kinds {
		if err := os.MkdirAll(filepath.Join(dir, k.String()), 0o700); err != nil {
			return nil, fmt.Errorf("cache: %w", err)
		}
	}
	if err := c.cleanTmp(); err != nil {
		return nil, err
	}
	for _, k := range Kinds {
		capb, ok := cfg.Caps[k]
		switch {
		case k == Thumbs:
			capb = Unlimited
		case !ok && k == Originals:
			if capb, err = DefaultOriginalsCap(dir); err != nil {
				return nil, err
			}
		case !ok:
			capb = DefaultCaps[k]
		case capb < 0:
			capb = Unlimited
		}
		c.caps[k] = capb
	}
	entries, err := c.scan()
	if err != nil {
		return nil, err
	}
	c.mu.Lock()
	c.idx.Replace(entries)
	var evicted []Entry
	for _, k := range Kinds {
		_, ev := c.evictLocked(k, c.caps[k])
		evicted = append(evicted, ev...)
	}
	fn := c.onEvict
	c.mu.Unlock()
	notifyEvicted(fn, evicted)
	return c, nil
}

// SetOnEvict installs or clears the callback invoked after entries are evicted or removed.
func (c *Cache) SetOnEvict(fn func(kind Kind, key Key)) {
	c.mu.Lock()
	c.onEvict = fn
	c.mu.Unlock()
}

// Cap returns the configured byte cap of kind (Unlimited when eviction is disabled, 0 when
// entries are kept only while pinned).
func (c *Cache) Cap(kind Kind) int64 {
	if !kind.valid() {
		return 0
	}
	c.mu.Lock()
	defer c.mu.Unlock()
	return c.caps[kind]
}

func notifyEvicted(fn func(kind Kind, key Key), entries []Entry) {
	if fn == nil {
		return
	}
	for _, e := range entries {
		fn(e.Kind, e.Key)
	}
}

// Dir returns the absolute cache directory.
func (c *Cache) Dir() string { return c.dir }

// TempDir returns the active directory for temporary staging files (Config.TempDir when set and
// non-empty, otherwise CACHE/tmp).
func (c *Cache) TempDir() string {
	if c.tempDir != nil {
		if d := c.tempDir(); d != "" {
			return d
		}
	}
	return c.defaultTmpDir()
}

func (c *Cache) defaultTmpDir() string { return filepath.Join(c.dir, "tmp") }

func (c *Cache) tmpDir() string { return c.TempDir() }

func (c *Cache) path(k Kind, name string) string {
	return filepath.Join(c.dir, filepath.FromSlash(relPath(k, name)))
}

// Path returns where the entry lives (or would live). It does not pin; use Get for a path that
// stays valid.
func (c *Cache) Path(kind Kind, key Key) (string, error) {
	name, err := kind.Name(key)
	if err != nil {
		return "", err
	}
	return c.path(kind, name), nil
}

func (c *Cache) cleanTmp() error {
	tmp := c.defaultTmpDir()
	if err := os.MkdirAll(tmp, 0o700); err != nil {
		return fmt.Errorf("cache: %w", err)
	}
	ents, err := os.ReadDir(tmp)
	if err != nil {
		return fmt.Errorf("cache: %w", err)
	}
	for _, e := range ents {
		if err := os.RemoveAll(filepath.Join(tmp, e.Name())); err != nil {
			return fmt.Errorf("cache: cleaning tmp: %w", err)
		}
	}
	if len(ents) > 0 {
		_ = syncDir(tmp)
	}
	return nil
}

// scan reads <kind>/ab/cd/<name> for every kind. Files whose names are not canonical, or that
// sit in the wrong ab/cd directory, are not cache entries and are left alone.
func (c *Cache) scan() ([]Entry, error) {
	var out []Entry
	for _, k := range Kinds {
		kdir := filepath.Join(c.dir, k.String())
		abs, err := os.ReadDir(kdir)
		if err != nil {
			return nil, fmt.Errorf("cache: scan: %w", err)
		}
		for _, ab := range abs {
			if !ab.IsDir() || !isHex(ab.Name(), 2) {
				continue
			}
			cds, err := os.ReadDir(filepath.Join(kdir, ab.Name()))
			if err != nil {
				return nil, fmt.Errorf("cache: scan: %w", err)
			}
			for _, cd := range cds {
				if !cd.IsDir() || !isHex(cd.Name(), 2) {
					continue
				}
				leafDir := filepath.Join(kdir, ab.Name(), cd.Name())
				files, err := os.ReadDir(leafDir)
				if err != nil {
					return nil, fmt.Errorf("cache: scan: %w", err)
				}
				for _, f := range files {
					if !f.Type().IsRegular() {
						continue
					}
					key, err := k.ParseName(f.Name())
					if err != nil || key.SHA[0:2] != ab.Name() || key.SHA[2:4] != cd.Name() {
						continue
					}
					info, err := f.Info()
					if err != nil {
						if os.IsNotExist(err) {
							continue
						}
						return nil, fmt.Errorf("cache: scan: %w", err)
					}
					out = append(out, Entry{Kind: k, Key: key, Name: f.Name(), Bytes: info.Size(), LastUsed: info.ModTime()})
				}
			}
		}
	}
	return out, nil
}

// ---- pins and handles ---------------------------------------------------------------------

// Handle is a pinned reference to an entry. The entry is not evicted or removed until Release.
type Handle struct {
	c     *Cache
	pk    pinKey
	entry Entry
	once  sync.Once
}

// Entry returns the entry as it was when the handle was made. For a Pin of an entry that did
// not exist yet, only Kind, Key, Name and Path are set.
func (h *Handle) Entry() Entry { return h.entry }

// Path returns the absolute path of the entry.
func (h *Handle) Path() string { return h.entry.Path }

// Open opens the entry read-only.
func (h *Handle) Open() (*os.File, error) { return os.Open(h.entry.Path) }

// Release drops the pin. It is idempotent. Releasing the last pin may evict entries of the kind
// if it is above its cap.
func (h *Handle) Release() {
	h.once.Do(func() {
		h.c.mu.Lock()
		evicted := h.c.unpinLocked(h.pk)
		fn := h.c.onEvict
		h.c.mu.Unlock()
		notifyEvicted(fn, evicted)
	})
}

func (c *Cache) newHandle(e Entry) *Handle {
	e.Path = c.path(e.Kind, e.Name)
	return &Handle{c: c, pk: pinKey{e.Kind, e.Name}, entry: e}
}

func (c *Cache) unpinLocked(pk pinKey) []Entry {
	n := c.pins[pk] - 1
	if n > 0 {
		c.pins[pk] = n
		return nil
	}
	delete(c.pins, pk)
	_, evicted := c.evictLocked(pk.kind, c.caps[pk.kind])
	return evicted
}

// Pin pins (kind, key) whether or not the entry exists yet, so that once it is written it
// cannot be evicted until Release. Use it for originals open in Develop, queued for copying to a
// root, or part of a running batch.
func (c *Cache) Pin(kind Kind, key Key) (*Handle, error) {
	key, err := kind.normalize(key)
	if err != nil {
		return nil, err
	}
	name := kind.name(key)
	c.mu.Lock()
	defer c.mu.Unlock()
	e, ok := c.idx.Lookup(kind, name)
	if !ok {
		e = Entry{Kind: kind, Key: key, Name: name}
	}
	c.pins[pinKey{kind, name}]++
	return c.newHandle(e), nil
}

// Get returns a pinned handle to the entry and marks it as used now. ErrNotFound on a miss.
func (c *Cache) Get(kind Kind, key Key) (*Handle, error) {
	key, err := kind.normalize(key)
	if err != nil {
		return nil, err
	}
	name := kind.name(key)
	c.mu.Lock()
	h, ok := c.getLocked(pinKey{kind, name})
	c.mu.Unlock()
	if !ok {
		return nil, ErrNotFound
	}
	c.touchFile(h)
	return h, nil
}

// getLocked pins and touches an indexed entry.
func (c *Cache) getLocked(pk pinKey) (*Handle, bool) {
	e, ok := c.idx.Lookup(pk.kind, pk.name)
	if !ok {
		return nil, false
	}
	now := c.now()
	c.idx.Touch(pk.kind, pk.name, now)
	e.LastUsed = now
	c.pins[pk]++
	return c.newHandle(e), true
}

// touchFile persists the last-used time as the file's mtime, so that a rescan after a restart
// recovers the LRU order. Thumbnails are never evicted and are not touched. Called without the
// lock; the handle's pin keeps the file in place, and errors only cost LRU accuracy.
func (c *Cache) touchFile(h *Handle) {
	if !h.pk.kind.Evictable() {
		return
	}
	t := h.entry.LastUsed
	_ = os.Chtimes(h.entry.Path, t, t)
}

// Contains reports whether the entry is in the cache, without pinning or touching it.
func (c *Cache) Contains(kind Kind, key Key) bool {
	name, err := kind.Name(key)
	if err != nil {
		return false
	}
	c.mu.Lock()
	defer c.mu.Unlock()
	_, ok := c.idx.Lookup(kind, name)
	return ok
}

// Remove deletes an entry of any kind (including a thumbnail). ErrPinned if it is pinned;
// a missing entry is not an error.
func (c *Cache) Remove(kind Kind, key Key) error {
	key, err := kind.normalize(key)
	if err != nil {
		return err
	}
	name := kind.name(key)
	c.mu.Lock()
	if c.pins[pinKey{kind, name}] > 0 {
		c.mu.Unlock()
		return ErrPinned
	}
	if err := os.Remove(c.path(kind, name)); err != nil && !os.IsNotExist(err) {
		c.mu.Unlock()
		return fmt.Errorf("cache: %w", err)
	}
	_, existed := c.idx.Lookup(kind, name)
	c.idx.Remove(kind, name)
	fn := c.onEvict
	c.mu.Unlock()
	if existed && fn != nil {
		fn(kind, key)
	}
	return nil
}

// ---- caps and eviction --------------------------------------------------------------------

// evictLocked removes least-recently-used unpinned entries of kind until its total is at or
// below target. It never touches a pinned entry (I5) and never evicts Thumbs. Returns the bytes
// freed and the removed entries.
func (c *Cache) evictLocked(kind Kind, target int64) (int64, []Entry) {
	if !kind.Evictable() || target < 0 {
		return 0, nil
	}
	total, _ := c.idx.Totals(kind)
	need := total - target
	if need <= 0 {
		return 0, nil
	}
	var victims []Entry
	c.idx.Oldest(kind, func(e Entry) bool {
		if c.pins[pinKey{kind, e.Name}] > 0 {
			return true
		}
		victims = append(victims, e)
		need -= e.Bytes
		return need > 0
	})
	var freed int64
	var removed []Entry
	for _, v := range victims {
		if err := os.Remove(c.path(kind, v.Name)); err != nil && !os.IsNotExist(err) {
			continue // keep it indexed: it still uses the space
		}
		c.idx.Remove(kind, v.Name)
		freed += v.Bytes
		removed = append(removed, v)
	}
	return freed, removed
}

// Evict removes least-recently-used unpinned entries of kind until it holds at most
// targetBytes, and returns the bytes freed. Pinned entries stay, so the result can be above
// target. ErrNotEvictable for Thumbs.
func (c *Cache) Evict(kind Kind, targetBytes int64) (int64, error) {
	if !kind.Evictable() {
		return 0, ErrNotEvictable
	}
	if targetBytes < 0 {
		targetBytes = 0
	}
	c.mu.Lock()
	freed, evicted := c.evictLocked(kind, targetBytes)
	fn := c.onEvict
	c.mu.Unlock()
	notifyEvicted(fn, evicted)
	return freed, nil
}

// SetCap changes the cap of an evictable kind (Unlimited to disable) and evicts down to it.
func (c *Cache) SetCap(kind Kind, capBytes int64) error {
	if !kind.Evictable() {
		return ErrNotEvictable
	}
	if capBytes < 0 {
		capBytes = Unlimited
	}
	c.mu.Lock()
	c.caps[kind] = capBytes
	_, evicted := c.evictLocked(kind, capBytes)
	fn := c.onEvict
	c.mu.Unlock()
	notifyEvicted(fn, evicted)
	return nil
}

// Stats describes one kind.
type Stats struct {
	Kind          Kind
	Bytes         int64 // total size of the entries
	Entries       int
	Cap           int64 // Unlimited for Thumbs
	PinnedBytes   int64 // size of the pinned entries that exist
	PinnedEntries int   // pinned entries that exist
	Pins          int   // pin count, including pins of entries not written yet
}

// Stats returns the statistics of one kind.
func (c *Cache) Stats(kind Kind) Stats {
	c.mu.Lock()
	defer c.mu.Unlock()
	return c.statsLocked(kind)
}

// AllStats returns Stats for every kind, in Kinds order.
func (c *Cache) AllStats() []Stats {
	c.mu.Lock()
	defer c.mu.Unlock()
	out := make([]Stats, 0, len(Kinds))
	for _, k := range Kinds {
		out = append(out, c.statsLocked(k))
	}
	return out
}

func (c *Cache) statsLocked(kind Kind) Stats {
	s := Stats{Kind: kind}
	if !kind.valid() {
		return s
	}
	s.Bytes, s.Entries = c.idx.Totals(kind)
	s.Cap = c.caps[kind]
	for pk, n := range c.pins {
		if pk.kind != kind {
			continue
		}
		s.Pins += n
		if e, ok := c.idx.Lookup(kind, pk.name); ok {
			s.PinnedBytes += e.Bytes
			s.PinnedEntries++
		}
	}
	return s
}

// pinnedBytesLocked is the size of the pinned entries of kind other than exclude.
func (c *Cache) pinnedBytesLocked(kind Kind, exclude string) int64 {
	var n int64
	for pk := range c.pins {
		if pk.kind != kind || pk.name == exclude {
			continue
		}
		if e, ok := c.idx.Lookup(kind, pk.name); ok {
			n += e.Bytes
		}
	}
	return n
}

// dropOlderRevsLocked removes unpinned entries of the same asset with a lower rev than key, after
// a thumbnail or preview of a new edit has been written. Thumbnails are never evicted, so without
// this every edit would leave one behind.
func (c *Cache) dropOlderRevsLocked(kind Kind, key Key) {
	if !kind.hasRev() || key.Rev == 0 {
		return
	}
	dir := filepath.Dir(c.path(kind, kind.name(key)))
	ents, err := os.ReadDir(dir)
	if err != nil {
		return
	}
	var names []string
	for _, e := range ents {
		if strings.HasPrefix(e.Name(), key.SHA+"-") {
			names = append(names, e.Name())
		}
	}
	sort.Strings(names)
	for _, n := range names {
		old, err := kind.ParseName(n)
		if err != nil || old.Rev >= key.Rev || c.pins[pinKey{kind, n}] > 0 {
			continue
		}
		if err := os.Remove(filepath.Join(dir, n)); err == nil || os.IsNotExist(err) {
			c.idx.Remove(kind, n)
		}
	}
}

// ---- directories --------------------------------------------------------------------------

// syncDir fsyncs a directory so that renames and creations in it are durable.
func syncDir(dir string) error { return syncCacheDir(dir, Originals) }

// On macOS File.Sync requests a hardware cache flush. Keep that barrier for
// every file before publication and every originals directory. Regenerable
// JPEG directory entries need fsync but not another device-wide flush per
// mkdir and rename: a lost name after power failure is a cache miss.
func syncCacheDir(dir string, kind Kind) error {
	d, err := os.Open(dir)
	if err != nil {
		return err
	}
	if runtime.GOOS == "darwin" && (kind == Thumbs || kind == Previews || kind == Embedded) {
		for {
			err = syscall.Fsync(int(d.Fd()))
			if err != syscall.EINTR {
				break
			}
		}
	} else {
		err = d.Sync()
	}
	if cerr := d.Close(); err == nil {
		err = cerr
	}
	return err
}

// mkdirDurable creates dir and any missing parents below the cache directory, fsyncing the
// parent of every directory it creates.
func (c *Cache) mkdirDurable(dir string) error { return c.mkdirFor(dir, Originals) }

func (c *Cache) mkdirFor(dir string, kind Kind) error {
	if _, err := os.Stat(dir); err == nil {
		return nil
	}
	parent := filepath.Dir(dir)
	if parent != dir && strings.HasPrefix(parent, c.dir) && parent != c.dir {
		if err := c.mkdirFor(parent, kind); err != nil {
			return err
		}
	}
	if err := os.Mkdir(dir, 0o700); err != nil && !os.IsExist(err) {
		return err
	}
	return syncCacheDir(parent, kind)
}
