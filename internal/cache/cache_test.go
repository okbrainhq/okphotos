package cache

import (
	"bytes"
	"context"
	"crypto/sha256"
	"encoding/hex"
	"errors"
	"fmt"
	"io"
	"math/rand"
	"os"
	"path/filepath"
	"sync"
	"sync/atomic"
	"syscall"
	"testing"
	"time"
)

// ---- helpers ------------------------------------------------------------------------------

func shaOf(b []byte) string {
	s := sha256.Sum256(b)
	return hex.EncodeToString(s[:])
}

func content(i, size int) []byte {
	b := make([]byte, size)
	r := rand.New(rand.NewSource(int64(i)))
	r.Read(b)
	return b
}

// fakeClock makes LRU order deterministic: every call is one second later.
func fakeClock() func() time.Time {
	var mu sync.Mutex
	t := time.Date(2026, 1, 1, 0, 0, 0, 0, time.UTC)
	return func() time.Time {
		mu.Lock()
		defer mu.Unlock()
		t = t.Add(time.Second)
		return t
	}
}

func open(t *testing.T, dir string, caps map[Kind]int64) *Cache {
	t.Helper()
	if caps == nil {
		caps = map[Kind]int64{}
	}
	if _, ok := caps[Originals]; !ok {
		caps[Originals] = Unlimited
	}
	c, err := Open(Config{Dir: dir, Caps: caps})
	if err != nil {
		t.Fatal(err)
	}
	c.now = fakeClock()
	return c
}

func putOriginal(t *testing.T, c *Cache, data []byte) Entry {
	t.Helper()
	e, err := c.Put(Originals, Key{SHA: shaOf(data), Ext: "dng"}, bytes.NewReader(data))
	if err != nil {
		t.Fatal(err)
	}
	return e
}

func tmpEntries(t *testing.T, c *Cache) []os.DirEntry {
	t.Helper()
	ents, err := os.ReadDir(c.tmpDir())
	if err != nil {
		t.Fatal(err)
	}
	return ents
}

// checkInvariants checks what must hold whenever the lock is free:
//   - a kind above its cap has no unpinned entry;
//   - every pinned entry in the index exists on disk with its indexed size (I5);
//   - the index totals add up.
func (c *Cache) checkInvariants() error {
	c.mu.Lock()
	defer c.mu.Unlock()
	for _, k := range Kinds {
		total, n := c.idx.Totals(k)
		var sum int64
		var cnt int
		var unpinned string
		c.idx.Oldest(k, func(e Entry) bool {
			sum += e.Bytes
			cnt++
			if c.pins[pinKey{k, e.Name}] == 0 && unpinned == "" {
				unpinned = e.Name
			}
			return true
		})
		if sum != total || cnt != n {
			return fmt.Errorf("%s: totals %d/%d, entries add up to %d/%d", k, total, n, sum, cnt)
		}
		if k.Evictable() && c.caps[k] >= 0 && total > c.caps[k] && unpinned != "" {
			return fmt.Errorf("%s: %d bytes above cap %d with unpinned entry %s", k, total, c.caps[k], unpinned)
		}
	}
	for pk, n := range c.pins {
		if n <= 0 {
			return fmt.Errorf("pin count %d for %v", n, pk)
		}
		if e, ok := c.idx.Lookup(pk.kind, pk.name); ok {
			info, err := os.Stat(c.path(pk.kind, pk.name))
			if err != nil {
				return fmt.Errorf("pinned entry %s/%s missing: %v", pk.kind, pk.name, err)
			}
			if info.Size() != e.Bytes {
				return fmt.Errorf("pinned entry %s/%s has %d bytes, indexed %d", pk.kind, pk.name, info.Size(), e.Bytes)
			}
		}
	}
	return nil
}

// checkIndexMatchesDisk compares the index with a fresh scan.
func checkIndexMatchesDisk(t *testing.T, c *Cache) {
	t.Helper()
	disk, err := c.scan()
	if err != nil {
		t.Fatal(err)
	}
	c.mu.Lock()
	defer c.mu.Unlock()
	seen := map[pinKey]int64{}
	for _, e := range disk {
		seen[pinKey{e.Kind, e.Name}] = e.Bytes
		ie, ok := c.idx.Lookup(e.Kind, e.Name)
		if !ok {
			t.Errorf("on disk, not indexed: %s/%s", e.Kind, e.Name)
		} else if ie.Bytes != e.Bytes {
			t.Errorf("%s/%s: disk %d bytes, index %d", e.Kind, e.Name, e.Bytes, ie.Bytes)
		}
	}
	for _, k := range Kinds {
		c.idx.Oldest(k, func(e Entry) bool {
			if _, ok := seen[pinKey{k, e.Name}]; !ok {
				t.Errorf("indexed, not on disk: %s/%s", k, e.Name)
			}
			return true
		})
	}
}

// ---- keys and paths -----------------------------------------------------------------------

func TestKeyNamesAndPaths(t *testing.T) {
	sha := "9f86d081884c7d659a2feaa0c55ad015a3bf4f1b2b0b822cd15d6c15b0f00a08"
	cases := []struct {
		kind Kind
		key  Key
		rel  string
	}{
		{Thumbs, Key{SHA: sha}, "thumbs/9f/86/" + sha + "-0.jpg"},
		{Previews, Key{SHA: sha, Rev: 12}, "previews/9f/86/" + sha + "-12.jpg"},
		{Embedded, Key{SHA: sha}, "embedded/9f/86/" + sha + ".jpg"},
		{Originals, Key{SHA: sha, Ext: ".DNG"}, "originals/9f/86/" + sha + ".dng"},
		{Originals, Key{SHA: sha}, "originals/9f/86/" + sha + ".bin"},
		{Proxies, Key{SHA: sha}, "proxies/9f/86/" + sha + ".okpx"},
	}
	for _, tc := range cases {
		rel, err := tc.kind.RelPath(tc.key)
		if err != nil || rel != tc.rel {
			t.Errorf("%s %+v: got %q, %v; want %q", tc.kind, tc.key, rel, err, tc.rel)
			continue
		}
		name := filepath.Base(rel)
		key, err := tc.kind.ParseName(name)
		if err != nil {
			t.Errorf("ParseName(%q): %v", name, err)
		} else if again, _ := tc.kind.Name(key); again != name {
			t.Errorf("round trip %q -> %+v -> %q", name, key, again)
		}
		if k, err := ParseKind(tc.kind.String()); err != nil || k != tc.kind {
			t.Errorf("ParseKind(%q) = %v, %v", tc.kind.String(), k, err)
		}
	}
	bad := []struct {
		kind Kind
		key  Key
	}{
		{Thumbs, Key{SHA: "abc"}},
		{Thumbs, Key{SHA: sha, Rev: -1}},
		{Thumbs, Key{SHA: sha, Ext: "jpg"}},
		{Embedded, Key{SHA: sha, Rev: 1}},
		{Originals, Key{SHA: sha, Ext: "../x"}},
		{Originals, Key{SHA: sha[:63] + "g", Ext: "dng"}},
		{Kind(42), Key{SHA: sha}},
	}
	for _, tc := range bad {
		if _, err := tc.kind.Name(tc.key); !errors.Is(err, ErrBadKey) {
			t.Errorf("%v %+v: want ErrBadKey, got %v", tc.kind, tc.key, err)
		}
	}
	for _, name := range []string{sha + "-01.jpg", sha + "-1.png", sha + ".DNG", sha + ".jpg.tmp", "x"} {
		k := Thumbs
		if filepath.Ext(name) == ".DNG" {
			k = Originals
		}
		if _, err := k.ParseName(name); err == nil {
			t.Errorf("ParseName(%q) accepted a non-canonical name", name)
		}
	}
}

// ---- basic read and write -----------------------------------------------------------------

func TestPutGetRemove(t *testing.T) {
	c := open(t, t.TempDir(), nil)
	data := content(1, 5000)
	key := Key{SHA: shaOf(data), Ext: "ARW"}
	if _, err := c.Get(Originals, key); !errors.Is(err, ErrNotFound) {
		t.Fatalf("Get on empty cache: %v", err)
	}
	e, err := c.Put(Originals, key, bytes.NewReader(data))
	if err != nil {
		t.Fatal(err)
	}
	wantRel, _ := Originals.RelPath(key)
	if e.Path != filepath.Join(c.Dir(), wantRel) || e.Bytes != 5000 || e.Key.Ext != "arw" {
		t.Fatalf("entry %+v", e)
	}
	h, err := c.Get(Originals, key)
	if err != nil {
		t.Fatal(err)
	}
	f, err := h.Open()
	if err != nil {
		t.Fatal(err)
	}
	got, _ := io.ReadAll(f)
	f.Close()
	if !bytes.Equal(got, data) {
		t.Fatal("content differs")
	}
	if err := c.Remove(Originals, key); !errors.Is(err, ErrPinned) {
		t.Fatalf("Remove of a pinned entry: %v", err)
	}
	h.Release()
	h.Release() // idempotent
	if s := c.Stats(Originals); s.Pins != 0 || s.Entries != 1 || s.Bytes != 5000 {
		t.Fatalf("stats %+v", s)
	}
	if err := c.Remove(Originals, key); err != nil {
		t.Fatal(err)
	}
	if _, err := os.Stat(e.Path); !os.IsNotExist(err) {
		t.Fatalf("file still there: %v", err)
	}
	if c.Contains(Originals, key) {
		t.Fatal("still indexed")
	}
	if len(tmpEntries(t, c)) != 0 {
		t.Fatal("tmp not empty")
	}
}

func TestHashMismatchRejected(t *testing.T) {
	c := open(t, t.TempDir(), nil)
	data := content(2, 4096)
	key := Key{SHA: shaOf(content(3, 4096)), Ext: "dng"} // a different file's hash
	if _, err := c.Put(Originals, key, bytes.NewReader(data)); !errors.Is(err, ErrHashMismatch) {
		t.Fatalf("Put: want ErrHashMismatch, got %v", err)
	}
	// Same through GetOrFetch, as when fsx.Fetch returns bytes that changed on the root.
	_, err := c.GetOrFetch(context.Background(), Originals, key, func(_ context.Context, w io.Writer) error {
		_, err := w.Write(data)
		return err
	})
	if !errors.Is(err, ErrHashMismatch) {
		t.Fatalf("GetOrFetch: want ErrHashMismatch, got %v", err)
	}
	p, _ := c.Path(Originals, key)
	if _, err := os.Stat(p); !os.IsNotExist(err) {
		t.Fatalf("mismatched file is visible: %v", err)
	}
	if c.Contains(Originals, key) || len(tmpEntries(t, c)) != 0 {
		t.Fatal("mismatched file left behind")
	}
	// The writer exposes the running hash, so a caller can compare with fsx.Fetch's result.
	w, _ := c.Create(Originals, Key{SHA: shaOf(data), Ext: "dng"})
	w.Write(data)
	if s := w.Sum(); hex.EncodeToString(s[:]) != shaOf(data) || w.Size() != 4096 {
		t.Fatal("Sum/Size wrong")
	}
	if _, err := w.Commit(); err != nil {
		t.Fatal(err)
	}
	if _, err := w.Commit(); !errors.Is(err, ErrWriterClosed) {
		t.Fatalf("second Commit: %v", err)
	}
}

// ---- eviction -----------------------------------------------------------------------------

func TestLRUEvictionOrder(t *testing.T) {
	c := open(t, t.TempDir(), map[Kind]int64{Originals: 3000})
	var es []Entry
	for i := 0; i < 3; i++ {
		es = append(es, putOriginal(t, c, content(10+i, 1000)))
	}
	h, err := c.Get(Originals, es[0].Key) // a becomes the most recent
	if err != nil {
		t.Fatal(err)
	}
	h.Release()
	d := putOriginal(t, c, content(13, 1000))
	if !c.Contains(Originals, es[0].Key) || c.Contains(Originals, es[1].Key) ||
		!c.Contains(Originals, es[2].Key) || !c.Contains(Originals, d.Key) {
		t.Fatal("wrong entry evicted; want the least recently used (b)")
	}
	if s := c.Stats(Originals); s.Bytes != 3000 || s.Entries != 3 {
		t.Fatalf("stats %+v", s)
	}
	// Explicit Evict, and SetCap.
	freed, err := c.Evict(Originals, 1000)
	if err != nil || freed != 2000 {
		t.Fatalf("Evict: %d, %v", freed, err)
	}
	if !c.Contains(Originals, d.Key) {
		t.Fatal("Evict removed the most recent entry")
	}
	if err := c.SetCap(Originals, 0); err != nil {
		t.Fatal(err)
	}
	if s := c.Stats(Originals); s.Bytes != 0 || s.Cap != 0 {
		t.Fatalf("after SetCap(0): %+v", s)
	}
	if err := c.checkInvariants(); err != nil {
		t.Fatal(err)
	}
	checkIndexMatchesDisk(t, c)
}

func TestPinsBlockEviction(t *testing.T) {
	c := open(t, t.TempDir(), map[Kind]int64{Originals: 1000})
	a := content(20, 800)
	b := content(21, 800)
	keyB := Key{SHA: shaOf(b), Ext: "dng"}

	// Pin b before it exists (a batch about to fetch it).
	pb, err := c.Pin(Originals, keyB)
	if err != nil {
		t.Fatal(err)
	}
	ea := putOriginal(t, c, a)
	ha, err := c.Get(Originals, ea.Key)
	if err != nil {
		t.Fatal(err)
	}
	putOriginal(t, c, b) // 1600 > 1000, both pinned: nothing can go
	if !c.Contains(Originals, ea.Key) || !c.Contains(Originals, keyB) {
		t.Fatal("a pinned entry was evicted")
	}
	if _, err := c.Evict(Originals, 0); err != nil {
		t.Fatal(err)
	}
	if s := c.Stats(Originals); s.Entries != 2 || s.PinnedEntries != 2 || s.PinnedBytes != 1600 {
		t.Fatalf("pinned entries must survive Evict: %+v", s)
	}
	if err := c.checkInvariants(); err != nil {
		t.Fatal(err)
	}
	// Counted pins: a second pin on a keeps it after the first is released.
	ha2, _ := c.Get(Originals, ea.Key)
	ha.Release()
	pb.Release() // b now unpinned: over cap -> b goes (a still pinned)
	if c.Contains(Originals, keyB) || !c.Contains(Originals, ea.Key) {
		t.Fatal("release did not evict the unpinned entry, or evicted the pinned one")
	}
	ha2.Release()
	if s := c.Stats(Originals); s.Bytes != 800 || s.Pins != 0 {
		t.Fatalf("stats %+v", s)
	}
	// CommitPinned keeps an entry larger than the cap until released.
	big := content(22, 2000)
	w, _ := c.Create(Originals, Key{SHA: shaOf(big), Ext: "dng"})
	w.Write(big)
	h, err := w.CommitPinned()
	if err != nil {
		t.Fatal(err)
	}
	if _, err := os.Stat(h.Path()); err != nil {
		t.Fatal("pinned big entry gone")
	}
	h.Release()
	if s := c.Stats(Originals); s.Bytes > 1000 {
		t.Fatalf("over cap after release: %+v", s)
	}
}

func TestThumbsNeverEvicted(t *testing.T) {
	c := open(t, t.TempDir(), map[Kind]int64{Thumbs: 10, Previews: 10})
	if s := c.Stats(Thumbs); s.Cap != Unlimited {
		t.Fatalf("thumbs cap %d", s.Cap)
	}
	var keys []Key
	for i := 0; i < 50; i++ {
		k := Key{SHA: shaOf(content(100+i, 8))}
		keys = append(keys, k)
		if _, err := c.Put(Thumbs, k, bytes.NewReader(content(i, 500))); err != nil {
			t.Fatal(err)
		}
		if _, err := c.Put(Previews, k, bytes.NewReader(content(i, 500))); err != nil {
			t.Fatal(err)
		}
	}
	if _, err := c.Evict(Thumbs, 0); !errors.Is(err, ErrNotEvictable) {
		t.Fatalf("Evict(Thumbs): %v", err)
	}
	if err := c.SetCap(Thumbs, 0); !errors.Is(err, ErrNotEvictable) {
		t.Fatalf("SetCap(Thumbs): %v", err)
	}
	for _, k := range keys {
		if !c.Contains(Thumbs, k) {
			t.Fatal("thumbnail evicted")
		}
	}
	if s := c.Stats(Previews); s.Entries != 0 {
		t.Fatalf("previews over cap: %+v", s)
	}
	// Reopen with a tiny cap: still all there.
	c2 := open(t, c.Dir(), map[Kind]int64{Thumbs: 0, Previews: 0})
	if s := c2.Stats(Thumbs); s.Entries != 50 || s.Bytes != 50*500 {
		t.Fatalf("thumbs after reopen: %+v", s)
	}
}

func TestOlderRevsDropped(t *testing.T) {
	c := open(t, t.TempDir(), nil)
	sha := shaOf([]byte("asset"))
	for rev := int64(0); rev < 3; rev++ {
		if _, err := c.Put(Thumbs, Key{SHA: sha, Rev: rev}, bytes.NewReader([]byte("thumb"))); err != nil {
			t.Fatal(err)
		}
	}
	h, _ := c.Get(Thumbs, Key{SHA: sha, Rev: 2})
	// An out-of-order older rev does not remove a newer one.
	c.Put(Thumbs, Key{SHA: sha, Rev: 1}, bytes.NewReader([]byte("thumb")))
	c.Put(Thumbs, Key{SHA: sha, Rev: 4}, bytes.NewReader([]byte("thumb"))) // rev 2 pinned: stays
	for rev, want := range map[int64]bool{0: false, 1: false, 2: true, 4: true} {
		if got := c.Contains(Thumbs, Key{SHA: sha, Rev: rev}); got != want {
			t.Errorf("rev %d present = %v, want %v", rev, got, want)
		}
	}
	h.Release()
	checkIndexMatchesDisk(t, c)
}

// ---- crash safety and restart -------------------------------------------------------------

func TestCrashBeforeRenameAndRestart(t *testing.T) {
	dir := t.TempDir()
	c := open(t, dir, map[Kind]int64{Previews: Unlimited})
	keep := putOriginal(t, c, content(30, 3000))
	for i := 0; i < 5; i++ {
		c.Put(Previews, Key{SHA: shaOf(content(40+i, 4)), Rev: 1}, bytes.NewReader(content(i, 100*(i+1))))
	}

	// Crash 1: the writer wrote and fsynced every byte; the process dies before the rename.
	data := content(31, 7000)
	key := Key{SHA: shaOf(data), Ext: "dng"}
	w, err := c.Create(Originals, key)
	if err != nil {
		t.Fatal(err)
	}
	w.Write(data)
	w.f.Sync()
	w.f.Close() // the process is gone: no Commit, no Abort

	// Crash 2: the rename itself fails (as if killed inside commit).
	data2 := content(32, 500)
	key2 := Key{SHA: shaOf(data2), Ext: "dng"}
	c.renameFn = func(string, string) error { return syscall.EIO }
	if _, err := c.Put(Originals, key2, bytes.NewReader(data2)); err == nil {
		t.Fatal("Put with a failing rename succeeded")
	}
	c.renameFn = os.Rename

	// A stray file from an older crash, and a foreign file in a kind directory.
	os.WriteFile(filepath.Join(dir, "tmp", "originals-123"), []byte("partial"), 0o600)
	os.MkdirAll(filepath.Join(dir, "tmp", "somedir"), 0o700)
	foreign := filepath.Join(dir, "originals", "ab", "cd", "notes.txt")
	os.MkdirAll(filepath.Dir(foreign), 0o700)
	os.WriteFile(foreign, []byte("x"), 0o600)

	for _, k := range []Key{key, key2} {
		if p, _ := c.Path(Originals, k); fileExists(p) {
			t.Fatal("partial entry visible under its final name")
		}
	}
	before := c.AllStats()

	// Restart.
	c2 := open(t, dir, map[Kind]int64{Previews: Unlimited})
	if n := len(tmpEntries(t, c2)); n != 0 {
		t.Fatalf("tmp has %d leftovers after restart", n)
	}
	if c2.Contains(Originals, key) || c2.Contains(Originals, key2) {
		t.Fatal("crashed write is indexed")
	}
	after := c2.AllStats()
	for i := range before {
		if before[i].Bytes != after[i].Bytes || before[i].Entries != after[i].Entries {
			t.Errorf("%s: before %+v, after restart %+v", Kinds[i], before[i], after[i])
		}
	}
	h, err := c2.Get(Originals, keep.Key)
	if err != nil {
		t.Fatal(err)
	}
	got, _ := os.ReadFile(h.Path())
	h.Release()
	if shaOf(got) != keep.Key.SHA {
		t.Fatal("rebuilt entry has the wrong content")
	}
	if !fileExists(foreign) {
		t.Fatal("a foreign file was deleted")
	}
	checkIndexMatchesDisk(t, c2)
}

func fileExists(p string) bool {
	_, err := os.Stat(p)
	return err == nil
}

func TestRestartKeepsLRUOrder(t *testing.T) {
	dir := t.TempDir()
	c := open(t, dir, nil)
	var es []Entry
	for i := 0; i < 4; i++ {
		es = append(es, putOriginal(t, c, content(50+i, 1000)))
	}
	// Commit time is the file's mtime; Get persists the use. The fake clock gives distinct
	// seconds, so the order is unambiguous: 1, 2, 3, then 0 (used last).
	for i, e := range es {
		ts := time.Date(2026, 1, 1, 0, 0, i, 0, time.UTC)
		os.Chtimes(e.Path, ts, ts)
	}
	h, _ := c.Get(Originals, es[0].Key)
	h.Release()

	c2 := open(t, dir, map[Kind]int64{Originals: 2000}) // evicts two at Open
	want := map[int]bool{0: true, 1: false, 2: false, 3: true}
	for i, ok := range want {
		if c2.Contains(Originals, es[i].Key) != ok {
			t.Errorf("entry %d present = %v, want %v", i, !ok, ok)
		}
	}
	checkIndexMatchesDisk(t, c2)
}

// ---- single flight ------------------------------------------------------------------------

func TestGetOrFetchSingleFlight(t *testing.T) {
	c := open(t, t.TempDir(), nil)
	data := content(60, 64<<10)
	key := Key{SHA: shaOf(data), Ext: "dng"}
	pk := pinKey{Originals, key.SHA + ".dng"}
	const n = 24
	var calls atomic.Int32
	release := make(chan struct{})
	fetch := func(_ context.Context, w io.Writer) error {
		calls.Add(1)
		<-release
		_, err := io.Copy(w, bytes.NewReader(data))
		return err
	}
	var wg sync.WaitGroup
	handles := make([]*Handle, n)
	errs := make([]error, n)
	for i := 0; i < n; i++ {
		wg.Add(1)
		go func(i int) {
			defer wg.Done()
			handles[i], errs[i] = c.GetOrFetch(context.Background(), Originals, key, fetch)
		}(i)
	}
	// Wait until everyone is waiting on the one flight.
	for deadline := time.Now().Add(10 * time.Second); ; {
		c.mu.Lock()
		f := c.inflight[pk]
		ready := f != nil && f.waiters == n-1
		c.mu.Unlock()
		if ready {
			break
		}
		if time.Now().After(deadline) {
			t.Fatal("goroutines did not join the flight")
		}
		time.Sleep(time.Millisecond)
	}
	close(release)
	wg.Wait()
	if calls.Load() != 1 {
		t.Fatalf("fetch called %d times", calls.Load())
	}
	for i := range handles {
		if errs[i] != nil {
			t.Fatal(errs[i])
		}
	}
	if s := c.Stats(Originals); s.Pins != n || s.Entries != 1 {
		t.Fatalf("stats %+v", s)
	}
	for _, h := range handles {
		h.Release()
	}
	if s := c.Stats(Originals); s.Pins != 0 {
		t.Fatalf("pins left: %+v", s)
	}
	// A hit does not fetch.
	h, err := c.GetOrFetch(context.Background(), Originals, key, fetch)
	if err != nil || calls.Load() != 1 {
		t.Fatalf("hit: %v, calls %d", err, calls.Load())
	}
	h.Release()
}

func TestGetOrFetchErrorsAndCancel(t *testing.T) {
	c := open(t, t.TempDir(), nil)
	data := content(61, 1000)
	key := Key{SHA: shaOf(data), Ext: "dng"}
	boom := errors.New("root offline")
	if _, err := c.GetOrFetch(context.Background(), Originals, key, func(context.Context, io.Writer) error {
		return boom
	}); !errors.Is(err, boom) {
		t.Fatalf("want the fetch error, got %v", err)
	}
	if len(tmpEntries(t, c)) != 0 || c.Contains(Originals, key) {
		t.Fatal("failed fetch left something")
	}

	// A waiter that gives up does not leak a pin; the leader still completes.
	pk := pinKey{Originals, key.SHA + ".dng"}
	release := make(chan struct{})
	leaderDone := make(chan *Handle)
	go func() {
		h, err := c.GetOrFetch(context.Background(), Originals, key, func(_ context.Context, w io.Writer) error {
			<-release
			_, err := w.Write(data)
			return err
		})
		if err != nil {
			t.Error(err)
		}
		leaderDone <- h
	}()
	for {
		c.mu.Lock()
		f := c.inflight[pk]
		c.mu.Unlock()
		if f != nil {
			break
		}
		time.Sleep(time.Millisecond)
	}
	ctx, cancel := context.WithCancel(context.Background())
	waitErr := make(chan error)
	go func() {
		_, err := c.GetOrFetch(ctx, Originals, key, nil)
		waitErr <- err
	}()
	for {
		c.mu.Lock()
		w := c.inflight[pk].waiters
		c.mu.Unlock()
		if w == 1 {
			break
		}
		time.Sleep(time.Millisecond)
	}
	cancel()
	if err := <-waitErr; !errors.Is(err, context.Canceled) {
		t.Fatalf("waiter: %v", err)
	}
	close(release)
	h := <-leaderDone
	if s := c.Stats(Originals); s.Pins != 1 {
		t.Fatalf("pins %d, want 1 (the leader's)", s.Pins)
	}
	h.Release()

	// A panicking fetch releases its waiters.
	data3 := content(62, 10)
	key3 := Key{SHA: shaOf(data3), Ext: "dng"}
	func() {
		defer func() { recover() }()
		c.GetOrFetch(context.Background(), Originals, key3, func(context.Context, io.Writer) error { panic("x") })
	}()
	c.mu.Lock()
	left := len(c.inflight)
	c.mu.Unlock()
	if left != 0 {
		t.Fatal("panicking fetch left a flight behind")
	}
}

// ---- concurrent load (I5) -----------------------------------------------------------------

// TestConcurrentLoadCapsAndPins runs many goroutines that put, get, fetch, pin and evict with caps
// far below the pinned volume. While a goroutine holds a pin it re-reads the file and checks its
// hash: a pinned entry must never disappear (I5). A checker goroutine asserts, whenever it gets
// the lock, that a kind above its cap has no unpinned entry. At the end, with everything
// released, every kind is within its cap and the index matches the disk.
func TestConcurrentLoadCapsAndPins(t *testing.T) {
	const (
		workers  = 16
		ops      = 400
		nAssets  = 40
		origCap  = 20_000
		prevCap  = 6_000
		maxBytes = 3000
	)
	c := open(t, t.TempDir(), map[Kind]int64{Originals: origCap, Previews: prevCap})
	type asset struct {
		data []byte
		key  Key
	}
	assets := make([]asset, nAssets)
	for i := range assets {
		d := content(1000+i, 500+i*(maxBytes-500)/nAssets)
		assets[i] = asset{d, Key{SHA: shaOf(d), Ext: "dng"}}
	}
	var fetches atomic.Int64
	fetchOf := func(a asset) FetchFunc {
		return func(_ context.Context, w io.Writer) error {
			fetches.Add(1)
			_, err := w.Write(a.data)
			return err
		}
	}
	verify := func(h *Handle, want []byte) error {
		got, err := os.ReadFile(h.Path())
		if err != nil {
			return fmt.Errorf("pinned %s unreadable: %w", h.Entry().Name, err)
		}
		if want != nil && !bytes.Equal(got, want) {
			return fmt.Errorf("pinned %s has wrong content", h.Entry().Name)
		}
		return nil
	}

	stop := make(chan struct{})
	checkerErr := make(chan error, 1)
	go func() {
		var first error
		for {
			select {
			case <-stop:
				checkerErr <- first
				return
			default:
			}
			if err := c.checkInvariants(); err != nil && first == nil {
				first = err
			}
			time.Sleep(200 * time.Microsecond)
		}
	}()

	var wg sync.WaitGroup
	errc := make(chan error, workers)
	for g := 0; g < workers; g++ {
		wg.Add(1)
		go func(g int) {
			defer wg.Done()
			r := rand.New(rand.NewSource(int64(g)))
			var held []*Handle
			var heldData [][]byte
			fail := func(err error) { errc <- fmt.Errorf("worker %d: %w", g, err) }
			defer func() {
				for _, h := range held {
					h.Release()
				}
			}()
			for i := 0; i < ops; i++ {
				a := assets[r.Intn(nAssets)]
				switch op := r.Intn(10); {
				case op < 2: // plain Put
					if _, err := c.Put(Originals, a.key, bytes.NewReader(a.data)); err != nil {
						fail(err)
						return
					}
				case op < 4: // GetOrFetch and hold
					h, err := c.GetOrFetch(context.Background(), Originals, a.key, fetchOf(a))
					if err != nil {
						fail(err)
						return
					}
					held, heldData = append(held, h), append(heldData, a.data)
				case op < 5: // pin first, then write: protected from the moment it exists
					h, err := c.Pin(Originals, a.key)
					if err != nil {
						fail(err)
						return
					}
					if _, err := c.Put(Originals, a.key, bytes.NewReader(a.data)); err != nil {
						fail(err)
						return
					}
					held, heldData = append(held, h), append(heldData, a.data)
				case op < 6: // Get (may miss)
					if h, err := c.Get(Originals, a.key); err == nil {
						held, heldData = append(held, h), append(heldData, a.data)
					} else if !errors.Is(err, ErrNotFound) {
						fail(err)
						return
					}
				case op < 7: // previews: rendered output, pinned through CommitPinned
					pk := Key{SHA: a.key.SHA, Rev: int64(r.Intn(3))}
					w, err := c.Create(Previews, pk)
					if err != nil {
						fail(err)
						return
					}
					w.Write(a.data[:len(a.data)/2])
					h, err := w.CommitPinned()
					if err != nil {
						fail(err)
						return
					}
					held, heldData = append(held, h), append(heldData, nil)
				case op < 8: // explicit eviction
					c.Evict(Originals, int64(r.Intn(origCap)))
				case op < 9 && len(held) > 0: // release a random pin
					j := r.Intn(len(held))
					if err := verify(held[j], heldData[j]); err != nil {
						fail(err)
						return
					}
					held[j].Release()
					held[j], held = held[len(held)-1], held[:len(held)-1]
					heldData[j], heldData = heldData[len(heldData)-1], heldData[:len(heldData)-1]
				default: // re-check everything held
					for j, h := range held {
						if err := verify(h, heldData[j]); err != nil {
							fail(err)
							return
						}
					}
				}
				if len(held) > 6 { // keep the pinned volume well above the caps
					held[0].Release()
					held, heldData = held[1:], heldData[1:]
				}
			}
			for j, h := range held {
				if err := verify(h, heldData[j]); err != nil {
					fail(err)
					return
				}
			}
		}(g)
	}
	wg.Wait()
	close(stop)
	close(errc)
	for err := range errc {
		t.Error(err)
	}
	if err := <-checkerErr; err != nil {
		t.Errorf("invariant broken under load: %v", err)
	}
	if err := c.checkInvariants(); err != nil {
		t.Fatal(err)
	}
	for _, k := range []Kind{Originals, Previews} {
		s := c.Stats(k)
		if s.Pins != 0 || s.Bytes > s.Cap {
			t.Errorf("%s after load: %+v", k, s)
		}
	}
	if n := len(tmpEntries(t, c)); n != 0 {
		t.Errorf("%d files left in tmp", n)
	}
	checkIndexMatchesDisk(t, c)
	t.Logf("fetches: %d", fetches.Load())
}

// ---- adopt --------------------------------------------------------------------------------

func TestAdoptSameFileSystem(t *testing.T) {
	root := t.TempDir()
	c := open(t, filepath.Join(root, "cache"), nil)
	inbox := filepath.Join(root, "state", "inbox", "imp1")
	os.MkdirAll(inbox, 0o700)
	data := content(70, 9000)
	key := Key{SHA: shaOf(data), Ext: "DNG"}
	src := filepath.Join(inbox, key.SHA+".dng")
	os.WriteFile(src, data, 0o600)
	srcInfo, _ := os.Stat(src)

	e, err := c.Adopt(src, key)
	if err != nil {
		t.Fatal(err)
	}
	if fileExists(src) {
		t.Fatal("inbox copy still there")
	}
	dstInfo, err := os.Stat(e.Path)
	if err != nil {
		t.Fatal(err)
	}
	if !os.SameFile(srcInfo, dstInfo) {
		t.Fatal("same file system: want a rename, got a copy")
	}
	if s := c.Stats(Originals); s.Bytes != 9000 || s.Entries != 1 {
		t.Fatalf("stats %+v", s)
	}
	checkIndexMatchesDisk(t, c)
}

func TestAdoptAcrossFileSystems(t *testing.T) {
	root := t.TempDir()
	c := open(t, filepath.Join(root, "cache"), nil)
	inbox := filepath.Join(root, "inbox")
	os.MkdirAll(inbox, 0o700)
	// Simulate STATE and CACHE on different file systems.
	c.renameFn = func(oldpath, newpath string) error {
		if filepath.Dir(oldpath) == inbox {
			return &os.LinkError{Op: "rename", Old: oldpath, New: newpath, Err: syscall.EXDEV}
		}
		return os.Rename(oldpath, newpath)
	}
	data := content(71, 5000)
	key := Key{SHA: shaOf(data), Ext: "arw"}
	src := filepath.Join(inbox, key.SHA+".arw")
	os.WriteFile(src, data, 0o600)
	e, err := c.Adopt(src, key)
	if err != nil {
		t.Fatal(err)
	}
	if fileExists(src) {
		t.Fatal("inbox copy not removed after the copy")
	}
	if got, _ := os.ReadFile(e.Path); !bytes.Equal(got, data) {
		t.Fatal("copied content differs")
	}

	// A corrupt inbox file is caught by the copy and left in place.
	bad := filepath.Join(inbox, "bad.arw")
	os.WriteFile(bad, content(72, 5000), 0o600)
	badKey := Key{SHA: shaOf(content(73, 5000)), Ext: "arw"}
	if _, err := c.Adopt(bad, badKey); !errors.Is(err, ErrHashMismatch) {
		t.Fatalf("want ErrHashMismatch, got %v", err)
	}
	if !fileExists(bad) || c.Contains(Originals, badKey) {
		t.Fatal("mismatched adopt changed something")
	}
}

func TestAdoptNoRoom(t *testing.T) {
	root := t.TempDir()
	c := open(t, filepath.Join(root, "cache"), map[Kind]int64{Originals: 10_000})
	pinned := putOriginal(t, c, content(80, 7000))
	h, _ := c.Get(Originals, pinned.Key)
	data := content(81, 4000)
	key := Key{SHA: shaOf(data), Ext: "dng"}
	src := filepath.Join(root, key.SHA+".dng")
	os.WriteFile(src, data, 0o600)
	if _, err := c.Adopt(src, key); !errors.Is(err, ErrNoRoom) {
		t.Fatalf("want ErrNoRoom, got %v", err)
	}
	if !fileExists(src) {
		t.Fatal("ErrNoRoom must leave the inbox file alone")
	}
	h.Release() // now the old entry can be evicted to make room
	if _, err := c.Adopt(src, key); err != nil {
		t.Fatal(err)
	}
	if c.Contains(Originals, pinned.Key) || !c.Contains(Originals, key) {
		t.Fatal("adopt did not evict the LRU entry")
	}
}

// ---- free space ---------------------------------------------------------------------------

// The temporary directory's file system is shared with other processes, whose writes and
// deletes change its free space between any two reads. So each value is bracketed by statfs
// reads just before and after it and must lie between them (free space moving one way across
// the call); a round in which it moved both ways is retried.
func TestFreeSpace(t *testing.T) {
	dir := t.TempDir()
	statfsFree := func() int64 {
		var st syscall.Statfs_t
		if err := syscall.Statfs(dir, &st); err != nil {
			t.Fatal(err)
		}
		return int64(st.Bavail) * int64(st.Bsize)
	}
	between := func(v, a, b int64) bool { return min(a, b) <= v && v <= max(a, b) }
	capOf := func(free int64) int64 { return min(MaxOriginalsCap, free/4) }
	var free, capb, s0, s1, s2 int64
	ok := false
	for try := 0; try < 100 && !ok; try++ {
		var err error
		s0 = statfsFree()
		if free, err = FreeBytes(dir); err != nil {
			t.Fatalf("FreeBytes: %v", err)
		}
		s1 = statfsFree()
		if capb, err = DefaultOriginalsCap(dir); err != nil {
			t.Fatalf("DefaultOriginalsCap: %v", err)
		}
		s2 = statfsFree()
		ok = between(free, s0, s1) && between(capb, capOf(s1), capOf(s2))
	}
	if !ok {
		t.Fatalf("FreeBytes %d not within statfs %d..%d, or DefaultOriginalsCap %d not within %d..%d",
			free, s0, s1, capb, capOf(s1), capOf(s2))
	}
	if free <= 0 || capb <= 0 || capb > MaxOriginalsCap {
		t.Fatalf("FreeBytes %d, DefaultOriginalsCap %d", free, capb)
	}
	c, err := Open(Config{Dir: dir})
	if err != nil {
		t.Fatal(err)
	}
	if s := c.Stats(Originals); s.Cap <= 0 || s.Cap > MaxOriginalsCap {
		t.Fatalf("default originals cap %d", s.Cap)
	}
	if s := c.Stats(Previews); s.Cap != DefaultCaps[Previews] {
		t.Fatalf("default previews cap %d", s.Cap)
	}
	if _, err := FreeBytes(filepath.Join(dir, "missing")); err == nil {
		t.Fatal("FreeBytes of a missing path succeeded")
	}
}

func TestZeroCapOnDemand(t *testing.T) {
	dir := t.TempDir()
	var evicted []Key
	c, err := Open(Config{
		Dir:  dir,
		Caps: map[Kind]int64{Originals: 0, Embedded: 0, Proxies: 0},
		OnEvict: func(kind Kind, key Key) {
			if kind == Originals {
				evicted = append(evicted, key)
			}
		},
	})
	if err != nil {
		t.Fatal(err)
	}
	if c.Cap(Originals) != 0 || c.Cap(Embedded) != 0 || c.Cap(Proxies) != 0 || c.Cap(Thumbs) != Unlimited {
		t.Fatalf("unexpected caps: orig=%d emb=%d prox=%d thumbs=%d",
			c.Cap(Originals), c.Cap(Embedded), c.Cap(Proxies), c.Cap(Thumbs))
	}

	// Adopt always refuses when Originals cap is 0 (even for 0-byte files).
	data := []byte("original-raw-bytes")
	key := Key{SHA: shaOf(data), Ext: "dng"}
	src := filepath.Join(t.TempDir(), "in.dng")
	if err := os.WriteFile(src, data, 0o600); err != nil {
		t.Fatal(err)
	}
	if _, err := c.Adopt(src, key); !errors.Is(err, ErrNoRoom) {
		t.Fatalf("Adopt with 0 cap = %v, want ErrNoRoom", err)
	}
	empty := filepath.Join(t.TempDir(), "empty.dng")
	if err := os.WriteFile(empty, nil, 0o600); err != nil {
		t.Fatal(err)
	}
	if _, err := c.Adopt(empty, Key{SHA: shaOf(nil), Ext: "dng"}); !errors.Is(err, ErrNoRoom) {
		t.Fatalf("Adopt(empty) with 0 cap = %v, want ErrNoRoom", err)
	}

	// GetOrFetch keeps the entry on disk while pinned and evicts it immediately on Release.
	h, err := c.GetOrFetch(context.Background(), Originals, key, func(_ context.Context, w io.Writer) error {
		_, err := w.Write(data)
		return err
	})
	if err != nil {
		t.Fatalf("GetOrFetch with 0 cap: %v", err)
	}
	if _, err := os.Stat(h.Path()); err != nil {
		t.Fatalf("pinned file missing while held: %v", err)
	}
	if st := c.Stats(Originals); st.Entries != 1 || st.PinnedEntries != 1 {
		t.Fatalf("stats while pinned: %+v", st)
	}
	h.Release()
	if st := c.Stats(Originals); st.Entries != 0 || st.Bytes != 0 {
		t.Fatalf("stats after release with 0 cap: %+v", st)
	}
	if _, err := os.Stat(h.Path()); !errors.Is(err, os.ErrNotExist) {
		t.Fatalf("evicted file still on disk: %v", err)
	}
	if len(evicted) != 1 || evicted[0].SHA != key.SHA {
		t.Fatalf("OnEvict = %+v, want [%s]", evicted, key.SHA)
	}
}
