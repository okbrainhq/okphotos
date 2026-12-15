package imaging

import (
	"bytes"
	"errors"
	"slices"
	"testing"
)

func TestIdentity(t *testing.T) {
	if Version() == "" {
		t.Fatal("empty version")
	}
	if ABI() != HeaderABI() || ABI() != 3 {
		t.Fatalf("library ABI %d, header ABI %d (want 3)", ABI(), HeaderABI())
	}
	caps := Capabilities()
	if !slices.Contains(caps, CapSynthetic) || !slices.Contains(caps, CapParams) {
		t.Fatalf("capabilities %v lack synthetic/params", caps)
	}
	// Stub() must agree with the capability list: it is true until all eleven are present.
	if got, want := Stub(), len(caps) < 11; got != want {
		t.Fatalf("Stub() = %v with capabilities %v", got, caps)
	}
}

func TestCanonicalParams(t *testing.T) {
	got, err := CanonicalParams([]byte(` { "saturation": 0, "exposure": 1.0, "v": 1 } `), false)
	if err != nil {
		t.Fatal(err)
	}
	if string(got) != `{"v":1,"exposure":1}` {
		t.Fatalf("canonical = %s", got)
	}
	full, err := CanonicalParams(nil, true)
	if err != nil {
		t.Fatal(err)
	}
	if !bytes.Equal(full, DefaultParams()) {
		t.Fatalf("full defaults differ:\n%s\n%s", full, DefaultParams())
	}
	if !bytes.Contains(full, []byte(`"curve":{"rgb":[[0,0],[1,1]],"r":null,"g":null,"b":null},"texture":0,"clarity":0,"dehaze":0,"vibrance":0`)) {
		t.Fatalf("presence defaults missing or misordered in full params: %s", full)
	}
	if sparse, err := CanonicalParams([]byte(`{"texture":0,"clarity":-0,"dehaze":0}`), false); err != nil || string(sparse) != `{"v":1}` {
		t.Fatalf("default presence sparse = %s, %v", sparse, err)
	}
	if ordered, err := CanonicalParams([]byte(`{"vibrance":5,"dehaze":30,"clarity":-10,"texture":20}`), false); err != nil || string(ordered) != `{"v":1,"texture":20,"clarity":-10,"dehaze":30,"vibrance":5}` {
		t.Fatalf("presence canonical order = %s, %v", ordered, err)
	}

	_, err = CanonicalParams([]byte(`{"wb":{"temp":100}}`), false)
	var ce *Error
	if !errors.As(err, &ce) {
		t.Fatalf("want *Error, got %v", err)
	}
	if ce.Code != "params" || ce.Field != "wb.temp" || ce.Msg == "" {
		t.Fatalf("unexpected error %+v", ce)
	}
}

func pixel(pix []byte, w, x, y int) [4]byte {
	i := (y*w + x) * 4
	return [4]byte{pix[i], pix[i+1], pix[i+2], pix[i+3]}
}

func near(a, b [4]byte, tol int) bool {
	for i := range a {
		d := int(a[i]) - int(b[i])
		if d < -tol || d > tol {
			return false
		}
	}
	return true
}

// The synthetic chart comes back through cgo with its known colours in their known places.
func TestRenderChart(t *testing.T) {
	ctx, err := NewContext()
	if err != nil {
		t.Fatal(err)
	}
	defer ctx.Close()

	// Look "linear" shows the chart's own values (docs/PIPELINE.md section 9); the default
	// look "standard" puts a tone curve on top (core/tests/test_render.c pins that one).
	pix, w, h, err := ctx.RenderChart(480, 320, []byte(`{"look":"linear"}`))
	if err != nil {
		t.Fatal(err)
	}
	if w != 480 || h != 320 || len(pix) != 480*320*4 {
		t.Fatalf("size %dx%d, %d bytes", w, h, len(pix))
	}
	checks := []struct {
		name string
		x, y int
		want [4]byte
	}{
		{"top-left marker", 14, 10, [4]byte{255, 0, 0, 255}},
		{"top-right marker", 466, 10, [4]byte{0, 255, 0, 255}},
		{"bottom-left marker", 14, 310, [4]byte{0, 0, 255, 255}},
		{"bottom-right marker", 466, 310, [4]byte{255, 255, 255, 255}},
		{"yellow bar", 90, 48, [4]byte{225, 225, 0, 255}},
		{"red bar", 330, 48, [4]byte{225, 0, 0, 255}},
		{"frame", 240, 0, [4]byte{118, 118, 118, 255}},
	}
	for _, c := range checks {
		if got := pixel(pix, w, c.x, c.y); !near(got, c.want, 1) {
			t.Errorf("%s at (%d,%d) = %v, want %v", c.name, c.x, c.y, got, c.want)
		}
	}

	// Params reach the renderer: one stop down darkens the yellow bar to 165.
	dark, _, _, err := ctx.RenderChart(480, 320, []byte(`{"look":"linear","exposure":-1}`))
	if err != nil {
		t.Fatal(err)
	}
	if got := pixel(dark, 480, 90, 48); !near(got, [4]byte{165, 165, 0, 255}, 1) {
		t.Errorf("yellow bar at -1 EV = %v", got)
	}

	// Geometry params change the size.
	_, w, h, err = ctx.RenderChart(480, 320, []byte(`{"rotate":90,"crop":{"x":0,"y":0,"w":0.5,"h":1}}`))
	if err != nil {
		t.Fatal(err)
	}
	if w != 320 || h != 240 {
		t.Errorf("rotated crop size = %dx%d, want 320x240", w, h)
	}
}

func TestErrors(t *testing.T) {
	ctx, err := NewContext()
	if err != nil {
		t.Fatal(err)
	}
	defer ctx.Close()

	var ce *Error
	if _, err := ctx.OpenSynthetic(4, 4); !errors.As(err, &ce) || ce.Code != "invalid" {
		t.Fatalf("tiny synthetic: %v", err)
	}
	if _, _, _, err := ctx.RenderChart(64, 64, []byte(`{"nope":1}`)); !errors.As(err, &ce) || ce.Code != "params" || ce.Field != "nope" {
		t.Fatalf("bad params: %v", err)
	}

	img, err := ctx.OpenSynthetic(64, 48)
	if err != nil {
		t.Fatal(err)
	}
	defer img.Close()
	if _, err := img.BuildBase(3, nil); !errors.As(err, &ce) || ce.Code != "invalid" {
		t.Fatalf("bad scale: %v", err)
	}
	meta, err := img.Meta()
	if err != nil || !bytes.Contains(meta, []byte(`"format":"synthetic"`)) {
		t.Fatalf("meta = %s, %v", meta, err)
	}
	base, err := img.BuildBase(2, []byte(`{"lens":{"vignette":false}}`))
	if err != nil {
		t.Fatal(err)
	}
	defer base.Close()
	if base.Lens() != 0x5 {
		t.Fatalf("lens flags = %#x, want distortion|ca", base.Lens())
	}
	if all, err := LensFlags(nil); err != nil || all != 0x7 {
		t.Fatalf("default lens flags = %#x, %v", all, err)
	}
	if _, err := base.RenderRGBA8(nil, View{X: 0.5, W: 0.75, H: 1, OutW: 8, OutH: 8}); !errors.As(err, &ce) || ce.Code != "invalid" {
		t.Fatalf("view outside image: %v", err)
	}
	if _, err := base.RenderRGBA8(nil, View{W: 1, H: 1}); !errors.As(err, &ce) {
		t.Fatalf("zero output size: %v", err)
	}
}

// Renders on separate bases run in parallel; renders on one base are serialised by its mutex.
func TestConcurrentRenders(t *testing.T) {
	ctx, err := NewContext()
	if err != nil {
		t.Fatal(err)
	}
	defer ctx.Close()
	img, err := ctx.OpenSynthetic(320, 200)
	if err != nil {
		t.Fatal(err)
	}
	defer img.Close()
	base, err := img.BuildBase(1, nil)
	if err != nil {
		t.Fatal(err)
	}
	defer base.Close()
	want, err := base.RenderRGBA8(nil, FullView(160, 100))
	if err != nil {
		t.Fatal(err)
	}
	errs := make(chan error, 16)
	for i := 0; i < 16; i++ {
		go func(i int) {
			if i%2 == 0 {
				got, err := base.RenderRGBA8(nil, FullView(160, 100))
				if err == nil && !bytes.Equal(got, want) {
					err = errors.New("shared base: frame differs")
				}
				errs <- err
				return
			}
			_, _, _, err := ctx.RenderChart(160, 100, nil)
			errs <- err
		}(i)
	}
	for i := 0; i < 16; i++ {
		if err := <-errs; err != nil {
			t.Error(err)
		}
	}
}
