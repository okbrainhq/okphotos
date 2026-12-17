package exportcheck

// Sample tests of okp_export (WP-A8b, docs/SAMPLES.md), run by `make test-samples`:
//
//   - TestSamplesExport: every intact RAW of the set, with its default params, exported at full
//     resolution to JPEG (the API's defaults: quality 90, 4:2:0, sharpening "screen") and to
//     16-bit TIFF: the files decode, have the developed size, carry an sRGB ICC profile and EXIF
//     that agrees with the source's metadata (make, model, capture time, ISO; orientation 1, the
//     output's dimensions), and the JPEG and the TIFF show the same picture. Time and peak memory
//     (maximum resident set of the okphotoctl process, the mapped RAW file included) are
//     reported per body; the memory is bounded (exportRSSLimit). The truncated files fail with
//     "truncated".
//   - TestSamplesExportScans: the two TIFF film scans (Deflate, predictor 2, an sRGB profile):
//     the full-size export without sharpening reproduces the scan's pixels exactly (decoded here
//     independently with Go's compress/zlib), and the 2048 px preview import makes is close to
//     a box reduction of them.
//
// Nothing derived from a sample is written outside t.TempDir() or printed except sample ids
// and numbers (PLAN 10.1).

import (
	"bytes"
	"encoding/json"
	"fmt"
	"image/jpeg"
	"math"
	"os"
	"os/exec"
	"path/filepath"
	"sort"
	"strings"
	"syscall"
	"testing"
	"time"

	"okphotos/core/tests/helpers/filecheck"
	"okphotos/core/tests/helpers/samples"
)

// exportRSSLimit bounds the peak resident memory of one full-resolution export process: the
// tile cache of the export's base (a few rows of 256 x 256 float tiles), the render strip and
// windows, the JPEG encoder's symbol buffer, the mapped RAW file. A 47 MP float image alone
// would be 535 MiB.
const exportRSSLimit = 700 << 20

type srcMeta struct {
	Make, Model *string
	CapturedAt  *string  `json:"captured_at"`
	ISO         *float64 `json:"iso"`
	Width       int
	Height      int
}

// runMeasured runs okphotoctl and returns the wall time and the child's peak RSS. On Linux the
// child's ru_maxrss starts from this process's own high-water mark (exec records the RSS of the
// memory it replaces, which after Go's vfork-style spawn is ours), so it means something only
// while this process is small: TestSamplesExport measures every file before decoding any.
func runMeasured(t *testing.T, args ...string) (time.Duration, int64, error) {
	t.Helper()
	cmd := exec.Command(ctl(t), args...)
	var stderr bytes.Buffer
	cmd.Stderr = &stderr
	t0 := time.Now()
	err := cmd.Run()
	d := time.Since(t0)
	var rss int64
	if ru, ok := cmd.ProcessState.SysUsage().(*syscall.Rusage); ok {
		rss = ru.Maxrss * 1024 // kilobytes on Linux
	}
	if err != nil {
		if ee, ok := err.(*exec.ExitError); ok && ee.ExitCode() < 0 {
			t.Fatalf("okphotoctl %s died: %v", args[0], err)
		}
		return d, rss, &ctlError{Name: strings.TrimSpace(stderr.String())}
	}
	return d, rss, nil
}

// developedSize asks okphotoctl render for the developed size at scale 1 of params, rendering
// only a tiny view.
func developedSize(t *testing.T, path, params, dir string) (int, int) {
	out := mustRun(t, "render", path, "--scale", "1", "--params", params, "--view", "0,0,0.001,0.001", "--out", filepath.Join(dir, "probe.ppm"))
	var r struct {
		W int `json:"developed_width"`
		H int `json:"developed_height"`
	}
	if err := json.Unmarshal(out, &r); err != nil {
		t.Fatal(err)
	}
	return r.W, r.H
}

func TestSamplesExport(t *testing.T) {
	set := samples.Open(t)
	ctl(t)
	dir := t.TempDir()
	type stat struct {
		n        int
		ms, rss  []float64
		jpegBPP  float64
		diffMean float64
	}
	stats := map[string]*stat{}
	raws := set.Select(samples.Kind("raw"), samples.Intact())
	if len(raws) == 0 {
		t.Fatal("no intact RAW samples")
	}
	// Pass 1: export every file to JPEG, measuring time and memory while this process is small.
	type done struct {
		jpeg, params string
		d            time.Duration
		rss          int64
	}
	outs := make([]done, len(raws))
	for i, s := range raws {
		params := string(mustRun(t, "params", "default", s.Path))
		pfile := filepath.Join(dir, fmt.Sprintf("params-%d.json", i))
		os.WriteFile(pfile, []byte(params), 0o600)
		jp := filepath.Join(dir, fmt.Sprintf("out-%d.jpg", i))
		d, rss, err := runMeasured(t, "export", s.Path, "--params", "@"+pfile, "--quality", "90", "--subsampling", "420", "--out", jp)
		if err != nil {
			t.Errorf("%s: jpeg export: %v", s.ID, err)
			continue
		}
		outs[i] = done{jp, pfile, d, rss}
	}
	if hwm := selfHWM(); hwm > 0 {
		t.Logf("this test process peaked at %d MiB before the files were checked (a floor of every measurement)", hwm>>20)
	}
	// Pass 2: check the files, and export each to 16-bit TIFF.
	for i, s := range raws {
		if outs[i].jpeg == "" {
			continue
		}
		pfile, jp, d, rss := outs[i].params, outs[i].jpeg, outs[i].d, outs[i].rss
		var m srcMeta
		json.Unmarshal(mustRun(t, "meta", s.Path), &m)
		w, h := developedSize(t, s.Path, "@"+pfile, dir)
		st := stats[s.Body]
		if st == nil {
			st = &stat{}
			stats[s.Body] = st
		}
		st.n++
		st.ms = append(st.ms, float64(d.Milliseconds()))
		st.rss = append(st.rss, float64(rss)/(1<<20))
		if rss > exportRSSLimit {
			t.Errorf("%s: export peak memory %d MiB, limit %d MiB", s.ID, rss>>20, exportRSSLimit>>20)
		}
		b := readFile(t, jp)
		os.Remove(jp)
		st.jpegBPP += float64(len(b)*8) / float64(w*h)
		img, err := jpeg.Decode(bytes.NewReader(b))
		if err != nil || img.Bounds().Dx() != w || img.Bounds().Dy() != h {
			t.Errorf("%s: jpeg %v, size %v, developed %dx%d", s.ID, err, img.Bounds(), w, h)
			continue
		}
		exif, icc, _, _, err := filecheck.JPEGSegments(b)
		if err != nil || exif == nil || icc == nil {
			t.Errorf("%s: jpeg segments: exif %d, icc %d bytes, %v", s.ID, len(exif), len(icc), err)
			continue
		}
		checkICC(t, s.ID, icc)
		checkSampleExif(t, s.ID+" jpeg", exif, m, w, h)

		tp := filepath.Join(dir, "out.tif")
		if _, _, err := runMeasured(t, "export", s.Path, "--params", "@"+pfile, "--format", "tiff16", "--out", tp); err != nil {
			t.Errorf("%s: tiff16 export: %v", s.ID, err)
			continue
		}
		tb := readFile(t, tp)
		os.Remove(tp)
		im, err := filecheck.DecodeTIFF(tb)
		if err != nil || im.Width != w || im.Height != h || im.Bits != 16 || im.ICC == nil {
			t.Errorf("%s: tiff16 %v", s.ID, err)
			continue
		}
		checkICC(t, s.ID+" tiff", im.ICC)
		checkSampleExif(t, s.ID+" tiff", tb, m, w, h)
		// The same picture: 8 x 8 block means of the 16-bit TIFF against the decoded JPEG.
		var sum, n float64
		rgb := rgbOf(img)
		for by := 0; by+8 <= h; by += 8 {
			for bx := 0; bx+8 <= w; bx += 8 {
				for c := 0; c < 3; c++ {
					var a, j float64
					for y := by; y < by+8; y++ {
						for x := bx; x < bx+8; x++ {
							a += float64(im.Pix[(y*w+x)*3+c]) / 257
							j += float64(rgb[(y*w+x)*3+c])
						}
					}
					sum += math.Abs(a-j) / 64
					n++
				}
			}
		}
		st.diffMean += sum / n
		if sum/n > 1.5 {
			t.Errorf("%s: jpeg and tiff16 differ by %.2f codes on average (8 x 8 means)", s.ID, sum/n)
		}
	}
	bodies := make([]string, 0, len(stats))
	for b := range stats {
		bodies = append(bodies, b)
	}
	sort.Strings(bodies)
	for _, b := range bodies {
		st := stats[b]
		sort.Float64s(st.ms)
		sort.Float64s(st.rss)
		t.Logf("%-8s %2d files: export to JPEG %4.0f-%4.0f ms (median %4.0f), peak RSS %3.0f-%3.0f MiB, %.2f bits/pixel, JPEG vs TIFF16 %.2f codes",
			b, st.n, st.ms[0], st.ms[len(st.ms)-1], st.ms[len(st.ms)/2], st.rss[0], st.rss[len(st.rss)-1],
			st.jpegBPP/float64(st.n), st.diffMean/float64(st.n))
	}

	// Damaged files: a clean error, never a crash.
	for _, s := range set.Select(samples.Kind("raw"), samples.Damaged()) {
		_, err := run(t, "export", s.Path, "--out", filepath.Join(dir, "damaged.jpg"))
		var ce *ctlError
		if err == nil || !asCtl(err, &ce) || (s.Damaged == "truncated" && ce.Name != "truncated") {
			t.Errorf("%s: %v", s.ID, err)
		}
	}
}

// selfHWM is this process's peak resident memory (VmHWM), 0 when unknown.
func selfHWM() int64 {
	b, err := os.ReadFile("/proc/self/status")
	if err != nil {
		return 0
	}
	for _, l := range strings.Split(string(b), "\n") {
		var kb int64
		if n, _ := fmt.Sscanf(l, "VmHWM: %d kB", &kb); n == 1 {
			return kb << 10
		}
	}
	return 0
}

func asCtl(err error, out **ctlError) bool {
	ce, ok := err.(*ctlError)
	*out = ce
	return ok
}

func checkSampleExif(t *testing.T, what string, b []byte, m srcMeta, w, h int) {
	t.Helper()
	d, err := filecheck.ParseDir(b)
	if err != nil || d.Exif == nil {
		t.Errorf("%s: exif %v", what, err)
		return
	}
	str := func(ifd filecheck.IFD, tag uint16) string {
		if e, ok := ifd[tag]; ok {
			return d.String(e)
		}
		return ""
	}
	if m.Make != nil && str(d.IFD0, 0x010F) != *m.Make || m.Model != nil && str(d.IFD0, 0x0110) != *m.Model {
		t.Errorf("%s: make / model %q %q", what, str(d.IFD0, 0x010F), str(d.IFD0, 0x0110))
	}
	if m.CapturedAt != nil && strings.ReplaceAll(strings.Replace(*m.CapturedAt, "T", " ", 1), "-", ":") != str(d.Exif, 0x9003) {
		t.Errorf("%s: DateTimeOriginal %q, source %q", what, str(d.Exif, 0x9003), *m.CapturedAt)
	}
	if e, ok := d.Exif[0x8827]; m.ISO != nil && (!ok || float64(d.Uint(e, 0)) != *m.ISO) {
		t.Errorf("%s: ISO", what)
	}
	if e, ok := d.IFD0[0x0112]; !ok || d.Uint(e, 0) != 1 {
		t.Errorf("%s: orientation not 1", what)
	}
	if int(d.Uint(d.Exif[0xA002], 0)) != w || int(d.Uint(d.Exif[0xA003], 0)) != h {
		t.Errorf("%s: PixelX/YDimension", what)
	}
	if _, ok := d.Exif[0x927C]; ok {
		t.Errorf("%s: MakerNote kept", what)
	}
	if d.ChainLen != 1 {
		t.Errorf("%s: %d IFDs in the chain (a thumbnail?)", what, d.ChainLen)
	}
}

func TestSamplesExportScans(t *testing.T) {
	set := samples.Open(t)
	ctl(t)
	dir := t.TempDir()
	scans := set.Select(samples.Kind("tiff"))
	if len(scans) == 0 {
		t.Fatal("no TIFF scans in the set")
	}
	for _, s := range scans {
		src, err := filecheck.DecodeTIFF(readFile(t, s.Path))
		if err != nil || src.SPP != 3 || src.Bits != 8 {
			t.Fatalf("%s: Go's reading of the scan: %v", s.ID, err)
		}
		full := filepath.Join(dir, "full.tif")
		d, _, err := runMeasured(t, "export", s.Path, "--format", "tiff8", "--no-sharpen", "--out", full)
		if err != nil {
			t.Fatalf("%s: %v", s.ID, err)
		}
		im, err := filecheck.DecodeTIFF(readFile(t, full))
		if err != nil || im.Width != src.Width || im.Height != src.Height {
			t.Fatalf("%s: %v", s.ID, err)
		}
		for i := range im.Pix {
			if im.Pix[i] != src.Pix[i] {
				t.Fatalf("%s: sample %d = %d, scan %d", s.ID, i, im.Pix[i], src.Pix[i])
			}
		}
		// The preview of import (internal/ingest: okphotoctl export, 2048 px, no sharpening).
		pv := filepath.Join(dir, "preview.jpg")
		dp, _, err := runMeasured(t, "export", s.Path, "--max-width", "2048", "--max-height", "2048", "--no-sharpen", "--metadata", "none", "--out", pv)
		if err != nil {
			t.Fatalf("%s: preview: %v", s.ID, err)
		}
		img, err := jpeg.Decode(bytes.NewReader(readFile(t, pv)))
		if err != nil || max(img.Bounds().Dx(), img.Bounds().Dy()) != 2048 {
			t.Fatalf("%s: preview %v %v", s.ID, err, img.Bounds())
		}
		pw, ph := img.Bounds().Dx(), img.Bounds().Dy()
		rgb := rgbOf(img)
		var sum, n float64
		for y := 0; y < ph; y += 4 {
			for x := 0; x < pw; x += 4 {
				// the scan's pixels under this preview pixel, averaged (in encoded values)
				x0, x1 := x*src.Width/pw, (x+1)*src.Width/pw
				y0, y1 := y*src.Height/ph, (y+1)*src.Height/ph
				for c := 0; c < 3; c++ {
					var a, k float64
					for yy := y0; yy < max(y1, y0+1); yy++ {
						for xx := x0; xx < max(x1, x0+1); xx++ {
							a += float64(src.Pix[(yy*src.Width+xx)*3+c])
							k++
						}
					}
					sum += math.Abs(a/k - float64(rgb[(y*pw+x)*3+c]))
					n++
				}
			}
		}
		if sum/n > 6 { /* film grain: Lanczos in linear light against a box in encoded values */
			t.Errorf("%s: preview differs from the scan by %.2f codes on average", s.ID, sum/n)
		}
		t.Logf("%s: %dx%d scan exported exactly in %d ms; 2048 px preview in %d ms, %.2f codes from a box reduction",
			s.ID, src.Width, src.Height, d.Milliseconds(), dp.Milliseconds(), sum/n)
	}
}
