package imaging

import (
	"bytes"
	"context"
	"errors"
	"image/jpeg"
	"strings"
	"testing"
)

func TestLayersParamsRoundTrip(t *testing.T) {
	// Empty layers array is omitted in BOTH canonical and full forms.
	canon, err := CanonicalParams([]byte(`{"v":1,"layers":[]}`), false)
	if err != nil {
		t.Fatal(err)
	}
	if string(canon) != `{"v":1}` {
		t.Fatalf("empty layers canonical = %s", canon)
	}
	full, err := CanonicalParams([]byte(`{"v":1,"layers":[]}`), true)
	if err != nil {
		t.Fatal(err)
	}
	if !bytes.Equal(full, DefaultParams()) {
		t.Fatalf("empty layers full differs from DefaultParams:\n%s\n%s", full, DefaultParams())
	}

	// Rich layer document round-trips with exact wire key ordering (layers last).
	raw := `{"layers":[{"strokes":[{"points":[[0.5,0.4]]}],"adjustments":{"vibrance":10,"dehaze":15,"clarity":-20,"texture":30,"exposure":1.25,"wb":{"mode":"daylight","temp":7000}},"name":"Sky"}],"exposure":0.5}`
	canon, err = CanonicalParams([]byte(raw), false)
	if err != nil {
		t.Fatal(err)
	}
	want := `{"v":1,"exposure":0.5,"layers":[{"name":"Sky","visible":true,"adjustments":{"wb":{"mode":"daylight","temp":5500,"tint":0},"exposure":1.25,"texture":30,"clarity":-20,"dehaze":15,"vibrance":10},"strokes":[{"erase":false,"size":0.1,"feather":0.5,"points":[[0.5,0.4]]}]}]}`
	if string(canon) != want {
		t.Fatalf("canonical =\n%s\nwant\n%s", canon, want)
	}

	// Full form still keeps layers LAST and round-trips to the same canonical JSON.
	full, err = CanonicalParams(canon, true)
	if err != nil {
		t.Fatal(err)
	}
	if strings.Index(string(full), `"layers":`) < strings.Index(string(full), `"sharpen":`) {
		t.Fatalf("layers not last in full form: %s", full)
	}
	back, err := CanonicalParams(full, false)
	if err != nil {
		t.Fatal(err)
	}
	if !bytes.Equal(back, canon) {
		t.Fatalf("full round-trip mismatch:\n%s\nvs\n%s", back, canon)
	}

	// Validation errors report exact dotted field paths.
	badCases := []struct {
		json  string
		field string
	}{
		{`{"layers":[{"adjustments":{"v":1}}]}`, "layers[0].adjustments.v"},
		{`{"layers":[{"adjustments":{"crop":{"w":0.5}}}]}`, "layers[0].adjustments.crop"},
		{`{"layers":[{"adjustments":{"texture":101}}]}`, "layers[0].adjustments.texture"},
		{`{"layers":[{"adjustments":{"clarity":-101}}]}`, "layers[0].adjustments.clarity"},
		{`{"layers":[{"adjustments":{"dehaze":"5"}}]}`, "layers[0].adjustments.dehaze"},
		{`{"layers":[{"strokes":[{"size":0,"points":[[0.5,0.5]]}]}]}`, "layers[0].strokes[0].size"},
		{`{"layers":[{"name":""}]}`, "layers[0].name"},
	}
	for _, tc := range badCases {
		_, err := ParseParams([]byte(tc.json))
		var ce *Error
		if !errors.As(err, &ce) || ce.Code != "params" || ce.Field != tc.field {
			t.Errorf("%s -> %v (want params field=%q)", tc.json, err, tc.field)
		}
	}
}

func TestLayersRenderAndExport(t *testing.T) {
	ctx, err := NewContext()
	if err != nil {
		t.Fatal(err)
	}
	defer ctx.Close()

	baseDoc := []byte(`{"look":"linear"}`)
	ref, w, h, err := ctx.RenderChart(320, 240, baseDoc)
	if err != nil {
		t.Fatal(err)
	}

	// Hidden layer produces bit-identical output.
	hiddenDoc := []byte(`{"look":"linear","layers":[{"visible":false,"adjustments":{"exposure":2},"strokes":[{"size":1,"feather":0,"points":[[0.5,0.5]]}]}]}`)
	gotHidden, _, _, err := ctx.RenderChart(320, 240, hiddenDoc)
	if err != nil {
		t.Fatal(err)
	}
	if !bytes.Equal(gotHidden, ref) {
		t.Fatal("hidden layer modified pixels")
	}

	// Painted saturation:-100 on the yellow bar (0.19, 0.15) turns it grey while leaving red bar (0.69, 0.15) unchanged.
	layerDoc := []byte(`{"look":"linear","layers":[{"name":"Desat Yellow","adjustments":{"saturation":-100},"strokes":[{"size":0.14,"feather":0,"points":[[0.19,0.15]]}]}]}`)
	got, _, _, err := ctx.RenderChart(320, 240, layerDoc)
	if err != nil {
		t.Fatal(err)
	}
	yp := pixel(got, w, int(0.19*float64(w)), int(0.15*float64(h)))
	if yp[2] < 180 || yp[0] != yp[1] || yp[1] != yp[2] {
		t.Fatalf("painted yellow bar pixel = %v, want grey", yp)
	}
	rpGot := pixel(got, w, int(0.69*float64(w)), int(0.15*float64(h)))
	rpRef := pixel(ref, w, int(0.69*float64(w)), int(0.15*float64(h)))
	if rpGot != rpRef {
		t.Fatalf("unpainted red bar changed: %v != %v", rpGot, rpRef)
	}

	// Export through cgo preserves brush layers in decoded JPEG pixels.
	img, err := ctx.OpenSynthetic(320, 240)
	if err != nil {
		t.Fatal(err)
	}
	defer img.Close()
	p, err := ParseParams(layerDoc)
	if err != nil {
		t.Fatal(err)
	}
	var jpg bytes.Buffer
	if err := img.Export(context.Background(), p, ExportOptions{Format: ExportJPEG, Quality: 95, NoSharpen: true}, &jpg); err != nil {
		t.Fatal(err)
	}
	dec, err := jpeg.Decode(bytes.NewReader(jpg.Bytes()))
	if err != nil {
		t.Fatal(err)
	}
	r, g, b, _ := dec.At(61, 36).RGBA()
	r8, g8, b8 := int(r>>8), int(g>>8), int(b>>8)
	if b8 < 180 || absInt(r8-b8) > 4 || absInt(g8-b8) > 4 {
		t.Fatalf("exported JPEG yellow bar = (%d,%d,%d), want grey", r8, g8, b8)
	}
	rr, rg, rb, _ := dec.At(221, 36).RGBA()
	if int(rr>>8) < 200 || int(rg>>8) > 15 || int(rb>>8) > 15 {
		t.Fatalf("exported JPEG red bar = (%d,%d,%d), want red", rr>>8, rg>>8, rb>>8)
	}
}

func absInt(x int) int {
	if x < 0 {
		return -x
	}
	return x
}
