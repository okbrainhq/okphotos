package main

import (
	"image"
	"image/jpeg"
	"io"
	"math"
	"net/http"
	"os"
	"path/filepath"
	"testing"
	"time"

	"okphotos/internal/samples"
)

// TestSamplesRenderedPreviews imports the RX100 VII samples through the daemon (PLAN row B5:
// their embedded JPEG is only 1616 x 1080): with WP-A4's bases the stored preview is rendered from
// the raw data at the preview size (2048 px), upright, and looks like the camera's JPEG. A
// truncated RX100 VII file is still imported, flagged damaged, with the embedded JPEG's preview
// (it is not developable, so nothing is rendered). It logs the import's cost per photo.
func TestSamplesRenderedPreviews(t *testing.T) {
	set := samples.Open(t)
	if !realBases() {
		t.Skip("the core does not build real bases")
	}
	if findCtl() == "" {
		t.Skip("okphotoctl not found")
	}
	isolateHome(t)
	rx := set.Select(samples.Body("rx100m7"), samples.Kind("raw"), samples.Intact())
	if len(rx) == 0 {
		t.Skip("no RX100 VII samples in the set")
	}
	dir, roots := scratch(t)
	src := filepath.Join(dir, "src", "rx")
	os.MkdirAll(src, 0o700)
	for i, s := range rx {
		b, err := os.ReadFile(s.Path)
		if err != nil {
			t.Fatal(err)
		}
		if err := os.WriteFile(filepath.Join(src, filepath.Base(s.Path)), b, 0o600); err != nil {
			t.Fatal(err)
		}
		if i == 0 { // a truncated copy of the first one
			if err := os.WriteFile(filepath.Join(src, "TRUNC.ARW"), b[:len(b)*6/10], 0o600); err != nil {
				t.Fatal(err)
			}
		}
	}

	d := startInProcess(t, dir, roots)
	d.setRoots()
	sc := d.scan(filepath.Join(dir, "src"), "RX")
	t0 := time.Now()
	imp := d.ok(202, "POST", "/api/import", map[string]any{"scan_id": sc})
	j := d.waitJob(imp["job_id"].(string))
	el := time.Since(t0)
	if j["state"] != "done" {
		t.Fatalf("import: %v", j)
	}
	n := len(rx) + 1
	t.Logf("import of %d RX100 VII files through the daemon: %s, %.0f ms per photo (copy, hash, decode, render, catalogue)",
		n, el.Round(time.Millisecond), float64(el.Milliseconds())/float64(n))

	list := d.ok(200, "GET", "/api/assets?recursive=1&limit=500", nil)["items"].([]any)
	if len(list) != n {
		t.Fatalf("%d assets, want %d", len(list), n)
	}
	for _, x := range list {
		a := x.(map[string]any)
		name, sha := a["name"].(string), a["sha"].(string)
		prev := d.image("/img/preview/" + sha + "/0")
		emb := d.image("/img/embedded/" + sha)
		pw, ph := prev.Bounds().Dx(), prev.Bounds().Dy()
		if name == "TRUNC.ARW" {
			if a["damaged"] != "truncated" || pw != emb.Bounds().Dx() || ph != emb.Bounds().Dy() {
				t.Errorf("truncated file: damaged %v, preview %dx%d, embedded %v", a["damaged"], pw, ph, emb.Bounds())
			}
			continue
		}
		if a["damaged"] != nil || pw != 2048 || ph < 1300 || ph > 1400 {
			t.Errorf("%s: damaged %v, preview %dx%d, want 2048 wide", name, a["damaged"], pw, ph)
			continue
		}
		if o := a["orientation"].(float64); o != 1 {
			t.Logf("%s: orientation %v (the comparison below assumes 1)", name, o)
			continue
		}
		up, flipped := likeness(prev, emb, false), likeness(prev, emb, true)
		if up < 0.6 || up < flipped+0.3 {
			t.Errorf("%s: the rendered preview does not look like the camera JPEG: correlation %.2f (%.2f turned 180°)", name, up, flipped)
		}
	}
}

// image GETs a JPEG endpoint and decodes it.
func (d *testDaemon) image(path string) image.Image {
	d.t.Helper()
	res, err := http.Get(d.url + path)
	if err != nil {
		d.t.Fatal(err)
	}
	defer res.Body.Close()
	if res.StatusCode != 200 {
		b, _ := io.ReadAll(res.Body)
		d.t.Fatalf("GET %s: %d %s", path, res.StatusCode, b)
	}
	img, err := jpeg.Decode(res.Body)
	if err != nil {
		d.t.Fatalf("GET %s: %v", path, err)
	}
	return img
}

// likeness is the correlation of the luminance of a and b, both reduced to a 48 x 32 grid; with
// turned, b is compared turned by 180 degrees.
func likeness(a, b image.Image, turned bool) float64 {
	const gw, gh = 48, 32
	grid := func(img image.Image, turn bool) []float64 {
		out := make([]float64, gw*gh)
		cnt := make([]float64, gw*gh)
		r := img.Bounds()
		for y := r.Min.Y; y < r.Max.Y; y += 2 {
			for x := r.Min.X; x < r.Max.X; x += 2 {
				cr, cg, cb, _ := img.At(x, y).RGBA()
				gx, gy := (x-r.Min.X)*gw/r.Dx(), (y-r.Min.Y)*gh/r.Dy()
				if turn {
					gx, gy = gw-1-gx, gh-1-gy
				}
				out[gy*gw+gx] += 0.299*float64(cr) + 0.587*float64(cg) + 0.114*float64(cb)
				cnt[gy*gw+gx]++
			}
		}
		for i := range out {
			out[i] /= max(cnt[i], 1)
		}
		return out
	}
	ga, gb := grid(a, false), grid(b, turned)
	var ma, mb float64
	for i := range ga {
		ma += ga[i]
		mb += gb[i]
	}
	ma /= float64(len(ga))
	mb /= float64(len(gb))
	var sab, saa, sbb float64
	for i := range ga {
		sab += (ga[i] - ma) * (gb[i] - mb)
		saa += (ga[i] - ma) * (ga[i] - ma)
		sbb += (gb[i] - mb) * (gb[i] - mb)
	}
	return sab / math.Sqrt(saa*sbb+1e-12)
}
