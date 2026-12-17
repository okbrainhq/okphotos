// Package rendergolden holds the golden-image test of pipeline stages 7-13 (WP-A5): reference
// renders of the synthetic chart for a set of develop params, checked in under
// testdata/golden/render/ (the chart is synthetic, so nothing private is in them) and compared
// with internal/golden, the library behind build/goldendiff (docs/SAMPLES.md section 5).
//
// The C unit tests (core/tests/test_stages.c, test_sliders.c, test_render.c) say what each stage
// must do; this test pins what the whole pipeline does, so that an unintended change to any
// stage, table or constant shows up as a picture that moved.
//
// Refreshing after an intended change:
//
//	OKPHOTOS_UPDATE_GOLDEN=1 make test
//
// then look at the changed PNGs before committing them.
package rendergolden

import (
	"bytes"
	"encoding/json"
	"errors"
	"os"
	"os/exec"
	"path/filepath"
	"testing"

	"okphotos/core/tests/helpers/golden"
)

// The chart is opened at 480 x 320 and rendered from its scale-2 base, 240 x 160: large enough
// for every region of the chart to keep a few flat pixels, small enough to keep the files small.
const (
	source = "synthetic:480x320"
	scale  = "2"
)

// tolerance is the one docs/SAMPLES.md section 5 gives for "the same render across compilers
// or CPUs": the scalar pipeline is deterministic on one build, but floating-point contraction
// (FMA on arm64) and libm differ between platforms by a few units in the last place, which
// dither can turn into a one-code difference. The mean ΔE2000 bound is what keeps a real change
// of colour or tone from hiding behind MaxAbs.
var tolerance = golden.Tolerance{MaxAbs: 2, MeanDE: 0.2}

var cases = []struct {
	name   string
	params string
}{
	// The three looks.
	{"default", `{}`},
	{"look-linear", `{"look":"linear"}`},
	{"look-neutral", `{"look":"neutral"}`},
	// Stage 8.
	{"exposure+1", `{"exposure":1}`},
	{"exposure-2", `{"exposure":-2}`},
	// Stage 9.
	{"tone-recover", `{"highlights":-100,"whites":-60,"shadows":60,"blacks":20}`},
	{"tone-punch", `{"highlights":40,"whites":30,"shadows":-40,"blacks":-50}`},
	// Stage 10.
	{"contrast+60", `{"contrast":60}`},
	{"contrast-70", `{"contrast":-70}`},
	{"curves", `{"curve":{"rgb":[[0,0.04],[0.25,0.18],[0.75,0.86],[1,0.97]],"r":[[0,0],[0.5,0.56],[1,1]],"g":null,"b":[[0,0.06],[1,0.92]]}}`},
	// Stage 7.
	{"wb-warm", `{"wb":{"mode":"custom","temp":8500,"tint":20}}`},
	{"wb-cool", `{"wb":{"mode":"custom","temp":3400,"tint":-15}}`},
	{"wb-auto", `{"wb":{"mode":"auto"}}`},
	// Stage 11.
	{"vibrance+70", `{"vibrance":70}`},
	{"saturation+60", `{"saturation":60}`},
	{"saturation-60", `{"saturation":-60}`},
	{"hsl", `{"hsl":{"h":[40,-60,0,80,0,-100,0,50],"s":[0,60,-80,0,100,0,-40,0],"l":[-40,0,30,0,-60,50,0,0]}}`},
	{"bw-mixer", `{"saturation":-100,"hsl":{"h":[0,0,0,0,0,0,0,0],"s":[0,0,0,0,0,0,0,0],"l":[60,30,0,-40,0,-80,0,20]}}`},
	// Stage 12.
	{"crop-rotate-flip", `{"crop":{"x":0.1,"y":0.05,"w":0.7,"h":0.8,"angle":0},"rotate":90,"flip_h":true}`},
	{"crop-angle", `{"crop":{"x":0.15,"y":0.15,"w":0.7,"h":0.7,"angle":12.5}}`},
	// Everything at once.
	{"all", `{"look":"neutral","wb":{"mode":"custom","temp":6500,"tint":8},"exposure":0.35,"contrast":25,"highlights":-45,"shadows":35,"whites":10,"blacks":-15,` +
		`"curve":{"rgb":[[0,0],[0.3,0.27],[0.7,0.74],[1,1]],"r":null,"g":null,"b":null},"vibrance":30,"saturation":10,` +
		`"hsl":{"h":[0,10,0,-20,0,0,0,0],"s":[0,20,0,0,0,30,0,0],"l":[0,0,0,10,0,-20,0,0]},` +
		`"crop":{"x":0.02,"y":0.02,"w":0.96,"h":0.96,"angle":-3},"rotate":180}`},
}

func goldenDir(t *testing.T) string {
	t.Helper()
	dir, err := filepath.Abs(filepath.Join("..", "..", "..", "testdata", "golden", "render"))
	if err != nil {
		t.Fatal(err)
	}
	return dir
}

// ctl returns the path of okphotoctl (the Makefile exports it); without it the test is skipped.
func ctl(t *testing.T) string {
	t.Helper()
	p := os.Getenv("OKPHOTOS_CTL")
	if p == "" {
		t.Skip("OKPHOTOS_CTL is not set; run through `make test`")
	}
	return p
}

// render runs `okphotoctl render` and returns the reported size.
func render(t *testing.T, out, params, format string, extra ...string) (w, h int) {
	t.Helper()
	args := append([]string{"render", source, "--scale", scale, "--params", params, "--format", format, "--out", out}, extra...)
	cmd := exec.Command(ctl(t), args...)
	var stdout, stderr bytes.Buffer
	cmd.Stdout, cmd.Stderr = &stdout, &stderr
	if err := cmd.Run(); err != nil {
		t.Fatalf("okphotoctl %v: %v: %s", args, err, stderr.Bytes())
	}
	var r struct {
		Width  int `json:"width"`
		Height int `json:"height"`
	}
	if err := json.Unmarshal(stdout.Bytes(), &r); err != nil {
		t.Fatalf("okphotoctl output %q: %v", stdout.Bytes(), err)
	}
	return r.Width, r.Height
}

func TestRenderGolden(t *testing.T) {
	dir := goldenDir(t)
	tmp := t.TempDir()
	for _, c := range cases {
		t.Run(c.name, func(t *testing.T) {
			if _, err := json.Marshal(json.RawMessage(c.params)); err != nil {
				t.Fatalf("params are not JSON: %v", err)
			}
			frame := filepath.Join(tmp, c.name+".ppm")
			render(t, frame, c.params, "ppm")
			got, err := golden.Load(frame)
			if err != nil {
				t.Fatal(err)
			}
			path := filepath.Join(dir, c.name+".png")
			if err := golden.CompareImage(got, path, tolerance); err != nil {
				var te *golden.ToleranceError
				if errors.As(err, &te) {
					diff := filepath.Join(os.TempDir(), "okphotos-golden-"+c.name+".diff.png")
					if want, lerr := golden.Load(path); lerr == nil && golden.WriteDiffPNG(diff, got, want) == nil {
						t.Logf("difference heat map: %s", diff)
					}
					t.Fatalf("%v\nstats: %+v", err, te.Stats)
				}
				t.Fatal(err)
			}
		})
	}
}

// The 16-bit path: same picture, no dither, compared at 16 bits.
func TestRenderGolden16(t *testing.T) {
	frame := filepath.Join(t.TempDir(), "default.rgb16")
	w, h := render(t, frame, `{}`, "rgb16")
	got, err := golden.LoadRaw(frame, golden.Geometry{Width: w, Height: h, Format: "rgb16"})
	if err != nil {
		t.Fatal(err)
	}
	if got.Depth != 16 {
		t.Fatalf("depth %d, want 16", got.Depth)
	}
	// One 8-bit unit is 257 sixteen-bit steps; the table-driven transfer curve is good to a few.
	if err := golden.CompareImage(got, filepath.Join(goldenDir(t), "default-16.png"), golden.Tolerance{MaxAbs: 0.25, MeanDE: 0.05}); err != nil {
		t.Fatal(err)
	}
	// And the 8-bit golden is this picture rounded (dithered) to 8 bits: within one code.
	want8, err := golden.Load(filepath.Join(goldenDir(t), "default.png"))
	if err != nil {
		if os.Getenv(golden.UpdateEnv) != "" {
			t.Skip("goldens are being written")
		}
		t.Fatal(err)
	}
	st, err := golden.Compare(got, want8)
	if err != nil {
		t.Fatal(err)
	}
	if st.MaxAbs > 1.01 || st.MeanAbs > 0.3 {
		t.Fatalf("8-bit and 16-bit renders disagree: %+v", st)
	}
}

// The goldendiff binary is the same comparison from the command line: it accepts a render
// against its own golden and rejects it against the golden of other params.
func TestRenderGoldenTool(t *testing.T) {
	tool := os.Getenv("OKPHOTOS_GOLDENDIFF")
	if tool == "" {
		t.Skip("OKPHOTOS_GOLDENDIFF is not set; run through `make test`")
	}
	if v := os.Getenv(golden.UpdateEnv); v != "" && v != "0" {
		t.Skip("goldens are being written")
	}
	dir := goldenDir(t)
	frame := filepath.Join(t.TempDir(), "chart.ppm")
	render(t, frame, `{"exposure":1}`, "ppm")
	run := func(goldenName string) int {
		cmd := exec.Command(tool, "--max-abs", "2", "--mean-de", "0.2", frame, filepath.Join(dir, goldenName))
		out, err := cmd.CombinedOutput()
		var ee *exec.ExitError
		switch {
		case err == nil:
			return 0
		case errors.As(err, &ee):
			if ee.ExitCode() == 2 {
				t.Fatalf("goldendiff: %s", out)
			}
			return ee.ExitCode()
		default:
			t.Fatal(err)
			return -1
		}
	}
	if code := run("exposure+1.png"); code != 0 {
		t.Errorf("goldendiff rejects a render against its own golden (exit %d)", code)
	}
	if code := run("default.png"); code != 1 {
		t.Errorf("goldendiff accepts a +1 EV render against the default golden (exit %d)", code)
	}
}

// Every golden file belongs to a case: a renamed or removed case must not leave a stale file
// behind that nothing compares against.
func TestRenderGoldenFiles(t *testing.T) {
	if v := os.Getenv(golden.UpdateEnv); v != "" && v != "0" {
		t.Skip("goldens are being written")
	}
	known := map[string]bool{"default-16.png": true}
	for _, c := range cases {
		known[c.name+".png"] = true
	}
	entries, err := os.ReadDir(goldenDir(t))
	if err != nil {
		t.Fatal(err)
	}
	seen := 0
	for _, e := range entries {
		if !known[e.Name()] {
			t.Errorf("testdata/golden/render/%s belongs to no case", e.Name())
		}
		seen++
	}
	if seen != len(known) {
		t.Errorf("%d golden files for %d cases", seen, len(known))
	}
}
