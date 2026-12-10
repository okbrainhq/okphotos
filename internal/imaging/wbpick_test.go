package imaging

import (
	"context"
	"encoding/binary"
	"errors"
	"fmt"
	"math"
	"testing"
)

// renderPoint renders the developed point (x, y) as one RGB16 pixel and returns it in 0..1.
func renderPoint(t *testing.T, b *Base, p *Params, x, y float64, noCrop bool) [3]float64 {
	t.Helper()
	const e = 1e-7
	v := View{X: x - e, Y: y - e, W: 2 * e, H: 2 * e, OutW: 1, OutH: 1, NoCrop: noCrop}
	buf := make([]byte, 6)
	if err := b.Render(context.Background(), p, v, RGB16, buf, 6); err != nil {
		t.Fatal(err)
	}
	var out [3]float64
	for c := range out {
		out[c] = float64(binary.NativeEndian.Uint16(buf[2*c:])) / 65535
	}
	return out
}

func srgbLinear(e float64) float64 {
	if e <= 0.04045 {
		return e / 12.92
	}
	return math.Pow((e+0.055)/1.055, 2.4)
}

func TestWBPick(t *testing.T) {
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
	ctx := context.Background()

	geom := func(doc string) *Params {
		p, err := ParseParams([]byte(doc))
		if err != nil {
			t.Fatal(err)
		}
		return p
	}
	// Points on the chart (docs/PIPELINE.md 9), with the expected outcome.
	cases := []struct {
		name   string
		params string
		x, y   float64
		noCrop bool
		reason string
	}{
		{"grey step", `{"look":"linear"}`, 7.5 / 16, 0.56, false, ""},
		{"skin", `{"look":"linear"}`, 0.5 + 1.5/12, 0.91, false, ""},
		{"sky", `{"look":"linear"}`, 0.5 + 2.5/12, 0.91, false, ""},
		{"sky, flipped", `{"look":"linear","flip_h":true}`, 1 - (0.5 + 2.5/12), 0.91, false, ""},
		{"sky, rotated", `{"look":"linear","rotate":90}`, 1 - 0.91, 0.5 + 2.5/12, false, ""},
		{"sky, cropped", `{"look":"linear","crop":{"x":0.5,"y":0.5,"w":0.5,"h":0.5}}`, 2.5 / 6, 0.82, false, ""},
		{"sky, no_crop", `{"look":"linear","crop":{"x":0.5,"y":0.5,"w":0.5,"h":0.5}}`, 0.5 + 2.5/12, 0.91, true, ""},
		{"white corner", `{}`, 0.97, 0.97, false, WBPickClipped},
		{"highlight ramp", `{}`, 0.6, 0.46, false, WBPickClipped},
		{"black bar", `{}`, 7.5 / 8, 0.15, false, WBPickTooDark},
	}
	for _, tc := range cases {
		t.Run(tc.name, func(t *testing.T) {
			p := geom(tc.params)
			got, err := base.WBPick(ctx, p, tc.x, tc.y, tc.noCrop)
			if err != nil {
				t.Fatal(err)
			}
			if got.Reason != tc.reason || got.OK() != (tc.reason == "") {
				t.Fatalf("pick = %+v, want reason %q", got, tc.reason)
			}
			if !got.OK() {
				if got.Temp != 0 || got.Tint != 0 {
					t.Fatalf("no result but numbers: %+v", got)
				}
				return
			}
			if got.Temp < 2000 || got.Temp > 50000 || got.Tint < -150 || got.Tint > 150 ||
				float64(float32(got.Temp)) != got.Temp || float64(float32(got.Tint)) != got.Tint {
				t.Fatalf("pick out of range or not float32: %+v", got)
			}
			if tc.name == "grey step" && (math.Abs(got.Temp-5500) > 0.05 || math.Abs(got.Tint) > 1e-3) {
				t.Fatalf("grey: %+v, want 5500 / 0", got)
			}
			// The round trip: custom with the pick renders the point neutral.
			doc := fmt.Sprintf(`%s,"wb":{"mode":"custom","temp":%v,"tint":%v}}`, tc.params[:len(tc.params)-1], got.Temp, got.Tint)
			rgb := renderPoint(t, base, geom(doc), tc.x, tc.y, tc.noCrop)
			r, g, b := srgbLinear(rgb[0]), srgbLinear(rgb[1]), srgbLinear(rgb[2])
			if math.Abs(r-g) > 1e-3*g || math.Abs(b-g) > 1e-3*g {
				t.Fatalf("%+v renders %v, not neutral", got, rgb)
			}
		})
	}
	// The same patch seen through different geometry is the same pick.
	a, _ := base.WBPick(ctx, geom(`{}`), 0.5+2.5/12, 0.91, false)
	b, _ := base.WBPick(ctx, geom(`{"flip_h":true}`), 1-(0.5+2.5/12), 0.91, false)
	if a != b || !a.OK() || a.Temp < 7000 {
		t.Fatalf("sky %+v, flipped %+v", a, b)
	}

	// Bad arguments are the core's "invalid".
	for _, xy := range [][2]float64{{math.NaN(), 0.5}, {0.5, math.Inf(1)}, {-0.1, 0.5}, {0.5, 1.1}} {
		if _, err := base.WBPick(ctx, DefaultParamsValue(), xy[0], xy[1], false); coreCode(err) != CodeInvalid {
			t.Fatalf("WBPick(%v): %v, want invalid", xy, err)
		}
	}
	// A cancelled context while another call holds the render slot.
	if err := base.use(ctx); err != nil {
		t.Fatal(err)
	}
	cctx, cancel := context.WithCancel(ctx)
	cancel()
	if _, err := base.WBPick(cctx, DefaultParamsValue(), 0.5, 0.5, false); coreCode(err) != CodeCancelled {
		t.Fatalf("WBPick with a busy base and a cancelled ctx: %v", err)
	}
	base.unuse()
	// After Close.
	base2, err := img.Build(ctx, 4, 0)
	if err != nil {
		t.Fatal(err)
	}
	base2.Close()
	if _, err := base2.WBPick(ctx, DefaultParamsValue(), 0.5, 0.5, false); !errors.Is(err, ErrClosed) {
		t.Fatalf("WBPick after Close: %v", err)
	}
}
