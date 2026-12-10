package imaging

import (
	"bytes"
	"context"
	"errors"
	"image/jpeg"
	"math/rand/v2"
	"os"
	"path/filepath"
	"strconv"
	"strings"
	"sync"
	"testing"
	"time"

	"okphotos/internal/filecheck"
)

func newCtx(t *testing.T) *Context {
	t.Helper()
	c, err := NewContext()
	if err != nil {
		t.Fatal(err)
	}
	t.Cleanup(c.Close)
	return c
}

func coreCode(err error) string {
	var ce *Error
	if errors.As(err, &ce) {
		return ce.Code
	}
	return ""
}

// Objects may be closed in any order; the C objects are freed in the order okphoto.h requires
// once the last reference goes, also while a render holds one.
func TestCloseInAnyOrder(t *testing.T) {
	c, err := NewContext()
	if err != nil {
		t.Fatal(err)
	}
	img, err := c.OpenSynthetic(320, 200)
	if err != nil {
		t.Fatal(err)
	}
	base, err := img.Build(context.Background(), 2, 0)
	if err != nil {
		t.Fatal(err)
	}
	c.Close()
	img.Close()
	img.Close() // idempotent
	if _, err := img.Meta(); !errors.Is(err, ErrClosed) {
		t.Fatalf("Meta after Close: %v", err)
	}
	if _, err := c.OpenSynthetic(64, 64); !errors.Is(err, ErrClosed) {
		t.Fatalf("open on a closed context: %v", err)
	}
	// The base still renders: it keeps its image and the context alive.
	p := DefaultParamsValue()
	w, h, err := base.RenderSize(p, false)
	if err != nil || w != 160 || h != 100 {
		t.Fatalf("size %dx%d, %v", w, h, err)
	}
	buf := make([]byte, w*h*4)
	if err := base.Render(context.Background(), p, FullView(w, h), RGBA8, buf, w*4); err != nil {
		t.Fatal(err)
	}
	base.Close()
	if err := base.Render(context.Background(), p, FullView(w, h), RGBA8, buf, w*4); !errors.Is(err, ErrClosed) {
		t.Fatalf("render after Close: %v", err)
	}
}

func TestImageInfoMetaDefaults(t *testing.T) {
	c := newCtx(t)
	img, err := c.OpenSynthetic(600, 400)
	if err != nil {
		t.Fatal(err)
	}
	defer img.Close()
	info := img.Info()
	if info.Width != 600 || info.Height != 400 || info.Orientation != 1 || !info.Synthetic() || !info.Developable() {
		t.Fatalf("info %+v", info)
	}
	meta, err := img.Meta()
	if err != nil || !bytes.Contains(meta, []byte(`"format":"synthetic"`)) {
		t.Fatalf("meta %s, %v", meta, err)
	}
	def, err := img.DefaultParams()
	if err != nil || !bytes.Equal(def, DefaultParams()) {
		t.Fatalf("image defaults %s, %v", def, err)
	}
	if _, err := img.EmbeddedPreview(); coreCode(err) != CodeNotFound {
		t.Fatalf("embedded preview of the chart: %v", err)
	}
	if got := img.BaseBytes(4); got < 150*100*12 || got > 150*100*13+4096 {
		t.Fatalf("BaseBytes(4) = %d", got)
	}
}

func TestOpenPathErrors(t *testing.T) {
	c := newCtx(t)
	if _, err := c.OpenPath(filepath.Join(t.TempDir(), "missing.dng")); coreCode(err) != CodeIO && coreCode(err) != CodeNotImplemented {
		t.Fatalf("missing file: %v", err)
	}
	junk := filepath.Join(t.TempDir(), "junk.dng")
	if err := os.WriteFile(junk, bytes.Repeat([]byte("not a tiff "), 100), 0o600); err != nil {
		t.Fatal(err)
	}
	if _, err := c.OpenPath(junk); coreCode(err) != CodeFormat && coreCode(err) != CodeNotImplemented {
		t.Fatalf("junk file: %v", err)
	}
}

func TestParamsValue(t *testing.T) {
	p, err := ParseParams([]byte(`{"rotate":90,"crop":{"x":0.1,"y":0.2,"w":0.5,"h":0.25,"angle":3},"flip_h":true,"lens":{"ca":false}}`))
	if err != nil {
		t.Fatal(err)
	}
	g := p.Geometry()
	if g.Rotate != 90 || !g.FlipH || g.CropW != float64(float32(0.5)) || g.CropAngle != 3 {
		t.Fatalf("geometry %+v", g)
	}
	if p.LensFlags() != 0x3 {
		t.Fatalf("lens flags %#x", p.LensFlags())
	}
	js, err := p.JSON(false)
	if err != nil || !strings.HasPrefix(string(js), `{"v":1,`) {
		t.Fatalf("json %s, %v", js, err)
	}
	if _, err := ParseParams([]byte(`{"hsl":{"s":[0,0,0,500,0,0,0,0]}}`)); coreCode(err) != CodeParams {
		t.Fatalf("bad params: %v", err)
	} else {
		var ce *Error
		errors.As(err, &ce)
		if ce.Field != "hsl.s[3]" {
			t.Fatalf("field %q", ce.Field)
		}
	}
}

// The Go mirror of okp_render_size agrees with the core for random sizes and geometry.
func TestDevelopedSizeMatchesCore(t *testing.T) {
	c := newCtx(t)
	rng := rand.New(rand.NewPCG(1, 2))
	for i := 0; i < 60; i++ {
		w, h := 16+rng.IntN(900), 16+rng.IntN(900)
		img, err := c.OpenSynthetic(w, h)
		if err != nil {
			t.Fatal(err)
		}
		scale := Scales[rng.IntN(3)]
		base, err := img.Build(context.Background(), scale, 0)
		if err != nil {
			t.Fatal(err)
		}
		x, y := rng.Float64()*0.5, rng.Float64()*0.5
		cw, ch := 0.01+rng.Float64()*(0.99-x), 0.01+rng.Float64()*(0.99-y)
		doc := []byte(`{"crop":{"x":` + ftoa(x) + `,"y":` + ftoa(y) + `,"w":` + ftoa(cw) + `,"h":` + ftoa(ch) +
			`,"angle":` + ftoa(rng.Float64()*20-10) + `},"rotate":` + []string{"0", "90", "180", "270"}[rng.IntN(4)] + `}`)
		p, err := ParseParams(doc)
		if err != nil {
			t.Fatalf("%s: %v", doc, err)
		}
		for _, noCrop := range []bool{false, true} {
			cw, chh, err := base.RenderSize(p, noCrop)
			if err != nil {
				t.Fatal(err)
			}
			bw, bh := img.Info().BaseSize(scale)
			gw, gh := DevelopedSize(bw, bh, 1, p.Geometry(), noCrop)
			if gw != cw || gh != chh {
				t.Fatalf("%dx%d /%d %s noCrop=%v: core %dx%d, Go %dx%d", w, h, scale, doc, noCrop, cw, chh, gw, gh)
			}
		}
		base.Close()
		img.Close()
	}
	// Orientation 5-8 exchanges the upright axes before the crop.
	gw, gh := DevelopedSize(600, 400, 6, Geometry{CropW: 0.5, CropH: 1}, false)
	if gw != 200 || gh != 600 {
		t.Fatalf("orientation 6: %dx%d", gw, gh)
	}
}

func ftoa(f float64) string { return strconv.FormatFloat(f, 'f', 5, 64) }

func TestRenderTargetsAndJPEG(t *testing.T) {
	c := newCtx(t)
	img, err := c.OpenSynthetic(800, 600)
	if err != nil {
		t.Fatal(err)
	}
	defer img.Close()
	base, err := img.Build(context.Background(), 2, 0)
	if err != nil {
		t.Fatal(err)
	}
	defer base.Close()
	p := DefaultParamsValue()
	v := FullView(400, 300)

	// Go buffer with row padding: bytes past each row stay untouched.
	stride := 400*4 + 16
	buf := bytes.Repeat([]byte{0xAB}, stride*300)
	if err := base.Render(context.Background(), p, v, RGBA8, buf, stride); err != nil {
		t.Fatal(err)
	}
	if buf[400*4] != 0xAB || buf[stride-1] != 0xAB || buf[3] != 255 {
		t.Fatal("padding or alpha wrong")
	}
	// C buffer: same pixels.
	px, err := base.RenderPixels(context.Background(), p, v, RGBA8)
	if err != nil {
		t.Fatal(err)
	}
	if px.Stride%64 != 0 || !bytes.Equal(px.Bytes()[:400*4], buf[:400*4]) {
		t.Fatal("C-buffer render differs")
	}
	var out bytes.Buffer
	if err := px.EncodeJPEG(context.Background(), JPEGOptions{Quality: 85}, &out); err != nil {
		t.Fatal(err)
	}
	px.Free()
	px.Free()
	if px.Bytes() != nil {
		t.Fatal("Bytes after Free")
	}
	dec, err := jpeg.Decode(&out)
	if err != nil || dec.Bounds().Dx() != 400 || dec.Bounds().Dy() != 300 {
		t.Fatalf("jpeg decode: %v %v", dec, err)
	}
	// Go buffer to the encoder, RGB8.
	rgb := make([]byte, 400*300*3)
	if err := base.Render(context.Background(), p, v, RGB8, rgb, 400*3); err != nil {
		t.Fatal(err)
	}
	out.Reset()
	if err := EncodeJPEGTo(context.Background(), rgb, 400, 300, 400*3, RGB8, JPEGOptions{Subsampling: Subsampling444}, &out); err != nil {
		t.Fatal(err)
	}
	if _, err := jpeg.Decode(&out); err != nil {
		t.Fatal(err)
	}
	// Bad targets are refused before C sees them.
	if err := base.Render(context.Background(), p, v, RGBA8, buf[:100], stride); coreCode(err) != CodeInvalid {
		t.Fatalf("short buffer: %v", err)
	}
	if err := EncodeJPEGTo(context.Background(), rgb, 400, 300, 400*3, RGBA16, JPEGOptions{}, &out); coreCode(err) != CodeInvalid {
		t.Fatalf("16-bit jpeg: %v", err)
	}
	// The core's own checks come back as *Error.
	if err := base.Render(context.Background(), p, View{X: 0.5, W: 0.6, H: 1, OutW: 10, OutH: 10}, RGBA8, buf, stride); coreCode(err) != CodeInvalid {
		t.Fatalf("view outside: %v", err)
	}
	// Histogram rows sum to the sampled pixel count.
	hist, err := base.Histogram(context.Background(), p)
	if err != nil {
		t.Fatal(err)
	}
	if hist.Pixels() != 400*300 {
		t.Fatalf("histogram pixels %d", hist.Pixels())
	}
}

type failWriter struct{ n int }

var errSink = errors.New("sink full")

func (w *failWriter) Write(p []byte) (int, error) {
	w.n++
	if w.n > 1 {
		return 0, errSink
	}
	return len(p), nil
}

type panicWriter struct{}

func (panicWriter) Write([]byte) (int, error) { panic("boom") }

func TestEncoderWriterErrors(t *testing.T) {
	w, h := 1200, 900
	rgb := make([]byte, w*h*3)
	for i := range rgb {
		rgb[i] = byte(i * 7)
	}
	if err := EncodeJPEGTo(context.Background(), rgb, w, h, w*3, RGB8, JPEGOptions{}, &failWriter{}); !errors.Is(err, errSink) {
		t.Fatalf("writer error: %v", err)
	}
	if err := EncodeJPEGTo(context.Background(), rgb, w, h, w*3, RGB8, JPEGOptions{}, panicWriter{}); err == nil || !strings.Contains(err.Error(), "boom") {
		t.Fatalf("writer panic: %v", err)
	}
	ctx, cancel := context.WithCancel(context.Background())
	cancel()
	if err := EncodeJPEGTo(ctx, rgb, w, h, w*3, RGB8, JPEGOptions{}, &bytes.Buffer{}); !errors.Is(err, ErrCancelled) {
		t.Fatalf("cancelled encode: %v", err)
	}
}

// Export through the bridge (okp_export, WP-A8b): every format decodes with the size the
// options ask for; a cancelled context, a failing writer and bad options come back as errors.
func TestExport(t *testing.T) {
	c := newCtx(t)
	img, err := c.OpenSynthetic(96, 64)
	if err != nil {
		t.Fatal(err)
	}
	defer img.Close()
	p := DefaultParamsValue()
	var out bytes.Buffer
	if err := img.Export(context.Background(), p, ExportOptions{Format: ExportJPEG, MaxWidth: 48, Quality: 80}, &out); err != nil {
		t.Fatal(err)
	}
	if m, err := jpeg.Decode(bytes.NewReader(out.Bytes())); err != nil || m.Bounds().Dx() != 48 || m.Bounds().Dy() != 32 {
		t.Fatalf("jpeg: %v %v", err, m)
	}
	exif, icc, _, _, err := filecheck.JPEGSegments(out.Bytes())
	if err != nil || exif == nil || icc == nil {
		t.Fatalf("jpeg metadata: exif %d icc %d bytes, %v", len(exif), len(icc), err)
	}
	out.Reset()
	if err := img.Export(context.Background(), p, ExportOptions{Format: ExportJPEG, NoEXIF: true, NoICC: true}, &out); err != nil {
		t.Fatal(err)
	}
	if exif, icc, _, _, _ := filecheck.JPEGSegments(out.Bytes()); exif != nil || icc != nil {
		t.Fatal("NoEXIF / NoICC ignored")
	}
	for _, f := range []ExportFormat{ExportTIFF8, ExportTIFF16} {
		out.Reset()
		if err := img.Export(context.Background(), p, ExportOptions{Format: f, MaxHeight: 32}, &out); err != nil {
			t.Fatal(err)
		}
		im, err := filecheck.DecodeTIFF(out.Bytes())
		if err != nil || im.Width != 48 || im.Height != 32 || im.SPP != 3 || (im.Bits == 16) != (f == ExportTIFF16) || im.ICC == nil {
			t.Fatalf("tiff %d: %v %+v", f, err, im)
		}
	}
	ctx, cancel := context.WithCancel(context.Background())
	cancel()
	if err := img.Export(ctx, p, ExportOptions{Format: ExportJPEG}, &out); !errors.Is(err, ErrCancelled) {
		t.Fatalf("cancelled: %v", err)
	}
	if err := img.Export(context.Background(), p, ExportOptions{Format: ExportTIFF8}, &failWriter{}); !errors.Is(err, errSink) {
		t.Fatalf("failing writer: %v", err)
	}
	if err := img.Export(context.Background(), p, ExportOptions{Format: 9}, &out); coreCode(err) != CodeInvalid {
		t.Fatalf("bad format: %v", err)
	}
	if err := img.Export(context.Background(), p, ExportOptions{Format: ExportJPEG, Quality: 101}, &out); err == nil {
		t.Fatal("quality 101 accepted")
	}
}

// A slow render is cancelled promptly through its context, also while it waits for the base.
func TestRenderCancel(t *testing.T) {
	c := newCtx(t)
	img, err := c.OpenSynthetic(3000, 2000)
	if err != nil {
		t.Fatal(err)
	}
	defer img.Close()
	base, err := img.Build(context.Background(), 1, 0)
	if err != nil {
		t.Fatal(err)
	}
	defer base.Close()
	p, err := ParseParams([]byte(`{"saturation":30,"vibrance":20,"hsl":{"h":[10,0,0,0,0,0,0,0],"s":[0,0,0,0,0,0,0,0],"l":[0,0,0,0,0,0,0,0]},"contrast":20,"shadows":30}`))
	if err != nil {
		t.Fatal(err)
	}
	v := FullView(6000, 4000)
	buf := make([]byte, 6000*4000*4)

	// Uncancelled duration, for scale.
	start := time.Now()
	small := FullView(1500, 1000)
	if err := base.Render(context.Background(), p, small, RGBA8, buf, 1500*4); err != nil {
		t.Fatal(err)
	}
	t.Logf("1500x1000 render: %v", time.Since(start))

	ctx, cancel := context.WithCancel(context.Background())
	done := make(chan error, 1)
	start = time.Now()
	go func() { done <- base.Render(ctx, p, v, RGBA8, buf, 6000*4) }()
	time.Sleep(30 * time.Millisecond)

	// A second render waits for the slot and gives up with its own context.
	wctx, wcancel := context.WithTimeout(context.Background(), 20*time.Millisecond)
	defer wcancel()
	if err := base.Render(wctx, p, small, RGBA8, make([]byte, 1500*1000*4), 1500*4); !errors.Is(err, ErrCancelled) {
		t.Fatalf("waiting render: %v", err)
	}

	cancel()
	cancelledAt := time.Now()
	err = <-done
	if !errors.Is(err, ErrCancelled) {
		t.Fatalf("cancelled render: %v (after %v)", err, time.Since(start))
	}
	if d := time.Since(cancelledAt); d > 200*time.Millisecond {
		t.Fatalf("cancel took %v", d)
	}
	t.Logf("cancel returned after %v", time.Since(cancelledAt))
	// The base is free again.
	if err := base.Render(context.Background(), p, small, RGBA8, buf, 1500*4); err != nil {
		t.Fatal(err)
	}

	// A build is cancellable too.
	bctx, bcancel := context.WithCancel(context.Background())
	bcancel()
	if _, err := img.Build(bctx, 1, 0); !errors.Is(err, ErrCancelled) {
		t.Fatalf("cancelled build: %v", err)
	}
}

// Many goroutines over shared and private objects (run under -race and ASan).
func TestConcurrentLifetimes(t *testing.T) {
	c := newCtx(t)
	img, err := c.OpenSynthetic(400, 300)
	if err != nil {
		t.Fatal(err)
	}
	base, err := img.Build(context.Background(), 1, 0)
	if err != nil {
		t.Fatal(err)
	}
	img.Close() // the base keeps it
	p := DefaultParamsValue()
	var wg sync.WaitGroup
	for i := 0; i < 16; i++ {
		wg.Add(1)
		go func(i int) {
			defer wg.Done()
			buf := make([]byte, 100*75*4)
			for j := 0; j < 10; j++ {
				ctx, cancel := context.WithCancel(context.Background())
				if j%3 == 0 {
					cancel()
				}
				err := base.Render(ctx, p, FullView(100, 75), RGBA8, buf, 400)
				cancel()
				if err != nil && !errors.Is(err, ErrCancelled) && !errors.Is(err, ErrClosed) {
					t.Error(err)
				}
				if i%4 == 0 {
					m, err := c.OpenSynthetic(64+i, 48)
					if err != nil {
						t.Error(err)
						return
					}
					b, err := m.Build(context.Background(), 2, 0)
					m.Close()
					if err != nil {
						t.Error(err)
						return
					}
					if _, err := b.Histogram(context.Background(), p); err != nil {
						t.Error(err)
					}
					b.Close()
				}
			}
		}(i)
	}
	time.Sleep(5 * time.Millisecond)
	base.Close() // renders in flight keep it alive until they finish
	wg.Wait()
}
