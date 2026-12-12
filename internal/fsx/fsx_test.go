package fsx

import (
	"bytes"
	"encoding/json"
	"errors"
	"io"
	"os"
	"path/filepath"
	"strings"
	"sync"
	"sync/atomic"
	"syscall"
	"testing"
	"time"
)

func TestPutFetchStatRoundTrip(t *testing.T) {
	d := newRoot(t)
	if err := d.MkdirAll("2026/2026-12 Kyoto"); err != nil {
		t.Fatal(err)
	}
	for _, n := range []int{0, 1, BlockSize - 1, BlockSize, BlockSize + 1, 3*BlockSize + 17} {
		rel := "2026/2026-12 Kyoto/f" + string(rune('a'+n%26)) + ".dng"
		_ = d.Remove(rel)
		b := data(n)
		mt := time.Date(2026, 12, 2, 9, 41, 7, 0, time.UTC)
		if err := d.Put(rel, bytes.NewReader(b), int64(n), mt); err != nil {
			t.Fatalf("size %d: %v", n, err)
		}
		size, mtime, err := d.Stat(rel)
		if err != nil || size != int64(n) || !mtime.Equal(mt) {
			t.Fatalf("Stat = %d %v %v", size, mtime, err)
		}
		var buf bytes.Buffer
		got, cnt, err := d.Fetch(rel, &buf)
		if err != nil || cnt != int64(n) || got != sum(b) || !bytes.Equal(buf.Bytes(), b) {
			t.Fatalf("Fetch size %d: n=%d err=%v", n, cnt, err)
		}
		if err := Verify(d, rel, VerifyHash, sum(b), int64(n)); err != nil {
			t.Fatal(err)
		}
		if err := Verify(d, rel, VerifySize, [32]byte{}, int64(n)); err != nil {
			t.Fatal(err)
		}
		if err := Verify(d, rel, VerifyHash, sum(b), int64(n)+1); !errors.Is(err, ErrMismatch) || Classify(err) != ClassPermanent {
			t.Fatalf("mismatch: %v", err)
		}
	}
	if p := partsIn(t, d.root); len(p) != 0 {
		t.Fatalf("temp files left: %v", p)
	}
}

func TestStatKinds(t *testing.T) {
	d := newRoot(t)
	_, _, err := d.Stat("nope.jpg")
	mustIs(t, err, ErrNotExist)
	if Classify(err) != ClassPermanent {
		t.Fatal(Classify(err))
	}
	if err := d.MkdirAll("dir"); err != nil {
		t.Fatal(err)
	}
	_, _, err = d.Stat("dir")
	mustIs(t, err, ErrBadPath)
	put(t, d, "target", []byte("x"))
	if err := os.Symlink(scratch(d, "target"), scratch(d, "link")); err != nil {
		t.Fatal(err)
	}
	_, _, err = d.Stat("link")
	mustIs(t, err, ErrBadPath)
	_, _, err = d.Fetch("link", io.Discard)
	mustIs(t, err, ErrBadPath)
	_, _, err = d.Fetch("dir", io.Discard)
	mustIs(t, err, ErrBadPath)
	_, _, err = d.Fetch("nope", io.Discard)
	mustIs(t, err, ErrNotExist)
}

// A write is never visible under its final name before it is complete: at every step of Put,
// before and after it, the final name is absent until the rename, and present with the full
// size from then on. A concurrent reader polling the name never sees a partial file.
func TestPutNeverVisibleBeforeComplete(t *testing.T) {
	const rel = "a/photo.dng"
	b := data(3*BlockSize + 5)
	f := newFaulty(t, FaultPlan{})
	if err := f.MkdirAll("a"); err != nil {
		t.Fatal(err)
	}
	var mu sync.Mutex
	var seen []string
	f.OnKill(func(ff FiredFault) {
		fi, err := os.Lstat(f.abs(rel))
		state := "absent"
		if err == nil {
			state = "present"
			if fi.Size() != int64(len(b)) {
				state = "partial"
			}
		}
		mu.Lock()
		seen = append(seen, ff.When+" "+ff.Step+" "+state)
		mu.Unlock()
	})
	var faults []Fault
	for _, s := range Steps {
		if strings.HasPrefix(s, "put.") || s == "marker" {
			faults = append(faults, Fault{Kind: FaultKill, Step: s, Count: -1}, Fault{Kind: FaultKill, Step: s, When: "after", Count: -1})
		}
	}
	if err := f.Add(faults...); err != nil {
		t.Fatal(err)
	}
	stop := make(chan struct{})
	var partial atomic.Int32
	var wg sync.WaitGroup
	wg.Add(1)
	go func() {
		defer wg.Done()
		for {
			select {
			case <-stop:
				return
			default:
			}
			if fi, err := os.Lstat(f.abs(rel)); err == nil && fi.Size() != int64(len(b)) {
				partial.Add(1)
			}
		}
	}()
	put(t, f, rel, b)
	close(stop)
	wg.Wait()
	if partial.Load() != 0 {
		t.Fatal("a reader saw a partial file under the final name")
	}
	renamed := false
	for _, s := range seen {
		if strings.HasSuffix(s, "partial") {
			t.Fatalf("partial file visible: %s", s)
		}
		if s == "after put.rename present" {
			renamed = true
			continue
		}
		if !renamed && strings.HasSuffix(s, "present") {
			t.Fatalf("final name visible before the rename: %s\n%s", s, strings.Join(seen, "\n"))
		}
		if renamed && strings.HasSuffix(s, "absent") {
			t.Fatalf("final name gone after the rename: %s", s)
		}
	}
	if !renamed {
		t.Fatalf("no rename seen:\n%s", strings.Join(seen, "\n"))
	}
	for _, want := range []string{"before put.create absent", "after put.write absent", "after put.sync absent",
		"after put.close absent", "before put.rename absent", "after put.syncdir present"} {
		found := false
		for _, s := range seen {
			if s == want {
				found = true
			}
		}
		if !found {
			t.Errorf("step point %q not observed", want)
		}
	}
}

func TestPutNeverOverwrites(t *testing.T) {
	d := newRoot(t)
	put(t, d, "IMG_0001.JPG", []byte("original"))
	before := tree(t, d.root)
	for _, rel := range []string{"IMG_0001.JPG", "img_0001.jpg", "Img_0001.Jpg"} {
		err := d.Put(rel, strings.NewReader("other"), 5, time.Time{})
		mustIs(t, err, ErrExists)
		if Classify(err) != ClassPermanent {
			t.Fatal(Classify(err))
		}
	}
	sameTree(t, before, tree(t, d.root))
	if got, _ := os.ReadFile(scratch(d, "IMG_0001.JPG")); string(got) != "original" {
		t.Fatalf("overwritten: %q", got)
	}
	// Unicode simple case folding, not only ASCII.
	put(t, d, "ÉTÉ.jpg", []byte("a"))
	mustIs(t, d.Put("été.jpg", strings.NewReader("b"), 1, time.Time{}), ErrExists)
	// NFD and NFC are different names (no normalisation in v1).
	put(t, d, "éte.jpg", []byte("nfd"))
}

// A file that appears between the first check and the rename is never replaced: the
// no-replace rename (or the re-check) refuses it.
func TestPutRaceAtRename(t *testing.T) {
	for _, step := range []string{"put.recheck", "put.rename"} {
		t.Run(step, func(t *testing.T) {
			f := newFaulty(t, FaultPlan{Faults: []Fault{{Kind: FaultKill, Step: step}}})
			f.OnKill(func(FiredFault) {
				os.WriteFile(f.abs("x.jpg"), []byte("intruder"), 0o644)
			})
			err := f.Put("x.jpg", strings.NewReader("mine"), 4, time.Time{})
			mustIs(t, err, ErrExists)
			if got, _ := os.ReadFile(f.abs("x.jpg")); string(got) != "intruder" {
				t.Fatalf("intruder replaced: %q", got)
			}
			if p := partsIn(t, f.root); len(p) != 0 {
				t.Fatalf("temp left: %v", p)
			}
		})
	}
	// renameNoReplace itself.
	dir := t.TempDir()
	a, b := filepath.Join(dir, "a"), filepath.Join(dir, "b")
	os.WriteFile(a, []byte("a"), 0o644)
	os.WriteFile(b, []byte("b"), 0o644)
	if err := renameNoReplace(a, b); !errors.Is(err, os.ErrExist) {
		t.Fatalf("renameNoReplace over an existing file: %v", err)
	}
	if got, _ := os.ReadFile(b); string(got) != "b" {
		t.Fatal("replaced")
	}
}

func TestPutSourceSizeMismatch(t *testing.T) {
	d := newRoot(t)
	before := tree(t, d.root)
	for _, c := range []struct {
		src  string
		size int64
	}{{"short", 10}, {"longer than declared", 4}} {
		err := d.Put("f.bin", strings.NewReader(c.src), c.size, time.Time{})
		mustIs(t, err, ErrShortWrite)
		if Classify(err) != ClassRetryable {
			t.Fatal(Classify(err))
		}
	}
	sameTree(t, before, tree(t, d.root))
	// A failing source is reported and the temp removed.
	err := d.Put("f.bin", io.MultiReader(strings.NewReader("abc"), errReader{}), 10, time.Time{})
	if err == nil || !strings.Contains(err.Error(), "boom") {
		t.Fatalf("source error: %v", err)
	}
	sameTree(t, before, tree(t, d.root))
}

type errReader struct{}

func (errReader) Read([]byte) (int, error) { return 0, errors.New("boom") }

func TestPutParentMissingAndBadPaths(t *testing.T) {
	d := newRoot(t)
	mustIs(t, d.Put("no/such/dir/f.jpg", strings.NewReader("x"), 1, time.Time{}), ErrNotExist)
	for _, rel := range []string{"", "/abs", "a//b", "a/../b", "./a", "a/", ".okphotos/root.json", ".okphotos",
		".okphotos/other", "a/.b.part-12", "nul\x00"} {
		err := d.Put(rel, strings.NewReader("x"), 1, time.Time{})
		mustIs(t, err, ErrBadPath)
	}
	if err := d.MkdirAll(".okphotos/trash/2026-12-10/a"); err != nil {
		t.Fatalf("trash is writable: %v", err)
	}
}

func TestPutPartLeftover(t *testing.T) {
	d := newRoot(t)
	part := PartName("photo.dng", 42)
	if part != ".photo.dng.part-42" {
		t.Fatal(part)
	}
	os.WriteFile(scratch(d, part), []byte("half"), 0o644)
	err := d.PutPart(42, "photo.dng", strings.NewReader("full"), 4, time.Time{})
	mustIs(t, err, ErrExists)
	if got, _ := os.ReadFile(scratch(d, part)); string(got) != "half" {
		t.Fatal("leftover touched")
	}
	if err := d.RemovePart(42, "photo.dng"); err != nil {
		t.Fatal(err)
	}
	if err := d.RemovePart(42, "photo.dng"); err != nil {
		t.Fatalf("missing part: %v", err)
	}
	if err := d.PutPart(42, "photo.dng", strings.NewReader("full"), 4, time.Time{}); err != nil {
		t.Fatal(err)
	}
	if got, _ := os.ReadFile(scratch(d, "photo.dng")); string(got) != "full" {
		t.Fatal(string(got))
	}
}

// I4: no file on a root is opened for append, update or truncation; writes are O_EXCL creates.
func TestOpenFlags(t *testing.T) {
	d := newRoot(t)
	var mu sync.Mutex
	var flags []int
	d.onOpen = func(p string, flag int) {
		mu.Lock()
		flags = append(flags, flag)
		mu.Unlock()
	}
	d.MkdirAll("a")
	put(t, d, "a/x", data(BlockSize+3))
	d.Fetch("a/x", io.Discard)
	d.Rename("a/x", "a/y")
	d.Walk("", func(string, int64, time.Time) error { return nil })
	d.Remove("a/y")
	creates := 0
	for _, f := range flags {
		if f&(os.O_APPEND|os.O_RDWR|os.O_TRUNC) != 0 {
			t.Fatalf("forbidden open flags %#x", f)
		}
		if f&os.O_WRONLY != 0 {
			creates++
			if f&(os.O_CREATE|os.O_EXCL) != os.O_CREATE|os.O_EXCL {
				t.Fatalf("write without O_CREATE|O_EXCL: %#x", f)
			}
		}
	}
	if creates != 1 || len(flags) < 4 {
		t.Fatalf("opens: %v", flags)
	}
}

// A missing or foreign marker blocks every write, and reads report offline, never "missing".
func TestMarkerMissingOrForeignBlocksEverything(t *testing.T) {
	for _, c := range []struct {
		name   string
		setup  func(t *testing.T, root string)
		status Status
	}{
		{"missing", func(t *testing.T, root string) {}, StatusOffline},
		{"empty mount point", func(t *testing.T, root string) {}, StatusOffline},
		{"garbage", func(t *testing.T, root string) {
			os.MkdirAll(filepath.Join(root, ".okphotos"), 0o755)
			os.WriteFile(filepath.Join(root, ".okphotos/root.json"), []byte("{nope"), 0o644)
		}, StatusOffline},
		{"newer version", func(t *testing.T, root string) {
			writeMarker(t, root, Marker{Format: MarkerFormat, Version: 2, LibraryID: testLib, Role: RoleWorking})
		}, StatusOffline},
		{"foreign library", func(t *testing.T, root string) {
			writeMarker(t, root, Marker{Format: MarkerFormat, Version: 1, LibraryID: NewLibraryID(), Role: RoleWorking})
		}, StatusForeign},
		{"wrong role", func(t *testing.T, root string) {
			writeMarker(t, root, Marker{Format: MarkerFormat, Version: 1, LibraryID: testLib, Role: RolePicked})
		}, StatusForeign},
	} {
		t.Run(c.name, func(t *testing.T) {
			cfg := testConfig(t)
			root := cfg.Path.p
			c.setup(t, root)
			if c.name != "empty mount point" {
				os.MkdirAll(filepath.Join(root, "a"), 0o755)
				os.WriteFile(filepath.Join(root, "a/x.jpg"), []byte("x"), 0o644)
			}
			d, err := Open(cfg)
			if err != nil {
				t.Fatal(err)
			}
			before := tree(t, root)
			check := func(what string, err error) {
				t.Helper()
				if !errors.Is(err, ErrOffline) || Classify(err) != ClassOffline {
					t.Fatalf("%s: got %v, want ErrOffline", what, err)
				}
				if errors.Is(err, ErrNotExist) {
					t.Fatalf("%s: offline reported as missing", what)
				}
			}
			for round := 0; round < 2; round++ { // fresh check, then the cached result
				check("Online", d.Online())
				check("Put", d.Put("a/new.jpg", strings.NewReader("n"), 1, time.Time{}))
				check("PutPart", d.PutPart(1, "a/new.jpg", strings.NewReader("n"), 1, time.Time{}))
				check("MkdirAll", d.MkdirAll("b/c"))
				check("Rename", d.Rename("a/x.jpg", "a/y.jpg"))
				check("Remove", d.Remove("a/x.jpg"))
				check("Remove missing", d.Remove("a/missing.jpg"))
				check("RemovePart", d.RemovePart(1, "a/x.jpg"))
				_, _, err := d.Stat("a/missing.jpg")
				check("Stat missing", err)
				_, _, err = d.Stat("a/x.jpg")
				check("Stat", err)
				_, _, err = d.Fetch("a/x.jpg", io.Discard)
				check("Fetch", err)
				check("Walk", d.Walk("", func(string, int64, time.Time) error { t.Fatal("walked"); return nil }))
				_, err = d.FreeSpace()
				check("FreeSpace", err)
			}
			sameTree(t, before, tree(t, root))
			if st := d.State(); st.Status != c.status {
				t.Fatalf("status %s, want %s (%s)", st.Status, c.status, st.Reason)
			}
			// Only a missing marker file is ErrMarkerMissing (the reason text stays as it was).
			missing := c.name == "missing" || c.name == "empty mount point"
			if err := d.Online(); errors.Is(err, ErrMarkerMissing) != missing {
				t.Fatalf("errors.Is(%v, ErrMarkerMissing) = %v, want %v", err, !missing, missing)
			}
			if missing && d.State().Reason != "marker missing" {
				t.Fatalf("reason %q", d.State().Reason)
			}
		})
	}
}

func writeMarker(t *testing.T, root string, m Marker) {
	t.Helper()
	os.MkdirAll(filepath.Join(root, ".okphotos"), 0o755)
	b, _ := json.Marshal(m)
	if err := os.WriteFile(filepath.Join(root, ".okphotos/root.json"), b, 0o644); err != nil {
		t.Fatal(err)
	}
}

// The marker result is cached for MarkerTTL, good and bad alike, except that writes never
// trust a cached good result and a cached bad result costs no system call at all.
func TestMarkerCache(t *testing.T) {
	d := newRoot(t, func(c *Config) { c.MarkerTTL = 300 * time.Millisecond })
	put(t, d, "x", []byte("x"))
	var opens atomic.Int32
	d.onOpen = func(string, int) { opens.Add(1) }
	if err := d.Online(); err != nil {
		t.Fatal(err)
	}
	os.Remove(scratch(d, MarkerRel))
	// Reads trust the cached good result within the TTL…
	if _, _, err := d.Stat("x"); err != nil {
		t.Fatalf("cached read: %v", err)
	}
	// …writes do not.
	mustIs(t, d.Put("y", strings.NewReader("y"), 1, time.Time{}), ErrOffline)
	// The bad result is now cached: no system call on the root.
	opens.Store(0)
	_, _, err := d.Stat("x")
	mustIs(t, err, ErrOffline)
	mustIs(t, d.Remove("x"), ErrOffline)
	if n := opens.Load(); n != 0 {
		t.Fatalf("%d opens on an offline root", n)
	}
	// Marker back: still offline until the bad result expires, then online.
	os.WriteFile(scratch(d, MarkerRel), mustMarker(t, d), 0o644)
	mustIs(t, d.Online(), ErrOffline)
	time.Sleep(350 * time.Millisecond)
	if err := d.Online(); err != nil {
		t.Fatal(err)
	}
	if !exists(scratch(d, "x")) || exists(scratch(d, "y")) {
		t.Fatal("tree changed")
	}
}

func mustMarker(t *testing.T, d *Dir) []byte {
	b, _ := json.Marshal(Marker{Format: MarkerFormat, Version: 1, LibraryID: d.cfg.LibraryID, Role: d.cfg.Role, CreatedAt: time.Now().UTC()})
	return b
}

// I8 with the "marker vanishes mid-batch" fault: once it is gone the scratch directory gains
// no file, and a missing file is reported offline rather than missing.
func TestMarkerVanishesMidPut(t *testing.T) {
	for _, step := range []string{"put.create", "put.write", "put.close", "put.recheck", "put.rename"} {
		t.Run(step, func(t *testing.T) {
			f := newFaulty(t, FaultPlan{})
			f.MkdirAll("a")
			put(t, f, "a/before.jpg", []byte("b"))
			before := tree(t, f.root)
			delete(before, ".okphotos/root.json")
			f.Add(Fault{Kind: FaultVanishMarker, Step: step, Path: "a/new.jpg"})
			err := f.Put("a/new.jpg", bytes.NewReader(data(2*BlockSize)), 2*BlockSize, time.Time{})
			if step == "put.rename" {
				// Vanishing between the last marker check and the rename itself cannot be
				// seen; the file is complete. Everything after it is refused.
				if err != nil {
					t.Fatal(err)
				}
				before["a/new.jpg"] = 2 * BlockSize
			} else {
				mustIs(t, err, ErrOffline)
			}
			for i := 0; i < 2; i++ {
				mustIs(t, f.Put("a/other.jpg", strings.NewReader("o"), 1, time.Time{}), ErrOffline)
				mustIs(t, f.MkdirAll("z"), ErrOffline)
				mustIs(t, f.Rename("a/before.jpg", "a/moved.jpg"), ErrOffline)
				mustIs(t, f.Remove("a/before.jpg"), ErrOffline)
				_, _, err = f.Stat("a/gone.jpg")
				mustIs(t, err, ErrOffline)
			}
			sameTree(t, before, tree(t, f.root))
			if err := f.RestoreMarker(); err != nil {
				t.Fatal(err)
			}
		})
	}
}

// A failure that may mean the mount went away is answered with a fresh marker check.
func TestNotExistBecomesOfflineWhenMarkerGone(t *testing.T) {
	d := newRoot(t, func(c *Config) { c.MarkerTTL = time.Hour })
	if err := d.Online(); err != nil {
		t.Fatal(err)
	}
	// Simulate an unmount: the whole tree disappears.
	os.RemoveAll(scratch(d, ".okphotos"))
	_, _, err := d.Stat("a/x.jpg")
	mustIs(t, err, ErrOffline)
	if errors.Is(err, ErrNotExist) {
		t.Fatal("reported missing")
	}
}

func TestWatchdogStall(t *testing.T) {
	const timeout = 200 * time.Millisecond
	f := newFaulty(t, FaultPlan{Faults: []Fault{{Kind: FaultHang, Step: "put.write", Nth: 2}}},
		func(c *Config) { c.StallTimeout = timeout; c.MarkerTTL = 50 * time.Millisecond })
	put(t, f, "seed", []byte("s"))
	ch, stop := f.Watch()
	defer stop()
	if st := <-ch; st.Status != StatusOnline {
		t.Fatal(st)
	}
	t0 := time.Now()
	err := f.Put("big", bytes.NewReader(data(3*BlockSize)), 3*BlockSize, time.Time{})
	took := time.Since(t0)
	mustIs(t, err, ErrStalled)
	if Classify(err) != ClassOffline || errors.Is(err, ErrOffline) {
		t.Fatalf("class %s", Classify(err))
	}
	if took < timeout || took > 3*timeout {
		t.Fatalf("stall detected after %s, watchdog %s", took, timeout)
	}
	if st := <-ch; st.Status != StatusStalled || st.Blocked != 1 {
		t.Fatalf("watch: %+v", st)
	}
	// No new call starts on a stalled root, and none touches it.
	var opens atomic.Int32
	f.onOpen = func(string, int) { opens.Add(1) }
	t1 := time.Now()
	_, _, err = f.Stat("seed")
	mustIs(t, err, ErrStalled)
	mustIs(t, f.Online(), ErrStalled)
	mustIs(t, f.Put("other", strings.NewReader("o"), 1, time.Time{}), ErrStalled)
	if time.Since(t1) > timeout/2 || opens.Load() != 0 {
		t.Fatal("calls on a stalled root were attempted")
	}
	// The blocked call finishes in the background; it starts no further step, so the
	// interrupted write never becomes visible.
	f.Release()
	waitFor(t, 3*time.Second, "online again", func() bool { return f.State().Status == StatusOnline })
	if exists(f.abs("big")) {
		t.Fatal("abandoned Put completed")
	}
	if err := f.Online(); err != nil {
		t.Fatal(err)
	}
	// The watcher sees the recovery.
	deadline := time.After(3 * time.Second)
	for {
		select {
		case st := <-ch:
			if st.Status == StatusOnline {
				return
			}
		case <-deadline:
			t.Fatal("watcher never saw the root online again")
		}
	}
}

// Progress resets the watchdog: a slow transfer that keeps moving is not a stall.
func TestWatchdogCountsProgressNotTotalTime(t *testing.T) {
	const timeout = 200 * time.Millisecond
	f := newFaulty(t, FaultPlan{Faults: []Fault{{Kind: FaultDelay, Step: "put.write", Delay: "80ms", Count: -1}}},
		func(c *Config) { c.StallTimeout = timeout })
	t0 := time.Now()
	put(t, f, "slow", data(6*BlockSize))
	if time.Since(t0) < 2*timeout {
		t.Fatal("delays did not apply")
	}
	// A single delay longer than the watchdog is a stall.
	f.Add(Fault{Kind: FaultDelay, Step: "stat", Delay: "500ms"})
	_, _, err := f.Stat("slow")
	mustIs(t, err, ErrStalled)
	waitFor(t, 3*time.Second, "recovery", func() bool { return f.State().Status == StatusOnline })
}

func TestWatchdogMarkerHang(t *testing.T) {
	f := newFaulty(t, FaultPlan{Faults: []Fault{{Kind: FaultHang, Step: "marker"}}},
		func(c *Config) { c.StallTimeout = 100 * time.Millisecond })
	mustIs(t, f.Online(), ErrStalled)
	if f.State().Status != StatusStalled {
		t.Fatal(f.State())
	}
	f.Release()
	waitFor(t, 3*time.Second, "online", func() bool { return f.State().Status == StatusOnline })
}

// A transfer queued behind a hung one is released with ErrStalled instead of waiting forever.
func TestStallReleasesQueuedTransfers(t *testing.T) {
	f := newFaulty(t, FaultPlan{Faults: []Fault{{Kind: FaultHang, Step: "fetch.read"}}},
		func(c *Config) { c.Transfers = 1; c.StallTimeout = 300 * time.Millisecond })
	put(t, f, "x", []byte("x"))
	errs := make(chan error, 2)
	go func() { _, _, err := f.Fetch("x", io.Discard); errs <- err }()
	time.Sleep(50 * time.Millisecond)
	go func() { _, _, err := f.Fetch("x", io.Discard); errs <- err }()
	for i := 0; i < 2; i++ {
		select {
		case err := <-errs:
			mustIs(t, err, ErrStalled)
		case <-time.After(3 * time.Second):
			t.Fatal("queued transfer did not return")
		}
	}
}

// hookFunc lets a test observe steps directly.
type hookFunc func(step string)

func (h hookFunc) before(c *call, step, p string) (inject, error) { h(step); return inject{}, nil }
func (h hookFunc) after(c *call, step, p string, err error)       {}
func (h hookFunc) beginCall(*Dir, string, string)                 {}
func (h hookFunc) endCall(*Dir, string, string, error)            {}

func TestTransferConcurrencyLimit(t *testing.T) {
	for _, limit := range []int{1, 2, 3} {
		d := newRoot(t, func(c *Config) { c.Transfers = limit })
		var cur, max atomic.Int32
		d.hooks = hookFunc(func(step string) {
			switch step {
			case "put.create", "fetch.open":
				n := cur.Add(1)
				for {
					m := max.Load()
					if n <= m || max.CompareAndSwap(m, n) {
						break
					}
				}
			case "put.write", "fetch.read":
				time.Sleep(20 * time.Millisecond)
			case "put.syncdir", "fetch.close":
				cur.Add(-1)
			}
		})
		var wg sync.WaitGroup
		for i := 0; i < 8; i++ {
			wg.Add(1)
			go func(i int) {
				defer wg.Done()
				rel := "f" + string(rune('a'+i))
				if err := d.Put(rel, bytes.NewReader(data(10)), 10, time.Time{}); err != nil {
					t.Error(err)
				}
				if _, _, err := d.Fetch(rel, io.Discard); err != nil {
					t.Error(err)
				}
			}(i)
		}
		wg.Wait()
		if got := max.Load(); got != int32(limit) {
			t.Fatalf("limit %d: max concurrent transfers %d", limit, got)
		}
	}
}

func TestRename(t *testing.T) {
	d := newRoot(t)
	d.MkdirAll("a")
	d.MkdirAll("b")
	put(t, d, "a/x.jpg", []byte("x"))
	put(t, d, "b/y.jpg", []byte("y"))
	put(t, d, "b/Taken.JPG", []byte("t"))
	before := tree(t, d.root)
	mustIs(t, d.Rename("a/x.jpg", "b/y.jpg"), ErrExists)
	mustIs(t, d.Rename("a/x.jpg", "b/taken.jpg"), ErrExists)
	mustIs(t, d.Rename("a/missing.jpg", "b/z.jpg"), ErrNotExist)
	mustIs(t, d.Rename("a/x.jpg", "c/z.jpg"), ErrNotExist)
	mustIs(t, d.Rename("a", "c"), ErrBadPath)
	for _, bad := range []string{"/abs/z.jpg", "../other-root/z.jpg", "b/../../z.jpg", ".okphotos/root.json", "b/.z.part-1"} {
		mustIs(t, d.Rename("a/x.jpg", bad), ErrBadPath)
	}
	sameTree(t, before, tree(t, d.root))
	if err := d.Rename("a/x.jpg", "b/z.jpg"); err != nil {
		t.Fatal(err)
	}
	if exists(scratch(d, "a/x.jpg")) || !exists(scratch(d, "b/z.jpg")) {
		t.Fatal("rename did not happen")
	}
	// A case-only rename does not collide with itself.
	if err := d.Rename("b/z.jpg", "b/Z.jpg"); err != nil {
		t.Fatal(err)
	}
	// Trash.
	tp := TrashPath("b/Z.jpg", time.Date(2026, 12, 10, 23, 0, 0, 0, time.FixedZone("x", -3600*5)))
	if tp != ".okphotos/trash/2026-12-11/b/Z.jpg" {
		t.Fatal(tp)
	}
	if err := d.MkdirAll(".okphotos/trash/2026-12-11/b"); err != nil {
		t.Fatal(err)
	}
	if err := d.Rename("b/Z.jpg", tp); err != nil {
		t.Fatal(err)
	}
	// Walk skips the trash with the rest of .okphotos.
	d.Walk("", func(rel string, _ int64, _ time.Time) error {
		if strings.HasPrefix(rel, ".okphotos") {
			t.Fatalf("walked into %s", rel)
		}
		return nil
	})
}

func TestRemove(t *testing.T) {
	d := newRoot(t)
	d.MkdirAll("a/b")
	put(t, d, "a/x", []byte("x"))
	if err := d.Remove("a/x"); err != nil {
		t.Fatal(err)
	}
	if err := d.Remove("a/x"); err != nil {
		t.Fatalf("missing file: %v", err)
	}
	mustIs(t, d.Remove("a/b"), ErrBadPath)
	if !exists(scratch(d, "a/b")) || !exists(scratch(d, "a")) {
		t.Fatal("directory removed")
	}
}

func TestMkdirAll(t *testing.T) {
	d := newRoot(t)
	if err := d.MkdirAll("2026/2026-12 Kyoto/day1"); err != nil {
		t.Fatal(err)
	}
	if err := d.MkdirAll("2026/2026-12 Kyoto/day1"); err != nil {
		t.Fatal(err)
	}
	if fi, err := os.Stat(scratch(d, "2026/2026-12 Kyoto/day1")); err != nil || !fi.IsDir() {
		t.Fatal(err)
	}
	put(t, d, "2026/file", []byte("f"))
	mustIs(t, d.MkdirAll("2026/file/sub"), ErrBadPath)
	mustIs(t, d.MkdirAll("2026/file"), ErrBadPath)
}

func TestWalk(t *testing.T) {
	d := newRoot(t)
	for _, dir := range []string{"b", "a/c", "a/b"} {
		d.MkdirAll(dir)
	}
	for _, rel := range []string{"z.jpg", "b/2.jpg", "b/1.jpg", "a/c/x", "a/b/y", "a/a"} {
		put(t, d, rel, []byte(rel))
	}
	os.WriteFile(scratch(d, "a/.y.part-7"), []byte("p"), 0o644)
	os.Symlink("z.jpg", scratch(d, "link"))
	var got []string
	err := d.Walk("", func(rel string, size int64, _ time.Time) error {
		got = append(got, rel)
		if size != int64(len(rel)) && !IsPartName(rel) {
			t.Errorf("%s size %d", rel, size)
		}
		return nil
	})
	if err != nil {
		t.Fatal(err)
	}
	want := "a/.y.part-7 a/a a/b/y a/c/x b/1.jpg b/2.jpg z.jpg"
	if strings.Join(got, " ") != want {
		t.Fatalf("walk order:\n got %s\nwant %s", strings.Join(got, " "), want)
	}
	got = nil
	d.Walk("a/b", func(rel string, _ int64, _ time.Time) error { got = append(got, rel); return nil })
	if strings.Join(got, " ") != "a/b/y" {
		t.Fatal(got)
	}
	stop := errors.New("stop")
	if err := d.Walk("", func(string, int64, time.Time) error { return stop }); err != stop {
		t.Fatalf("callback error: %v", err)
	}
	mustIs(t, d.Walk("nope", func(string, int64, time.Time) error { return nil }), ErrNotExist)
	mustIs(t, d.Walk("z.jpg", func(string, int64, time.Time) error { return nil }), ErrBadPath)
}

func TestInitRoot(t *testing.T) {
	cfg := testConfig(t)
	m, err := InitRoot(cfg)
	if err != nil || m.LibraryID != testLib || m.Role != RoleWorking {
		t.Fatal(m, err)
	}
	raw, _ := os.ReadFile(filepath.Join(cfg.Path.p, ".okphotos/root.json"))
	var back Marker
	if err := json.Unmarshal(raw, &back); err != nil || back.Format != "okphotos-root" || back.Version != 1 {
		t.Fatalf("%s %v", raw, err)
	}
	if _, err := InitRoot(cfg); err != nil {
		t.Fatalf("same marker again: %v", err)
	}
	other := cfg
	other.LibraryID = NewLibraryID()
	_, err = InitRoot(other)
	mustIs(t, err, ErrForeignRoot)
	other = cfg
	other.Role = RoleBackup
	_, err = InitRoot(other)
	mustIs(t, err, ErrForeignRoot)
	cfg.Path, _ = ParseRootPath(filepath.Join(t.TempDir(), "absent"))
	_, err = InitRoot(cfg)
	var rpe *RootPathError
	if !errors.As(err, &rpe) || rpe.Reason != ReasonNotFound {
		t.Fatal(err)
	}
}

// A failed first write cannot be diagnosed by reading the not-yet-created marker.
func TestInitPreservesWriteError(t *testing.T) {
	d, err := Open(testConfig(t))
	if err != nil {
		t.Fatal(err)
	}
	err = d.run("init", MarkerRel, callOpts{noMarker: true, transfer: true}, func(c *call) error {
		return c.stepErr("put.sync", syscall.EIO)
	})
	var fe *Error
	if !errors.As(err, &fe) || fe.Step != "put.sync" || !errors.Is(err, syscall.EIO) ||
		errors.Is(err, ErrOffline) || errors.Is(err, ErrMarkerMissing) {
		t.Fatalf("lost the original marker write error: %v", err)
	}
}

func TestOpenValidatesConfig(t *testing.T) {
	cfg := testConfig(t)
	for _, mut := range []func(*Config){
		func(c *Config) { c.LibraryID = "short" },
		func(c *Config) { c.LibraryID = strings.ToUpper(testLib) },
		func(c *Config) { c.Role = "attic" },
		func(c *Config) { c.Path = RootPath{} },
		func(c *Config) { c.Transfers = -1 },
	} {
		c := cfg
		mut(&c)
		if _, err := Open(c); err == nil {
			t.Fatalf("accepted %+v", c)
		}
	}
	d, _ := Open(cfg)
	if d.Config().Transfers != 2 || DefaultStallTimeout != 30*time.Second || DefaultMarkerTTL != 5*time.Second {
		t.Fatal("defaults")
	}
}

func TestFreeSpace(t *testing.T) {
	d := newRoot(t)
	n, err := d.FreeSpace()
	if err != nil || n <= 0 {
		t.Fatal(n, err)
	}
}

func TestErrorShape(t *testing.T) {
	d := newRoot(t)
	_, _, err := d.Stat("a/b.jpg")
	var fe *Error
	if !errors.As(err, &fe) || fe.Op != "stat" || fe.Rel != "a/b.jpg" || fe.Step != "stat" || fe.Role != RoleWorking {
		t.Fatalf("%#v", err)
	}
	if !errors.Is(err, syscall.ENOENT) {
		t.Fatal("cause lost")
	}
	if !strings.Contains(err.Error(), "stat working:a/b.jpg") {
		t.Fatal(err.Error())
	}
}
