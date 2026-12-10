package imaging

import (
	"bytes"
	"encoding/json"
	"errors"
	"os"
	"os/exec"
	"path/filepath"
	"testing"

	"okphotos/internal/golden"
)

// ctl returns the path of okphotoctl. The Makefile exports it as OKPHOTOS_CTL; without it the
// test is skipped (plain `go test` outside make).
func ctl(t *testing.T) string {
	t.Helper()
	p := os.Getenv("OKPHOTOS_CTL")
	if p == "" {
		t.Skip("OKPHOTOS_CTL is not set; run through `make test`")
	}
	return p
}

func runCtl(t *testing.T, args ...string) (stdout, stderr []byte, exit int) {
	t.Helper()
	cmd := exec.Command(ctl(t), args...)
	var out, errb bytes.Buffer
	cmd.Stdout, cmd.Stderr = &out, &errb
	err := cmd.Run()
	var ee *exec.ExitError
	switch {
	case err == nil:
	case errors.As(err, &ee):
		exit = ee.ExitCode()
	default:
		t.Fatal(err)
	}
	return out.Bytes(), errb.Bytes(), exit
}

// The CLI and the cgo bridge are two fronts of one library: they report the same identity and
// render the same pixels (docs/PIPELINE.md section 10).
func TestCtlMatchesBridge(t *testing.T) {
	out, _, exit := runCtl(t, "version")
	if exit != 0 {
		t.Fatalf("version: exit %d", exit)
	}
	var v struct {
		Version string   `json:"version"`
		ABI     int      `json:"abi"`
		Caps    []string `json:"caps"`
	}
	if err := json.Unmarshal(out, &v); err != nil {
		t.Fatalf("version output %q: %v", out, err)
	}
	if v.Version != Version() || v.ABI != ABI() || len(v.Caps) != len(Capabilities()) {
		t.Fatalf("okphotoctl reports %+v, the bridge %s abi %d %v", v, Version(), ABI(), Capabilities())
	}

	params := `{"exposure":-0.5,"rotate":90,"crop":{"x":0.1,"y":0,"w":0.8,"h":1}}`
	frame := filepath.Join(t.TempDir(), "chart.rgba")
	out, errOut, exit := runCtl(t, "render", "synthetic:480x320", "--params", params, "--format", "rgba8", "--out", frame)
	if exit != 0 {
		t.Fatalf("render: exit %d: %s", exit, errOut)
	}
	var r struct {
		Width  int    `json:"width"`
		Height int    `json:"height"`
		Format string `json:"format"`
	}
	if err := json.Unmarshal(out, &r); err != nil {
		t.Fatalf("render output %q: %v", out, err)
	}
	ctx, err := NewContext()
	if err != nil {
		t.Fatal(err)
	}
	defer ctx.Close()
	pix, w, h, err := ctx.RenderChart(480, 320, []byte(params))
	if err != nil {
		t.Fatal(err)
	}
	if r.Width != w || r.Height != h || r.Format != "rgba8" {
		t.Fatalf("okphotoctl rendered %dx%d %s, the bridge %dx%d", r.Width, r.Height, r.Format, w, h)
	}
	// Compared with the golden-diff library, the way golden tests of real renders do it.
	st, err := golden.CompareFiles(frame, frame, golden.Options{})
	if err == nil {
		t.Fatalf("a headerless frame must need a geometry, got stats %+v", st)
	}
	fromCtl, err := os.ReadFile(frame)
	if err != nil {
		t.Fatal(err)
	}
	ctlImg, err := golden.FromRGBA8(fromCtl, w, h)
	if err != nil {
		t.Fatal(err)
	}
	bridgeImg, err := golden.FromRGBA8(pix, w, h)
	if err != nil {
		t.Fatal(err)
	}
	st, err = golden.Compare(ctlImg, bridgeImg)
	if err != nil {
		t.Fatal(err)
	}
	if !st.Exact {
		t.Fatalf("CLI and bridge frames differ: %d pixels, max abs %v", st.DiffPixels, st.MaxAbs)
	}
}

// Errors are JSON on stderr with exit status 3; usage errors exit 2 (docs/PIPELINE.md 10).
func TestCtlErrors(t *testing.T) {
	type cliErr struct {
		Error   string `json:"error"`
		Message string `json:"message"`
		Field   string `json:"field"`
	}
	for _, c := range []struct {
		name  string
		args  []string
		exit  int
		code  string
		field string
	}{
		{"bad params", []string{"params", "check", `{"exposure":9}`}, 3, "params", "exposure"},
		{"unknown key", []string{"params", "check", `{"wb":{"kelvin":1}}`}, 3, "params", "wb.kelvin"},
		{"bad synthetic size", []string{"meta", "synthetic:4x4"}, 3, "invalid", ""},
		{"file open is a stub or a real error", []string{"meta", "/nonexistent/x.dng"}, 3, "", ""},
		{"no preview on the chart", []string{"preview", "synthetic:64x64", "--out", filepath.Join(t.TempDir(), "p.jpg")}, 3, "not_found", ""},
	} {
		t.Run(c.name, func(t *testing.T) {
			_, errOut, exit := runCtl(t, c.args...)
			var e cliErr
			if err := json.Unmarshal(errOut, &e); err != nil {
				t.Fatalf("stderr is not JSON: %q", errOut)
			}
			if exit != c.exit || e.Message == "" || (c.code != "" && e.Error != c.code) || e.Field != c.field {
				t.Fatalf("exit %d, error %+v; want exit %d code %q field %q", exit, e, c.exit, c.code, c.field)
			}
		})
	}
	for _, args := range [][]string{{}, {"nope"}, {"render", "synthetic:64x64"}, {"render", "synthetic:64x64", "--out", "x", "--scale", "9"}} {
		if _, _, exit := runCtl(t, args...); exit != 2 {
			t.Errorf("okphotoctl %v: exit %d, want 2", args, exit)
		}
	}
	out, _, exit := runCtl(t, "params", "check", ` {"exposure": 1.0, "v": 1} `)
	if exit != 0 || string(bytes.TrimSpace(out)) != `{"v":1,"exposure":1}` {
		t.Errorf("params check: exit %d, %q", exit, out)
	}
	out, _, exit = runCtl(t, "params", "default")
	if exit != 0 || !bytes.Equal(bytes.TrimSpace(out), DefaultParams()) {
		t.Errorf("params default differs from the bridge: %q", out)
	}
}
