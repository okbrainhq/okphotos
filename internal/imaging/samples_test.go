package imaging

// Sample tests of the bridge on real RAW bases (WP-A4; docs/SAMPLES.md). The other tests of
// this package develop the synthetic chart; these run the base builder of the core on files:
//
//	OKPHOTOS_SAMPLES=<dir> make core-asan-go
//
// runs them against the sanitizer build with the leak check of TestMain (a cancelled or failed
// okp_base_build must free everything); `make test-samples` runs them without a sanitizer.
// Nothing derived from the samples is printed except sample ids.

import (
	"context"
	"testing"
	"time"

	"okphotos/internal/samples"
)

// distinct reports whether an RGBA8 picture has more than a handful of different pixels.
func distinct(pix []byte) bool {
	seen := map[[3]byte]bool{}
	for i := 0; i+3 < len(pix); i += 4 {
		seen[[3]byte{pix[i], pix[i+1], pix[i+2]}] = true
		if len(seen) > 16 {
			return true
		}
	}
	return false
}

// TestSamplesBridgeRealBase: one intact RAW of every body through the bridge: the preview
// base and the tile-based scale-1 base build, render, give a histogram and answer the
// white-balance picker; their accounted size is what the core holds; a cancelled build and a
// cancelled render of tiles return "cancelled".
func TestSamplesBridgeRealBase(t *testing.T) {
	set := samples.Open(t)
	bg := context.Background()
	for _, body := range []string{"q2", "a7c2", "rx100m7", "a7m4"} {
		list := set.Select(samples.Kind("raw"), samples.Intact(), samples.Decodable(), samples.Body(body))
		if len(list) == 0 {
			t.Errorf("%s: no intact RAW sample", body)
			continue
		}
		s := list[0]
		t.Run(s.ID, func(t *testing.T) {
			c := newCtx(t)
			img, err := c.OpenPath(s.Path)
			if err != nil {
				t.Fatalf("open: %v", err)
			}
			defer img.Close()
			info := img.Info()
			if !info.Developable() || info.Synthetic() {
				t.Fatalf("flags %#x: not a developable file", info.Flags)
			}
			params := DefaultParamsValue()

			// The preview base: held whole, w * h * 3 floats with rows padded to 16 floats.
			b8, err := img.Build(bg, 8, 0)
			if err != nil {
				t.Fatalf("build scale 8: %v", err)
			}
			defer b8.Close()
			bw, bh := info.BaseSize(8)
			if bi := b8.Info(); bi.Width != bw || bi.Height != bh || bi.Scale != 8 {
				t.Fatalf("scale-8 base is %dx%d scale %d, expected %dx%d", bi.Width, bi.Height, bi.Scale, bw, bh)
			}
			if want := int64(bw) * int64(bh) * 12; b8.Bytes() < want || b8.Bytes() > want+int64(bh)*64+4096 {
				t.Errorf("scale-8 base is accounted at %d bytes, it holds %d", b8.Bytes(), want)
			}
			w, h, err := b8.RenderSize(params, false)
			if err != nil {
				t.Fatal(err)
			}
			pix := make([]byte, w*h*4)
			if err := b8.Render(bg, params, FullView(w, h), RGBA8, pix, w*4); err != nil {
				t.Fatalf("render scale 8: %v", err)
			}
			if !distinct(pix) {
				t.Errorf("the scale-8 render of a photo is a flat picture")
			}
			hist, err := b8.Histogram(bg, params)
			if err != nil {
				t.Fatalf("histogram: %v", err)
			}
			if hist.Pixels() <= 0 {
				t.Errorf("empty histogram")
			}
			pick8, err := b8.WBPick(bg, params, 0.5, 0.5, false)
			if err != nil {
				t.Fatalf("pick scale 8: %v", err)
			}

			// Scale 1: tile based, accounted at the bound of its tile cache; a window is
			// developed from the tiles under it.
			b1, err := img.Build(bg, 1, 0)
			if err != nil {
				t.Fatalf("build scale 1: %v", err)
			}
			defer b1.Close()
			if bi := b1.Info(); bi.Width != info.Width || bi.Height != info.Height || bi.Scale != 1 {
				t.Fatalf("scale-1 base is %dx%d scale %d", bi.Width, bi.Height, bi.Scale)
			}
			if b1.Bytes() != int64(DefaultTileCacheBytes) {
				t.Errorf("scale-1 base is accounted at %d bytes, the tile cache bound is %d", b1.Bytes(), int64(DefaultTileCacheBytes))
			}
			w1, h1, err := b1.RenderSize(params, false)
			if err != nil {
				t.Fatal(err)
			}
			const win = 384
			view := View{X: 0.5 - win/2.0/float64(w1), Y: 0.5 - win/2.0/float64(h1), W: win / float64(w1), H: win / float64(h1), OutW: win, OutH: win}
			px, err := b1.RenderPixels(bg, params, view, RGBA8)
			if err != nil {
				t.Fatalf("render scale 1: %v", err)
			}
			if got := len(px.Bytes()); got < win*win*4 {
				t.Errorf("scale-1 render holds %d bytes", got)
			}
			px.Free()
			// "auto" white balance looks at the whole picture: the scale-1 base builds its
			// scale-8 overview for it, inside the same bound.
			auto, err := ParseParams([]byte(`{"wb":{"mode":"auto"}}`))
			if err != nil {
				t.Fatal(err)
			}
			small := make([]byte, 64*64*4)
			if err := b1.Render(bg, auto, View{X: view.X, Y: view.Y, W: view.W, H: view.H, OutW: 64, OutH: 64}, RGBA8, small, 64*4); err != nil {
				t.Fatalf("render scale 1, auto white balance: %v", err)
			}
			pick1, err := b1.WBPick(bg, params, 0.5, 0.5, false)
			if err != nil {
				t.Fatalf("pick scale 1: %v", err)
			}
			// The same point at both scales: 5 x 5 photosites inside the 40 x 40 of scale 8.
			// Clipped at scale 8 with every pixel blown means clipped at scale 1 too; apart
			// from that the two may differ, and both must be one of the three outcomes.
			for _, p := range []WBPick{pick8, pick1} {
				if p.Reason != "" && p.Reason != WBPickClipped && p.Reason != WBPickTooDark {
					t.Errorf("pick reason %q", p.Reason)
				}
				if p.OK() && (p.Temp < 2000 || p.Temp > 50000 || p.Tint < -150 || p.Tint > 150) {
					t.Errorf("pick outside the ranges: %v / %v", p.Temp, p.Tint)
				}
			}

			// Cancelled before the call: nothing is built, nothing is kept.
			done, cancel := context.WithCancel(bg)
			cancel()
			if _, err := img.Build(done, 4, 0); coreCode(err) != CodeCancelled {
				t.Errorf("build with a cancelled context: %v", err)
			}
			// Cancelled while the preview base is being developed (it takes tens of
			// milliseconds at least): "cancelled", or done if the machine was faster.
			for _, after := range []time.Duration{2 * time.Millisecond, 10 * time.Millisecond} {
				soon, stop := context.WithTimeout(bg, after)
				b, err := img.Build(soon, 2, 0)
				stop()
				switch {
				case err == nil:
					b.Close()
				case coreCode(err) != CodeCancelled:
					t.Errorf("build cancelled after %v: %v", after, err)
				}
			}
			// A render of tiles that are not resident, cancelled: the tiles under way are
			// dropped, the base stays usable.
			far := View{X: 0.05, Y: 0.05, W: view.W, H: view.H, OutW: win, OutH: win}
			if _, err := b1.RenderPixels(done, params, far, RGBA8); coreCode(err) != CodeCancelled {
				t.Errorf("scale-1 render with a cancelled context: %v", err)
			}
			px, err = b1.RenderPixels(bg, params, far, RGBA8)
			if err != nil {
				t.Fatalf("scale-1 render after a cancelled one: %v", err)
			}
			px.Free()
		})
	}
}

// TestSamplesBridgeDamaged: a truncated RAW fails with "truncated" from the build of a base at
// every scale (the scale-1 build decodes nothing, but the container already knows that the
// strip runs past the end of the file), and nothing is left behind.
func TestSamplesBridgeDamaged(t *testing.T) {
	set := samples.Open(t)
	bg := context.Background()
	checked := 0
	for _, s := range set.Select(samples.Kind("raw"), samples.Damaged()) {
		if s.Damaged != "truncated" || checked >= 3 {
			continue
		}
		checked++
		s := s
		t.Run(s.ID, func(t *testing.T) {
			c := newCtx(t)
			img, err := c.OpenPath(s.Path)
			if err != nil {
				// The container itself is cut short: nothing to build.
				if coreCode(err) != CodeTruncated && coreCode(err) != CodeFormat {
					t.Errorf("open: %v", err)
				}
				return
			}
			defer img.Close()
			for _, scale := range []int{8, 2, 1} {
				b, err := img.Build(bg, scale, 0)
				if err == nil {
					b.Close()
					t.Errorf("build scale %d of a truncated file succeeded", scale)
					continue
				}
				if coreCode(err) != CodeTruncated {
					t.Errorf("build scale %d: %v", scale, err)
				}
			}
		})
	}
	if checked == 0 {
		t.Errorf("no truncated RAW sample")
	}
}
