package imaging

// Proxies of real files (WP-E3; docs/PIPELINE.md 20): build -> WriteProxy -> OpenProxy ->
// Build -> render gives the same bytes as the live base, for two files of every body at each
// proxy scale with the lens corrections on, and for the Q2 with them off. Reports the proxy
// size per body and the time to open a proxy and get its base (the page cache is warm: the
// file was just written). Nothing derived from the samples is printed except sample ids,
// sizes and times.

import (
	"bytes"
	"context"
	"crypto/sha256"
	"os"
	"path/filepath"
	"slices"
	"testing"
	"time"

	"okphotos/internal/samples"
)

var proxyTestParams = []string{
	`{"v":1}`,
	`{"v":1,"exposure":0.6,"contrast":25,"highlights":-50,"shadows":35,"wb":{"mode":"custom","temp":4300,"tint":12},` +
		`"vibrance":20,"crop":{"x":0.08,"y":0.1,"w":0.8,"h":0.75,"angle":-6},"rotate":90,"flip_h":true}`,
	`{"v":1,"profile":"leica_q2","look":"neutral","wb":{"mode":"daylight"},"hsl":{"h":[10,0,0,0,0,-10,0,0]}}`,
}

func renderBoth(t *testing.T, a, b *Base, p *Params, v View) bool {
	t.Helper()
	bg := context.Background()
	x := make([]byte, v.OutW*v.OutH*4)
	y := make([]byte, len(x))
	if err := a.Render(bg, p, v, RGBA8, x, v.OutW*4); err != nil {
		t.Fatalf("render live: %v", err)
	}
	if err := b.Render(bg, p, v, RGBA8, y, v.OutW*4); err != nil {
		t.Fatalf("render proxy: %v", err)
	}
	return bytes.Equal(x, y)
}

func TestSamplesProxyRoundTrip(t *testing.T) {
	set := samples.Open(t)
	bg := context.Background()
	c := newCtx(t)
	dir := t.TempDir()
	for _, body := range []string{"q2", "a7c2", "rx100m7", "a7m4"} {
		list := set.Select(samples.Kind("raw"), samples.Intact(), samples.Decodable(), samples.Body(body))
		if len(list) == 0 {
			t.Errorf("%s: no intact RAW sample", body)
			continue
		}
		for _, s := range list[:min(2, len(list))] {
			img, err := c.OpenPath(s.Path)
			if err != nil {
				t.Fatalf("%s: open: %v", s.ID, err)
			}
			raw, err := os.ReadFile(s.Path)
			if err != nil {
				t.Fatal(err)
			}
			sum := sha256.Sum256(raw)
			lenses := []uint32{7}
			if body == "q2" {
				lenses = append(lenses, 0)
			}
			for _, scale := range []int{2, 4, 8} {
				for _, lens := range lenses {
					live, err := img.Build(bg, scale, lens)
					if err != nil {
						t.Fatalf("%s: build %d: %v", s.ID, scale, err)
					}
					path := filepath.Join(dir, "p.okpx")
					f, err := os.Create(path)
					if err != nil {
						t.Fatal(err)
					}
					if err := live.WriteProxy(bg, sum, f); err != nil {
						t.Fatalf("%s: write: %v", s.ID, err)
					}
					f.Close()
					st, _ := os.Stat(path)
					want := ProxyKey{SHA256: sum, Scale: scale, Lens: lens & img.Info().LensMask()}
					var times []time.Duration
					var pimg *Image
					var pb *Base
					for range 3 {
						if pb != nil {
							pb.Close()
							pimg.Close()
						}
						t0 := time.Now()
						if pimg, err = c.OpenProxy(path, &want); err != nil {
							t.Fatalf("%s: open proxy: %v", s.ID, err)
						}
						if pb, err = pimg.Build(bg, scale, lens); err != nil {
							t.Fatalf("%s: proxy base: %v", s.ID, err)
						}
						times = append(times, time.Since(t0))
					}
					slices.Sort(times)
					if lens == 7 && s.ID == list[0].ID {
						t.Logf("%s %s scale %d: proxy %.1f MB, open + base %v (median of 3)",
							body, s.ID, scale, float64(st.Size())/1e6, times[1].Round(100*time.Microsecond))
					}
					if pi, li := pb.Info(), live.Info(); pi != li {
						t.Errorf("%s scale %d: base info %+v, live %+v", s.ID, scale, pi, li)
					}
					if pimg.Info().Orientation != img.Info().Orientation || pimg.Info().Width != img.Info().Width {
						t.Errorf("%s: image info %+v, live %+v", s.ID, pimg.Info(), img.Info())
					}
					m1, _ := img.Meta()
					m2, _ := pimg.Meta()
					d1, _ := img.DefaultParams()
					d2, _ := pimg.DefaultParams()
					if !bytes.Equal(m1, m2) || !bytes.Equal(d1, d2) {
						t.Errorf("%s: metadata or defaults differ", s.ID)
					}
					for _, doc := range proxyTestParams {
						p, err := ParseParams([]byte(doc))
						if err != nil {
							t.Fatal(err)
						}
						w, h, err := live.RenderSize(p, false)
						if err != nil {
							t.Fatal(err)
						}
						ow := min(w, 1024)
						oh := max(1, h*ow/w)
						if !renderBoth(t, live, pb, p, FullView(ow, oh)) ||
							!renderBoth(t, live, pb, p, View{X: 0.31, Y: 0.27, W: 0.2, H: 0.2, OutW: 300, OutH: 200}) {
							t.Errorf("%s scale %d lens %d: renders differ (%s)", s.ID, scale, lens, doc)
						}
						h1, err1 := live.Histogram(bg, p)
						h2, err2 := pb.Histogram(bg, p)
						if err1 != nil || err2 != nil || *h1 != *h2 {
							t.Errorf("%s scale %d: histograms differ", s.ID, scale)
						}
						w1, _ := live.WBPick(bg, p, 0.4, 0.6, false)
						w2, _ := pb.WBPick(bg, p, 0.4, 0.6, false)
						if w1 != w2 {
							t.Errorf("%s scale %d: wb pick %+v, live %+v", s.ID, scale, w2, w1)
						}
					}
					pb.Close()
					pimg.Close()
					live.Close()
				}
			}
			img.Close()
		}
	}
}
