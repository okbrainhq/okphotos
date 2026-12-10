package ingest

import (
	"context"
	"crypto/sha256"
	"fmt"
	"io"
	"os"
	"path/filepath"
	"sort"
	"strconv"
	"strings"
	"sync"
	"testing"
	"time"

	"okphotos/internal/cache"
	"okphotos/internal/catalog"
	"okphotos/internal/imaging"
	"okphotos/internal/samples"
	"okphotos/tools/corpus/mountcheck"
)

// Tests on real files. They never write to the sample set or the drive: those are import
// sources, opened read-only. The scratch library lives on the SSD under OKPHOTOS_SCRATCH
// (default ~/data), never under / (little free space) or the default STATE/CACHE.

// scratchDir makes a scratch directory with at least need bytes free, removed at the end.
func scratchDir(t *testing.T, need int64) string {
	t.Helper()
	base := os.Getenv("OKPHOTOS_SCRATCH")
	if base == "" {
		home, err := os.UserHomeDir()
		if err != nil {
			t.Fatal(err)
		}
		base = filepath.Join(home, "data")
	}
	free, err := cache.FreeBytes(base)
	if err != nil {
		t.Skipf("scratch base %s: %v (set OKPHOTOS_SCRATCH)", base, err)
	}
	if free < need {
		t.Skipf("SKIPPED: %s has %.1f GB free; this test needs %.1f GB (set OKPHOTOS_SCRATCH)", base, float64(free)/1e9, float64(need)/1e9)
	}
	dir, err := os.MkdirTemp(base, "okphotos-b5-scratch-")
	if err != nil {
		t.Fatal(err)
	}
	t.Cleanup(func() { os.RemoveAll(dir) })
	return dir
}

// adoptingStorer stands in for WP-B4's store operation: one background worker re-hashes each
// handed-off inbox file (as `verify` would read the stored copy) and adopts it into the cache's
// originals, which drains the inbox. The copy to the working root is left out: the scratch SSD
// cannot hold the whole slice twice.
type adoptingStorer struct {
	c     *cache.Cache
	queue chan [2]string
	wg    sync.WaitGroup
	mu    sync.Mutex
	errs  []error
	n     int
	bytes int64
}

func newAdoptingStorer(c *cache.Cache) *adoptingStorer {
	s := &adoptingStorer{c: c, queue: make(chan [2]string, 1<<16)}
	s.wg.Add(1)
	go func() {
		defer s.wg.Done()
		for job := range s.queue {
			p, sha := job[0], job[1]
			err := func() error {
				f, err := os.Open(p)
				if err != nil {
					return err
				}
				h := sha256.New()
				n, err := io.Copy(h, f)
				f.Close()
				if err != nil {
					return err
				}
				if got := fmt.Sprintf("%x", h.Sum(nil)); got != sha {
					return fmt.Errorf("inbox copy hashes to %s, not %s", got, sha)
				}
				if _, err := s.c.Adopt(p, cache.Key{SHA: sha, Ext: inboxExtOfPath(p)}); err != nil {
					if err == cache.ErrNoRoom {
						return os.Remove(p)
					}
					return err
				}
				s.mu.Lock()
				s.n++
				s.bytes += n
				s.mu.Unlock()
				return nil
			}()
			if err != nil {
				s.mu.Lock()
				s.errs = append(s.errs, err)
				s.mu.Unlock()
			}
		}
	}()
	return s
}

func inboxExtOfPath(p string) string { return strings.TrimPrefix(filepath.Ext(p), ".") }

func (s *adoptingStorer) Store(ctx context.Context, id int64, p string) error {
	sha := strings.TrimSuffix(filepath.Base(p), filepath.Ext(p))
	s.queue <- [2]string{p, sha}
	return nil
}

func (s *adoptingStorer) close() []error {
	close(s.queue)
	s.wg.Wait()
	return s.errs
}

// realEnv is a scratch library under dir with the adopting storer and the given inbox mark.
func realEnv(t *testing.T, dir string, minFree int64) (*env, *adoptingStorer) {
	e := &env{t: t, root: dir, state: filepath.Join(dir, "state"), cdir: filepath.Join(dir, "cache")}
	var err error
	e.cat, err = catalog.Open(filepath.Join(e.state, "catalog", "okphotos.db"), nil)
	if err != nil {
		t.Fatal(err)
	}
	t.Cleanup(e.close)
	e.cache, err = cache.Open(cache.Config{Dir: e.cdir, Caps: map[cache.Kind]int64{cache.Originals: 4 * cache.GB, cache.Embedded: 2 * cache.GB}})
	if err != nil {
		t.Fatal(err)
	}
	st := newAdoptingStorer(e.cache)
	workers, _ := strconv.Atoi(os.Getenv("OKPHOTOS_INGEST_WORKERS"))
	e.in, err = New(Config{Catalog: e.cat, Cache: e.cache, StateDir: e.state, Ctl: ctlPath(t), Storer: st, InboxMinFree: minFree, Workers: workers})
	if err != nil {
		t.Fatal(err)
	}
	return e, st
}

type logProgress struct {
	t    *testing.T
	last time.Time
}

func (p *logProgress) ID() string     { return "test" }
func (p *logProgress) SetUnit(string) {}
func (p *logProgress) Progress(done, total int64, _ string) {
	if time.Since(p.last) > 10*time.Second {
		p.last = time.Now()
		p.t.Logf("  %d / %d files", done, total) // no file names: private photos
	}
}
func (p *logProgress) Infof(f string, a ...any) {}
func (p *logProgress) Warnf(f string, a ...any) {}

// TestSamplesImport imports the local sample set (docs/SAMPLES.md) and checks it against the
// manifest: identity, damage, stacks, previews. It also reports throughput.
func TestSamplesImport(t *testing.T) {
	set := samples.Open(t)
	dir := scratchDir(t, 10e9)
	free, _ := cache.FreeBytes(dir)
	e, st := realEnv(t, dir, free-4e9)
	src := filepath.Join(set.Dir, "set")
	ctx := context.Background()

	t0 := time.Now()
	s, err := e.in.Scan(ctx, ScanRequest{Source: src, DestFolder: "Samples", Hash: HashNever}, nil)
	if err != nil {
		t.Fatal(err)
	}
	scanTime := time.Since(t0)
	var exclude []string
	var bytes int64
	for _, it := range s.Items() {
		if strings.HasSuffix(it.Name, ".libraw.json") {
			exclude = append(exclude, it.Rel)
		} else if it.Import {
			bytes += it.Size
		}
	}
	id, err := e.in.Prepare(ctx, s, exclude)
	if err != nil {
		t.Fatal(err)
	}
	t1 := time.Now()
	res, err := e.in.Run(ctx, id, &logProgress{t: t})
	if err != nil {
		t.Fatal(err)
	}
	runTime := time.Since(t1)
	if errs := st.close(); len(errs) > 0 {
		t.Fatalf("store stand-in: %v", errs)
	}
	t.Logf("scan %s; import of %d files, %.2f GB in %s: %.1f files/s, %.0f MB/s", scanTime.Round(time.Millisecond),
		res.Imported, float64(bytes)/1e9, runTime.Round(time.Millisecond), float64(res.Imported)/runTime.Seconds(),
		float64(bytes)/1e6/runTime.Seconds())

	bySHA := map[string]catalog.Asset{}
	for _, a := range e.assets() {
		bySHA[a.SHA()] = a
	}
	nDamaged := map[string]int{}
	for _, d := range res.Damaged {
		nDamaged[d.Damaged]++
	}
	stacks := 0
	for _, sm := range set.Manifest.Samples {
		if !strings.HasPrefix(sm.File, "set/") {
			continue
		}
		if sm.Damaged == DamagedEmpty {
			continue
		}
		a, ok := bySHA[sm.SHA256]
		if !ok {
			t.Errorf("%s: not imported", sm.ID)
			continue
		}
		if a.Damaged != (sm.Damaged == DamagedTruncated) {
			t.Errorf("%s: damaged %v, manifest %q", sm.ID, a.Damaged, sm.Damaged)
		}
		if sm.Model != "" && a.Model != sm.Model {
			t.Errorf("%s: model %q, manifest %q", sm.ID, a.Model, sm.Model)
		}
		if !e.cache.Contains(cache.Thumbs, cache.Key{SHA: a.SHA()}) || !e.cache.Contains(cache.Previews, cache.Key{SHA: a.SHA()}) {
			t.Errorf("%s: no thumbnail or preview", sm.ID) // TIFF scans included (WP-A8b)
		}
		if sm.Kind == "tiff" && (a.EmbeddedWidth != 0 || a.DevelopReason != "tiff") {
			t.Errorf("%s: embedded %dx%d develop %q", sm.ID, a.EmbeddedWidth, a.EmbeddedHeight, a.DevelopReason)
		}
		if sm.Kind == "raw" && sm.Damaged == "" && (a.EmbeddedWidth == 0 || a.DevelopReason != "") {
			t.Errorf("%s: embedded %dx%d develop %q", sm.ID, a.EmbeddedWidth, a.EmbeddedHeight, a.DevelopReason)
		}
		if a.StackID != 0 && a.StackTop {
			stacks++
		}
	}
	var wantEmpty, wantTrunc, wantPairs int
	for _, sm := range set.Manifest.Samples {
		if !strings.HasPrefix(sm.File, "set/") {
			continue
		}
		switch {
		case sm.Damaged == DamagedEmpty:
			wantEmpty++
		case sm.Damaged == DamagedTruncated:
			wantTrunc++
		}
		if sm.Pair != "" && sm.Kind == "raw" {
			wantPairs++
		}
	}
	if nDamaged[DamagedEmpty] != wantEmpty || nDamaged[DamagedTruncated] != wantTrunc || stacks != wantPairs {
		t.Errorf("damaged %v (want %d empty, %d truncated), stacks %d (want %d)", nDamaged, wantEmpty, wantTrunc, stacks, wantPairs)
	}
}

// TestSamplesRenditionTiming measures the rendition path on the embedded JPEG of one file per
// body, on one thread: the core's scaled decode, the remaining area resize, orientation and
// thumbnail resize, and the C encodes (what the import does), beside the image/jpeg path it
// replaced (full-size Go decode and resize; the fallback today) and the Go encoders.
func TestSamplesRenditionTiming(t *testing.T) {
	set := samples.Open(t)
	c := ctl{path: ctlPath(t), timeout: time.Minute}
	tmp := t.TempDir()
	med := func(ds []time.Duration) time.Duration {
		sort.Slice(ds, func(i, j int) bool { return ds[i] < ds[j] })
		return ds[len(ds)/2].Round(100 * time.Microsecond)
	}
	for _, body := range []string{"q2", "a7c2", "a7m4", "rx100m7"} {
		ss := set.Select(samples.Body(body), samples.Intact())
		if len(ss) == 0 {
			continue
		}
		out := filepath.Join(tmp, body+".jpg")
		fd, err := c.decodeFirst(context.Background(), ss[0].Path, out)
		if err != nil || fd.preview == "" {
			t.Fatalf("%s: %v %+v", body, err, fd.problem)
		}
		b, _ := os.ReadFile(out)
		info, err := imaging.ReadJPEGInfo(b)
		if err != nil {
			t.Fatalf("%s: %v", body, err)
		}
		scale := decodeScale(info.Width, info.Height, PreviewSize)
		pw, ph := fitSize(info.Width, info.Height, PreviewSize)
		var times [9][]time.Duration
		for i := 0; i < 5; i++ {
			t0 := time.Now()
			dec, err := imaging.DecodeJPEG(b, scale)
			if err != nil {
				t.Fatal(err)
			}
			t1 := time.Now()
			prev := dec
			if pw != dec.Rect.Dx() || ph != dec.Rect.Dy() {
				prev = resizeRGBAExtent(dec, float64(info.Width)/float64(scale), float64(info.Height)/float64(scale), pw, ph)
			}
			prev = orient(prev, fd.meta.Orientation)
			tw, th := fitSize(prev.Rect.Dx(), prev.Rect.Dy(), ThumbSize)
			thumb := resizeRGBA(prev, tw, th)
			t2 := time.Now()
			EncodeC(prev, previewQuality)
			EncodeC(thumb, thumbQuality)
			t3 := time.Now()
			EncodeGo(prev, previewQuality)
			EncodeGo(thumb, thumbQuality)
			t4 := time.Now()
			img, err := decodeJPEG(strings.NewReader(string(b)))
			if err != nil {
				t.Fatal(err)
			}
			t5 := time.Now()
			old := orient(toRGBA(img, pw, ph), fd.meta.Orientation)
			resizeRGBA(old, tw, th)
			t6 := time.Now()
			if _, err := renditionsOfJPEG(b, fd.meta.Orientation, nil, false); err != nil {
				t.Fatal(err)
			}
			t7 := time.Now()
			if _, err := renditionsOfJPEG(b, fd.meta.Orientation, nil, true); err != nil {
				t.Fatal(err)
			}
			t8 := time.Now()
			for k, d := range []time.Duration{t1.Sub(t0), t2.Sub(t1), t3.Sub(t2), t4.Sub(t3), t5.Sub(t4), t6.Sub(t5), t7.Sub(t6), t8.Sub(t7)} {
				times[k] = append(times[k], d)
			}
		}
		t.Logf("%-8s embedded %dx%d (%.1f MB): core decode at 1/%d %s, resize + orient %s, encode C %s / Go %s; whole rendition %s. image/jpeg path: decode %s, resize + orient %s, whole rendition %s",
			body, info.Width, info.Height, float64(len(b))/1e6, scale, med(times[0]), med(times[1]), med(times[2]), med(times[3]),
			med(times[6]), med(times[4]), med(times[5]), med(times[7]))
	}
}

// ---- the sample drive (make test-import-drive) -------------------------------------------

// driveFolder is a candidate folder of the drive slice; only aggregate figures are logged.
type driveFolder struct {
	path    string
	files   int
	empties int
	bytes   int64
	raws    int
}

func surveyFolder(t *testing.T, p string) driveFolder {
	d := driveFolder{path: p}
	err := filepath.WalkDir(p, func(q string, de os.DirEntry, err error) error {
		if err != nil {
			return err
		}
		if de.IsDir() && q != p && ignoredName(de.Name()) {
			return filepath.SkipDir
		}
		if !de.Type().IsRegular() || ignoredName(de.Name()) {
			return nil
		}
		info, err := de.Info()
		if err != nil {
			return err
		}
		d.files++
		d.bytes += info.Size()
		if FormatOf(de.Name()) == FormatRAW {
			d.raws++
			if info.Size() == 0 {
				d.empties++
			}
		}
		return nil
	})
	if err != nil {
		t.Fatal(err)
	}
	return d
}

func subdirs(t *testing.T, p string) []string {
	ents, err := os.ReadDir(p)
	if err != nil {
		t.Fatal(err)
	}
	var out []string
	for _, e := range ents {
		if e.IsDir() && !ignoredName(e.Name()) {
			out = append(out, filepath.Join(p, e.Name()))
		}
	}
	return out
}

// TestImportDriveSlice imports the PLAN 10 slice of the owner's sample drive: the damaged-file
// folder, a full Q2 shoot folder, and one folder per Sony body (A7C II, RX100 VII, A7 IV film
// scans), each as its own import, into a scratch library on the SSD. The drive must be mounted
// read-only (checked before and after) and its listing must be unchanged afterwards.
func TestImportDriveSlice(t *testing.T) {
	drive := os.Getenv("OKPHOTOS_DRIVE")
	if drive == "" {
		t.Skip("set OKPHOTOS_DRIVE (make test-import-drive)")
	}
	if _, err := mountcheck.Require(drive, ""); err != nil {
		t.Fatalf("REFUSED: %v (PLAN 10.1 rule 2: the drive must be mounted read-only)", err)
	}
	pick := func(top string, better func(a, b driveFolder) bool, ok func(driveFolder) bool) driveFolder {
		var best *driveFolder
		for _, p := range subdirs(t, filepath.Join(drive, top)) {
			d := surveyFolder(t, p)
			if !ok(d) {
				continue
			}
			if best == nil || better(d, *best) {
				best = &d
			}
		}
		if best == nil {
			t.Fatalf("no suitable folder under the drive's %s/", top)
		}
		return *best
	}
	damaged := pick("Q2", func(a, b driveFolder) bool { return a.empties > b.empties }, func(d driveFolder) bool { return d.empties > 0 })
	smallest := func(a, b driveFolder) bool { return a.bytes < b.bytes }
	// a numbered shoot folder (<NNNN>-<slug>, PLAN 10.1), not a subject folder
	shoot := func(d driveFolder) bool { b := filepath.Base(d.path); return b[0] >= '0' && b[0] <= '9' }
	q2 := pick("Q2", smallest, func(d driveFolder) bool { return shoot(d) && d.raws > 0 && d.empties == 0 && d.path != damaged.path })
	slice := []struct {
		label string
		dest  string
		f     driveFolder
	}{
		{"damaged", "Q2", damaged},
		{"q2", "Q2", q2},
		{"a7c2", "A7C2", pick("A7C2", smallest, func(d driveFolder) bool { return d.raws > 0 })},
		{"rx100", "RX100", pick("RX100", smallest, func(d driveFolder) bool { return d.raws > 0 })},
		{"a7m4", "Film", pick("Film", smallest, func(d driveFolder) bool { return d.raws > 0 })},
	}
	var total int64
	for _, s := range slice {
		total += s.f.bytes
	}
	// The inbox is drained as it fills, so the slice never needs its own size on the SSD. The
	// high-water mark leaves the inbox 16 GB, of which the cache's growth takes up to about 7 GB
	// (4 GB of originals, 2 GB of embedded JPEGs, previews and thumbnails).
	dir := scratchDir(t, 30e9)
	free, err := cache.FreeBytes(dir)
	if err != nil {
		t.Fatal(err)
	}
	e, st := realEnv(t, dir, free-16e9)
	ctx := context.Background()
	listing := map[string]treeState{}
	for _, s := range slice {
		listing[s.f.path] = listTree(t, s.f.path)
	}
	t.Logf("slice: %d folders, %.1f GB; scratch library on a file system with %.0f GB free", len(slice), float64(total)/1e9, float64(free)/1e9)

	var allBytes int64
	var allFiles int
	start := time.Now()
	for _, s := range slice {
		t0 := time.Now()
		sc, err := e.in.Scan(ctx, ScanRequest{Source: s.f.path, DestFolder: s.dest + "/" + filepath.Base(s.f.path)}, nil)
		if err != nil {
			t.Fatal(err)
		}
		sum := sc.Snapshot().Summary()
		scanTime := time.Since(t0)
		id, err := e.in.Prepare(ctx, sc, nil)
		if err != nil {
			t.Fatal(err)
		}
		t1 := time.Now()
		res, err := e.in.Run(ctx, id, &logProgress{t: t})
		if err != nil {
			t.Fatal(err)
		}
		el := time.Since(t1)
		allBytes += sum.Bytes.ToImport
		allFiles += res.Imported
		t.Logf("%-8s %4d files %5.1f GB: scan %s (new %d dup %d damaged %d collision %d); import %s: %d imported, %d dup, %d damaged, %d failed; %.1f files/s, %.0f MB/s",
			s.label, sum.Counts.Total, float64(s.f.bytes)/1e9, scanTime.Round(time.Millisecond), sum.Counts.New,
			sum.Counts.Duplicate, sum.Counts.Damaged, sum.Counts.Collision, el.Round(time.Second), res.Imported,
			res.Duplicates, len(res.Damaged), len(res.Failed), float64(res.Imported)/el.Seconds(),
			float64(sum.Bytes.ToImport)/1e6/el.Seconds())
		if len(res.Failed) != 0 {
			t.Errorf("%s: %d failed: %v", s.label, len(res.Failed), failedCodes(res.Failed))
		}
		if s.label != "damaged" {
			continue
		}
		// PLAN 10.1: 121 files flagged (empty and truncated), the 119 intact "-2" twins imported.
		files, err := e.in.Files(ctx, id)
		if err != nil {
			t.Fatal(err)
		}
		byRel := map[string]FileState{}
		for _, f := range files {
			byRel[f.Rel] = f
		}
		flagged, empty, trunc, twins := 0, 0, 0, 0
		for _, f := range files {
			if f.Damaged == "" {
				continue
			}
			flagged++
			if f.Damaged == DamagedEmpty {
				empty++
				if f.AssetID != 0 {
					t.Errorf("an empty file was imported")
				}
			} else {
				trunc++
				if f.AssetID == 0 || !e.assetDetail(f.AssetID).Damaged {
					t.Errorf("a truncated file was not imported as damaged (state %s)", f.State)
				}
			}
			// the intact twin "<name>-2.<ext>" beside it (three photos of the drive have none,
			// or a twin that is damaged too: PLAN 10.1)
			base, ext := splitExt(f.Rel)
			if tw, ok := byRel[base+"-2"+ext]; ok && tw.Damaged == "" {
				if tw.AssetID == 0 || (tw.State != stateStored && tw.State != stateInserted) {
					t.Errorf("an intact twin was not imported (state %s)", tw.State)
				} else if a := e.assetDetail(tw.AssetID).Asset; a.Damaged {
					t.Errorf("an intact twin is flagged damaged")
				} else {
					twins++
				}
			}
		}
		t.Logf("damaged folder: %d flagged (%d empty, %d truncated), %d intact twins imported", flagged, empty, trunc, twins)
		if flagged != 121 || twins != 119 || len(res.Damaged) != 121 {
			t.Errorf("damaged folder: %d flagged and %d twins imported; PLAN 10.1 wants 121 and 119", flagged, twins)
		}
		// a second import of the same folder adds nothing
		sc2, err := e.in.Scan(ctx, ScanRequest{Source: s.f.path, DestFolder: s.dest + "/" + filepath.Base(s.f.path)}, nil)
		if err != nil {
			t.Fatal(err)
		}
		if c := sc2.Snapshot().Summary().Counts; c.New != 0 || c.Collision != 0 {
			t.Errorf("second scan of the damaged folder: %+v", c)
		}
	}
	el := time.Since(start)
	t.Logf("slice total: %d files, %.1f GB in %s: %.1f files/s, %.0f MB/s", allFiles, float64(allBytes)/1e9,
		el.Round(time.Second), float64(allFiles)/el.Seconds(), float64(allBytes)/1e6/el.Seconds())
	if errs := st.close(); len(errs) > 0 {
		t.Errorf("store stand-in: %d errors, first: %v", len(errs), errs[0])
	}
	if _, err := mountcheck.Require(drive, ""); err != nil {
		t.Fatalf("after the import: %v", err)
	}
	for _, s := range slice {
		if d := listing[s.f.path].diff(listTree(t, s.f.path)); len(d) > 0 {
			t.Errorf("%s: the drive changed in %d places", s.label, len(d))
		}
	}
}

func failedCodes(fs []Failure) map[string]int {
	m := map[string]int{}
	for _, f := range fs {
		m[f.Error]++
	}
	return m
}

// listTree lists names, modes, sizes and mtimes below p (no content: hashing the slice twice
// would read 80 GB more; the import hashed every file while copying).
func listTree(t *testing.T, p string) treeState {
	out := treeState{}
	err := filepath.WalkDir(p, func(q string, de os.DirEntry, err error) error {
		if err != nil {
			return err
		}
		info, err := de.Info()
		if err != nil {
			return err
		}
		out[q] = fmt.Sprintf("%v %d %d", info.Mode(), info.Size(), info.ModTime().UnixNano())
		return nil
	})
	if err != nil {
		t.Fatal(err)
	}
	return out
}
