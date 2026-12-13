package develop

import (
	"bytes"
	"context"
	"crypto/sha256"
	"encoding/json"
	"fmt"
	"image/jpeg"
	"os"
	"path/filepath"
	"reflect"
	"runtime"
	"sync/atomic"
	"testing"
	"time"

	"okphotos/internal/cache"
	"okphotos/internal/catalog"
	"okphotos/internal/filecheck"
	"okphotos/internal/imaging"
	"okphotos/internal/jobs"
)

type exportTestSource func(context.Context, *catalog.Asset) (Original, error)

func (s exportTestSource) Key(a *catalog.Asset) string { return fmt.Sprint(a.ID) }
func (s exportTestSource) Acquire(ctx context.Context, a *catalog.Asset) (Original, error) {
	return s(ctx, a)
}

func exportAsset(t testing.TB, cat *catalog.Catalog, folder, name string, w, h int) int64 {
	t.Helper()
	ctx := context.Background()
	var folderID int64
	if err := cat.Update(ctx, func(tx *catalog.Tx) error {
		f, err := tx.EnsureFolderPath(folder)
		if err == nil {
			folderID = f.ID
		}
		return err
	}); err != nil {
		t.Fatal(err)
	}
	id, err := cat.InsertAsset(ctx, catalog.NewAsset{SHA256: sha256.Sum256([]byte(folder + "/" + name)), Size: 1000, Kind: "raw", FolderID: folderID, Name: name, Width: w, Height: h})
	if err != nil {
		t.Fatal(err)
	}
	return id
}

// One op is a complete eight-image job, including catalog reads, acquisition,
// full-resolution JPEG render, encode and publication to a temporary directory.
func BenchmarkExportBatch(b *testing.B) {
	ctx := context.Background()
	cat, err := catalog.Open(filepath.Join(b.TempDir(), "catalog", "okphotos.db"), nil)
	if err != nil {
		b.Fatal(err)
	}
	defer cat.Close()
	core, err := imaging.NewContext()
	if err != nil {
		b.Fatal(err)
	}
	defer core.Close()
	src := exportTestSource(func(ctx context.Context, a *catalog.Asset) (Original, error) {
		select {
		case <-ctx.Done():
			return Original{}, ctx.Err()
		case <-time.After(40 * time.Millisecond):
		}
		return SyntheticSource{}.Acquire(ctx, a)
	})
	m := New(core, nil, nil, Options{Source: src, Catalog: func(fn func(*catalog.Catalog) error) error { return fn(cat) }})
	defer m.Close()
	jm, err := jobs.New(jobs.Options{})
	if err != nil {
		b.Fatal(err)
	}
	defer jm.Shutdown(ctx)
	ids := make([]int64, 8)
	for i := range ids {
		ids[i] = exportAsset(b, cat, "batch", fmt.Sprintf("photo%d.DNG", i), 1800, 1200)
	}
	dest := b.TempDir()
	o, herr := m.exportOptions(&dest, nil, nil, nil, nil, nil, nil, nil, nil)
	if herr != nil {
		b.Fatal(herr)
	}
	o.onConflict = "replace"
	b.ResetTimer()
	for i := 0; i < b.N; i++ {
		j, err := jm.Start(jobs.KindExport, func(ctx context.Context, t *jobs.Task) (any, error) { return m.runExport(ctx, t, ids, o) })
		if err != nil {
			b.Fatal(err)
		}
		j, err = jm.Wait(ctx, j.ID)
		var r exportResult
		if err != nil || json.Unmarshal(j.Result, &r) != nil || r.Exported != len(ids) {
			b.Fatalf("job: %+v %v", j, err)
		}
	}
	b.StopTimer()
}

func exportResultFor(t *testing.T, j jobResp) exportResult {
	t.Helper()
	var res exportResult
	if err := json.Unmarshal(j.Job.Result, &res); err != nil {
		t.Fatalf("job: %+v: %v", j.Job, err)
	}
	return res
}

func TestExportOverlapAndCancel(t *testing.T) {
	if runtime.GOMAXPROCS(0) < 2 || physicalMemory() < 8<<30 {
		t.Skip("serial resource budget")
	}
	// Asset 1 cannot begin rendering until 2 is inside Acquire. Asset 2
	// cannot finish until cancelled. Publishing 1 proves actual overlap,
	// rather than simply observing two concurrent fetches.
	second := make(chan struct{})
	var started, stopped, released atomic.Int32
	src := exportTestSource(func(ctx context.Context, a *catalog.Asset) (Original, error) {
		started.Add(1)
		switch a.Name {
		case "IMG_00001.DNG":
			select {
			case <-second:
			case <-ctx.Done():
				return Original{}, ctx.Err()
			}
			orig, err := SyntheticSource{}.Acquire(ctx, a)
			orig.Release = func() { released.Add(1) }
			return orig, err
		case "IMG_00002.DNG":
			close(second)
		}
		<-ctx.Done()
		stopped.Add(1)
		return Original{}, ctx.Err()
	})
	e := newEnv(t, Options{Workers: 1, Source: src})
	ids := []int64{e.asset(800, 600, ""), e.asset(800, 600, ""), e.asset(800, 600, ""), e.asset(800, 600, "")}
	dest := t.TempDir()
	id := e.startExport(map[string]any{"ids": ids, "dest": dest})
	waitFor(t, 5*time.Second, "first commit while second blocked", func() bool { return started.Load() >= 3 && e.job(id).Job.Progress.Done == 1 })
	e.ok("POST", "/api/jobs/"+id+"/cancel", nil, 200, nil)
	j := e.waitJob(id)
	r := exportResultFor(t, j)
	if j.Job.State != "cancelled" || j.Job.Progress.Done != 1 || r.Exported != 1 || len(r.Failed) != 0 || !reflect.DeepEqual(r.Files, []string{"IMG_00001.jpg"}) {
		t.Fatalf("partial result %+v, job %+v", r, j.Job)
	}
	entries, err := os.ReadDir(dest)
	if err != nil || len(entries) != 1 || entries[0].Name() != r.Files[0] || started.Load() != 3 || stopped.Load() != 2 || released.Load() != 1 || e.m.pool.busy() != 0 {
		t.Fatalf("entries %v: %v; started/stopped/released %d/%d/%d", entries, err, started.Load(), stopped.Load(), released.Load())
	}
}

func TestExportBatchNames(t *testing.T) {
	for _, tc := range []struct {
		policy string
		files  []string
		widths []int
	}{
		{"suffix", []string{"Moon-3.jpg", "MOON-4.jpg", "moon-2-2.jpg"}, []int{120, 140, 160}},
		{"skip", []string{}, nil},
		{"replace", []string{"moon.JPG", "MOON-3.jpg", "MOON-2.jpg"}, []int{120, 140, 160}},
	} {
		t.Run(tc.policy, func(t *testing.T) {
			var calls atomic.Int32
			e := newEnv(t, Options{Source: exportTestSource(func(ctx context.Context, a *catalog.Asset) (Original, error) {
				calls.Add(1)
				return SyntheticSource{}.Acquire(ctx, a)
			})})
			var ids []int64
			for i, n := range []string{"Moon.DNG", "MOON.raw", "moon-2.DNG"} {
				ids = append(ids, exportAsset(t, e.cat, fmt.Sprintf("batch/%d", i), n, 120+20*i, 80))
			}
			dest := t.TempDir()
			for _, name := range []string{"moon.JPG", "MOON-2.jpg"} {
				if err := os.WriteFile(filepath.Join(dest, name), []byte("old"), 0600); err != nil {
					t.Fatal(err)
				}
			}
			j := e.waitJob(e.startExport(map[string]any{"ids": ids, "dest": dest, "on_conflict": tc.policy, "metadata": "none", "gpu": false}))
			r := exportResultFor(t, j)
			if j.Job.State != "done" || j.Job.Progress.Done != 3 || !reflect.DeepEqual(r.Files, tc.files) || r.Exported != len(tc.files) || int(calls.Load()) != r.Exported || len(r.Skipped) != 3-r.Exported || len(r.Failed) != 0 || r.GPURequested || r.Copied != 0 {
				t.Fatalf("result %+v calls %d", r, calls.Load())
			}
			for i, name := range r.Files {
				data, err := os.ReadFile(filepath.Join(dest, name))
				if err != nil {
					t.Fatal(err)
				}
				exif, icc, _, _, err := filecheck.JPEGSegments(data)
				if err != nil || exif != nil || icc == nil {
					t.Fatalf("metadata: EXIF %d ICC %d err %v", len(exif), len(icc), err)
				}
				cfg, err := jpeg.DecodeConfig(bytes.NewReader(data))
				if err != nil || cfg.Width != tc.widths[i] {
					t.Fatalf("%s width %d: %v", name, cfg.Width, err)
				}
			}
			if tc.policy != "replace" {
				for _, name := range []string{"moon.JPG", "MOON-2.jpg"} {
					if data, err := os.ReadFile(filepath.Join(dest, name)); err != nil || string(data) != "old" {
						t.Fatalf("clobbered %s", name)
					}
				}
			}
		})
	}
}

func TestExportFailureDoesNotClaimName(t *testing.T) {
	for _, policy := range []string{"skip", "suffix", "replace"} {
		t.Run(policy, func(t *testing.T) {
			src := exportTestSource(func(ctx context.Context, a *catalog.Asset) (Original, error) {
				if a.Name == "Same.DNG" {
					return Original{}, &RootOfflineError{Root: "missing"}
				}
				return SyntheticSource{}.Acquire(ctx, a)
			})
			e := newEnv(t, Options{Source: src})
			ids := []int64{exportAsset(t, e.cat, "bad", "Same.DNG", 100, 80), exportAsset(t, e.cat, "good", "same.DNG", 110, 80), exportAsset(t, e.cat, "last", "SAME.DNG", 130, 80)}
			j := e.waitJob(e.startExport(map[string]any{"ids": ids, "dest": t.TempDir(), "on_conflict": policy}))
			r := exportResultFor(t, j)
			want := []string{"same.jpg", "SAME-2.jpg"}
			if policy == "skip" {
				want = want[:1]
				if !reflect.DeepEqual(r.Skipped, []pasteSkipped{{ids[2], "dest_exists"}}) {
					t.Fatalf("skips %+v", r)
				}
			}
			if j.Job.Progress.Done != 3 || !reflect.DeepEqual(r.Files, want) || len(r.Failed) != 1 || r.Failed[0].ID != ids[0] || r.Failed[0].Error != "root_offline" {
				t.Fatalf("result %+v", r)
			}
		})
	}
}

func TestExportCachePressure(t *testing.T) {
	if runtime.GOMAXPROCS(0) < 2 || physicalMemory() < 8<<30 {
		t.Skip("serial resource budget")
	}
	var tries, pins atomic.Int32
	e := newEnv(t, Options{Source: exportTestSource(func(ctx context.Context, a *catalog.Asset) (Original, error) {
		if a.Name == "IMG_00002.DNG" && tries.Add(1) == 1 {
			return Original{}, cache.ErrNoRoom
		}
		pins.Add(1)
		orig, err := SyntheticSource{}.Acquire(ctx, a)
		orig.Release = func() { pins.Add(-1) }
		return orig, err
	})})
	ids := []int64{e.asset(120, 80, ""), e.asset(120, 80, ""), e.asset(120, 80, "")}
	r := exportResultFor(t, e.waitJob(e.startExport(map[string]any{"ids": ids, "dest": t.TempDir()})))
	if r.Exported != 3 || tries.Load() != 2 || pins.Load() != 0 {
		t.Fatalf("result %+v; tries %d pins %d", r, tries.Load(), pins.Load())
	}
}

// A file created by an unrelated writer after the initial directory scan
// must survive even when the requested policy is replace.
func TestExportLateCollision(t *testing.T) {
	for _, policy := range []string{"skip", "suffix", "replace"} {
		t.Run(policy, func(t *testing.T) {
			dest := t.TempDir()
			path := filepath.Join(dest, "IMG_00001.jpg")
			e := newEnv(t, Options{Source: exportTestSource(func(ctx context.Context, a *catalog.Asset) (Original, error) {
				if err := os.WriteFile(path, []byte("late"), 0600); err != nil {
					return Original{}, err
				}
				return SyntheticSource{}.Acquire(ctx, a)
			})})
			r := exportResultFor(t, e.waitJob(e.startExport(map[string]any{"ids": []int64{e.asset(120, 80, "")}, "dest": dest, "on_conflict": policy})))
			if data, err := os.ReadFile(path); err != nil || string(data) != "late" {
				t.Fatalf("late output overwritten: %v", err)
			}
			if policy == "skip" {
				if r.Exported != 0 || len(r.Skipped) != 1 {
					t.Fatalf("result %+v", r)
				}
			} else if !reflect.DeepEqual(r.Files, []string{"IMG_00001-2.jpg"}) {
				t.Fatalf("result %+v", r)
			}
			if entries, err := os.ReadDir(dest); err != nil || len(entries) != r.Exported+1 {
				t.Fatalf("files %v %v", entries, err)
			}
		})
	}
}

func TestExportConcurrentReplace(t *testing.T) {
	started := make(chan struct{}, 2)
	ready := make(chan struct{})
	e := newEnv(t, Options{Source: exportTestSource(func(ctx context.Context, a *catalog.Asset) (Original, error) {
		started <- struct{}{}
		select {
		case <-ready:
		case <-ctx.Done():
			return Original{}, ctx.Err()
		}
		return SyntheticSource{}.Acquire(ctx, a)
	})})
	dest := t.TempDir()
	alias := filepath.Join(t.TempDir(), "alias")
	if err := os.Symlink(dest, alias); err != nil {
		t.Fatal(err)
	}
	var jobs []string
	for i, name := range []string{"sun.dng", "SUN.dng"} {
		id := exportAsset(t, e.cat, fmt.Sprintf("set%d", i), name, 120+20*i, 80)
		jobs = append(jobs, e.startExport(map[string]any{"ids": []int64{id}, "dest": []string{dest, alias}[i], "on_conflict": "replace"}))
	}
	waitFor(t, 5*time.Second, "both exports acquiring", func() bool { return len(started) == 2 })
	close(ready)
	for i, id := range jobs {
		r := exportResultFor(t, e.waitJob(id))
		if r.Exported != 1 {
			t.Fatalf("result %+v", r)
		}
		data, err := os.ReadFile(filepath.Join(dest, r.Files[0]))
		if err != nil {
			t.Fatal(err)
		}
		cfg, err := jpeg.DecodeConfig(bytes.NewReader(data))
		if err != nil || cfg.Width != 120+20*i {
			t.Fatalf("%s: width %d, %v", r.Files[0], cfg.Width, err)
		}
	}
	if entries, err := os.ReadDir(dest); err != nil || len(entries) != 2 {
		t.Fatalf("files %v %v", entries, err)
	}
}

func TestExportPublishFailure(t *testing.T) {
	e := newEnv(t, Options{})
	dest := t.TempDir()
	if err := os.Mkdir(filepath.Join(dest, "IMG_00001.jpg"), 0700); err != nil {
		t.Fatal(err)
	}
	ids := []int64{e.asset(120, 80, ""), e.asset(140, 80, "")}
	r := exportResultFor(t, e.waitJob(e.startExport(map[string]any{"ids": ids, "dest": dest, "on_conflict": "replace"})))
	if len(r.Failed) != 1 || r.Failed[0].ID != ids[0] || r.Failed[0].Error != "io_error" || !reflect.DeepEqual(r.Files, []string{"IMG_00002.jpg"}) {
		t.Fatalf("result %+v", r)
	}
	if entries, err := os.ReadDir(dest); err != nil || len(entries) != 2 {
		t.Fatalf("files %v %v", entries, err)
	}
}
