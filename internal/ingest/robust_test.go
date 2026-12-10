package ingest

import (
	"context"
	"fmt"
	"os"
	"path/filepath"
	"strings"
	"sync"
	"testing"
	"time"

	"okphotos/internal/cache"
	"okphotos/internal/server/events"
)

// fakeCtl writes a wrapper around okphotoctl that crashes (SIGSEGV) on files containing
// OKCRASH and hangs on files containing OKHANG, and otherwise runs the real one.
func fakeCtl(t *testing.T) string {
	real := ctlPath(t)
	p := filepath.Join(t.TempDir(), "okphotoctl-fake")
	script := fmt.Sprintf(`#!/bin/sh
for a in "$@"; do
  if [ -f "$a" ]; then
    if grep -q OKCRASH "$a"; then kill -SEGV $$; fi
    if grep -q OKHANG "$a"; then exec sleep 30; fi
  fi
done
exec %q "$@"
`, real)
	if err := os.WriteFile(p, []byte(script), 0o755); err != nil {
		t.Fatal(err)
	}
	return p
}

// A file that crashes or hangs the child decoder is still imported, without a preview and with
// the reason recorded; the daemon (this process) is unaffected.
func TestDecoderCrashAndHangAreContained(t *testing.T) {
	ctl := fakeCtl(t)
	e := newEnv(t, func(c *Config) { c.Ctl = ctl; c.DecodeTimeout = 700 * time.Millisecond })
	crash, _ := makeDNG(t, dngOpts{seed: 1, model: "OKCRASH"})
	hang, _ := makeDNG(t, dngOpts{seed: 2, model: "OKHANG"})
	good, _ := makeDNG(t, dngOpts{seed: 3})
	e.write("c/crash.dng", crash)
	e.write("c/hang.dng", hang)
	e.write("c/good.dng", good)
	start := time.Now()
	s := e.scan("X", HashAlways)
	for _, it := range s.Items() {
		if it.Status != StatusNew || !it.Import {
			t.Errorf("%s: %s", it.Rel, it.Status)
		}
	}
	res := e.importAll(s)
	if res.Imported != 3 || len(res.Failed) != 0 {
		t.Fatalf("result %+v", res)
	}
	if el := time.Since(start); el > 15*time.Second {
		t.Errorf("took %s: the hang was not cut off", el)
	}
	files, err := e.in.Files(context.Background(), res.ImportID)
	if err != nil {
		t.Fatal(err)
	}
	want := map[string]string{"c/crash.dng": ProblemCrash, "c/hang.dng": ProblemTimeout, "c/good.dng": ""}
	for _, f := range files {
		if f.Error != want[f.Rel] || f.State != stateStored {
			t.Errorf("%s: state %s error %q (%s), want %q", f.Rel, f.State, f.Error, f.Message, want[f.Rel])
		}
		a := e.assetDetail(f.AssetID).Asset
		hasThumb := e.cache.Contains(cache.Thumbs, cache.Key{SHA: a.SHA()})
		if hasThumb != (f.Rel == "c/good.dng") {
			t.Errorf("%s: thumbnail %v", f.Rel, hasThumb)
		}
		if f.Rel != "c/good.dng" && (a.DevelopReason != "unsupported_raw" || a.EmbeddedWidth != 0) {
			t.Errorf("%s: %+v", f.Rel, a)
		}
	}
}

// Back-pressure: a 65-unit source into an inbox with 30 units free and a high-water mark of 20
// (the "65 GB with 30 GB free" case, scaled down to megabytes) completes, with the inbox never
// above the 10 units the mark leaves, while a slow store operation drains it.
func TestBackPressureHoldsInboxUnderMark(t *testing.T) {
	const unit = 1 << 20
	const capacity, mark = 30 * unit, 20 * unit
	var e *env
	var mu sync.Mutex
	var maxInbox int64
	var paused bool
	pausedCh := make(chan struct{})
	var pauseOnce sync.Once
	// measure walks the inbox, which unlike statfs is not atomic: a walk that counts a file in
	// inbox/<id>/ which the drain removes before the walk reaches tmp/, and there a file the
	// copier wrote after that removal, adds up bytes that were never in the inbox together
	// (seen under load as a peak of 10.5 or 11 units). The drain removes under walkMu, so a walk
	// sees only additions while it runs; reading inbox/<id>/ before tmp/ it can only miss a file
	// renamed out of tmp/ meanwhile, never count one twice. So it never reports more than the
	// inbox held at its end.
	var walkMu sync.RWMutex
	measure := func() int64 {
		walkMu.RLock()
		n, err := dirBytes(filepath.Join(e.state, "inbox"))
		walkMu.RUnlock()
		if err != nil {
			t.Error(err)
		}
		mu.Lock()
		if n > maxInbox {
			maxInbox = n
		}
		mu.Unlock()
		return n
	}
	// used is what the fake file system reports as used. A plain walk of inbox/<id> reads the
	// directory before descending into tmp/, so a tmp file the finisher renames into
	// inbox/<id>/ mid-walk is missed and the walk under-reports by a file (statfs is atomic).
	// Walking every tmp/ first can only over-report a renamed file, never miss it.
	used := func() int64 {
		var n int64
		tmps, _ := filepath.Glob(filepath.Join(e.state, "inbox", "*", "tmp"))
		for _, d := range tmps {
			b, err := dirBytes(d)
			if err != nil {
				t.Error(err)
			}
			n += b
		}
		ids, _ := filepath.Glob(filepath.Join(e.state, "inbox", "*"))
		for _, d := range ids {
			ents, _ := os.ReadDir(d)
			for _, de := range ents {
				if info, err := de.Info(); err == nil && info.Mode().IsRegular() {
					n += info.Size()
				}
			}
		}
		measure()
		return n
	}
	// The store operation: serial and slow (15 ms a file), and it starts only once copying has
	// paused, so the inbox reaches the mark in every run however the machine's load paces the
	// copier against the drain (it used to keep up now and then: no pause, nothing exercised).
	drainQ := make(chan string, 128)
	drainDone, drained := make(chan struct{}), make(chan struct{})
	go func() {
		defer close(drained)
		select {
		case <-pausedCh:
		case <-drainDone: // the run ended without pausing: reported below
		case <-time.After(30 * time.Second): // paused without the event: reported below
		}
		for p := range drainQ {
			time.Sleep(15 * time.Millisecond)
			walkMu.Lock()
			os.Remove(p)
			walkMu.Unlock()
		}
	}()
	defer func() {
		close(drainDone)
		close(drainQ)
		<-drained
	}()
	e = newEnv(t, func(c *Config) {
		c.InboxMinFree = mark
		c.PollInterval = 5 * time.Millisecond
		c.FreeBytes = func(string) (int64, error) { return capacity - used(), nil }
		c.Events = publisherFunc(func(name string, data any) {
			if d, ok := data.(events.ImportData); ok && d.InboxPaused {
				mu.Lock()
				paused = true
				mu.Unlock()
				pauseOnce.Do(func() { close(pausedCh) })
			}
		})
		c.Storer = StorerFunc(func(ctx context.Context, id int64, p string) error {
			if err := e.storer.Store(ctx, id, p); err != nil { // records the hand-off
				return err
			}
			drainQ <- p
			measure()
			return nil
		})
	})
	for i := 0; i < 65; i++ {
		b := make([]byte, unit)
		for j := range b {
			b[j] = byte(i*31 + j)
		}
		e.write(fmt.Sprintf("big/f%02d.bin", i), b)
	}
	old := testHook
	testHook = func(point string, idx int) { measure() }
	defer func() { testHook = old }()
	s := e.scan("Big", HashNever)
	if sp, err := e.in.Space(s.Snapshot().Summary().Bytes.ToImport); err != nil || sp.Fits {
		t.Errorf("space %+v %v: 65 units should not fit at once", sp, err)
	}
	res := e.importAll(s)
	if res.Imported != 65 || len(res.Failed) != 0 {
		t.Fatalf("result %+v", res)
	}
	if maxInbox > capacity-mark {
		t.Errorf("inbox reached %d bytes, above the %d the mark leaves", maxInbox, capacity-mark)
	}
	if maxInbox < 5*unit {
		t.Errorf("inbox peaked at %d bytes: back-pressure was not exercised", maxInbox)
	}
	if !paused {
		t.Error("no import event reported inbox_paused")
	}
	t.Logf("inbox peak %.1f of %d units allowed", float64(maxInbox)/unit, (capacity-mark)/unit)
}

// A file that cannot fit even with an empty inbox fails with no_space instead of waiting forever.
func TestNoSpaceWithEmptyInbox(t *testing.T) {
	e := newEnv(t, func(c *Config) {
		c.InboxMinFree = 100
		c.FreeBytes = func(string) (int64, error) { return 150, nil }
	})
	e.write("d/small.bin", make([]byte, 40))
	e.write("d/large.bin", make([]byte, 60)) // differs in size, so not a duplicate
	res := e.importAll(e.scan("D", HashAlways))
	if res.Imported != 1 || len(res.Failed) != 1 || res.Failed[0].Error != FailNoSpace || res.Failed[0].Rel != "d/large.bin" {
		t.Fatalf("result %+v", res)
	}
}

type publisherFunc func(name string, data any)

func (p publisherFunc) Publish(ev events.Event) { p(ev.Name, ev.Data) }

// The `import` event goes copy → store → done (API.md 2): "store" once, after the last file is
// copied and handed to the store operation, with every file counted, and before "done". Both
// phase changes skip the event throttle.
func TestImportEventPhases(t *testing.T) {
	var mu sync.Mutex
	var phases []events.ImportData
	e := newEnv(t, func(c *Config) {
		c.Events = publisherFunc(func(name string, data any) {
			if d, ok := data.(events.ImportData); ok {
				mu.Lock()
				phases = append(phases, d)
				mu.Unlock()
			}
		})
	})
	for i := 0; i < 4; i++ {
		e.write(fmt.Sprintf("p/f%d.bin", i), []byte(fmt.Sprintf("file %d", i)))
	}
	res := e.importAll(e.scan("P", HashNever))
	if res.Imported != 4 {
		t.Fatalf("result %+v", res)
	}
	mu.Lock()
	defer mu.Unlock()
	var seq []string
	for _, d := range phases {
		if len(seq) == 0 || seq[len(seq)-1] != d.Phase {
			seq = append(seq, d.Phase)
		}
	}
	if got := strings.Join(seq, ","); got != "copy,store,done" {
		t.Fatalf("phase sequence %q, want copy,store,done", got)
	}
	for _, d := range phases {
		if d.Phase == "store" && (d.FilesDone != 4 || d.FilesTotal != 4) {
			t.Errorf("store event %+v: every file should be counted", d)
		}
	}
	for _, ph := range []string{"store", "done"} {
		if ev := events.Import(events.ImportData{Phase: ph}); !ev.Final {
			t.Errorf("phase %q is throttled; a phase change must always be sent", ph)
		}
	}
	if events.Import(events.ImportData{Phase: "copy"}).Final {
		t.Error(`phase "copy" skips the throttle`)
	}
}
