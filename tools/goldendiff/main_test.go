package main

import (
	"bytes"
	"encoding/json"
	"fmt"
	"os"
	"path/filepath"
	"strings"
	"testing"

	"okphotos/core/tests/helpers/golden"
)

// fixtures writes a.ppm, b.ppm (one sample off by `delta`), a.raw (rgb8, same
// pixels as a.ppm) and small.ppm (another size) into a temp dir.
func fixtures(t *testing.T, delta int) string {
	t.Helper()
	dir := t.TempDir()
	const w, h = 8, 6
	pix := make([]byte, w*h*3)
	for i := range pix {
		pix[i] = byte(60 + i%120)
	}
	ppm := func(name string, w, h int, p []byte) {
		data := append([]byte(fmt.Sprintf("P6\n%d %d\n255\n", w, h)), p...)
		if err := os.WriteFile(filepath.Join(dir, name), data, 0o644); err != nil {
			t.Fatal(err)
		}
	}
	ppm("a.ppm", w, h, pix)
	if err := os.WriteFile(filepath.Join(dir, "a.raw"), pix, 0o644); err != nil {
		t.Fatal(err)
	}
	other := append([]byte(nil), pix...)
	other[10] += byte(delta)
	ppm("b.ppm", w, h, other)
	ppm("small.ppm", 2, 2, pix[:12])
	return dir
}

func TestRunExitCodes(t *testing.T) {
	dir := fixtures(t, 3)
	p := func(name string) string { return filepath.Join(dir, name) }
	cases := []struct {
		name string
		args []string
		want int
		out  string // substring expected on stdout
		errs string // substring expected on stderr
	}{
		{"identical, default exact", []string{p("a.ppm"), p("a.ppm")}, 0, "PASS", ""},
		{"different, default exact", []string{p("a.ppm"), p("b.ppm")}, 1, "FAIL: not exact", ""},
		{"explicit exact", []string{"--exact", p("a.ppm"), p("b.ppm")}, 1, "FAIL", ""},
		{"max-abs passes", []string{"--max-abs", "3", p("a.ppm"), p("b.ppm")}, 0, "PASS", ""},
		{"max-abs fails", []string{"--max-abs", "2", p("a.ppm"), p("b.ppm")}, 1, "max abs 3 > 2", ""},
		{"max-abs 0 means exact", []string{"--max-abs", "0", p("a.ppm"), p("b.ppm")}, 1, "not exact", ""},
		{"single dash and = form", []string{"-max-abs=3", p("a.ppm"), p("b.ppm")}, 0, "PASS", ""},
		{"flags after files", []string{p("a.ppm"), p("b.ppm"), "--max-abs", "3"}, 0, "PASS", ""},
		{"flags between files", []string{p("a.ppm"), "--max-de", "50", p("b.ppm")}, 0, "PASS", ""},
		{"mean-abs fails", []string{"--mean-abs", "0.001", p("a.ppm"), p("b.ppm")}, 1, "mean abs", ""},
		{"min-psnr passes", []string{"--min-psnr", "30", p("a.ppm"), p("b.ppm")}, 0, "PASS", ""},
		{"min-psnr fails", []string{"--min-psnr", "90", p("a.ppm"), p("b.ppm")}, 1, "psnr", ""},
		{"mean-de fails", []string{"--mean-de", "0.0001", p("a.ppm"), p("b.ppm")}, 1, "mean deltaE", ""},
		{"max-de fails", []string{"--max-de", "0.01", p("a.ppm"), p("b.ppm")}, 1, "max deltaE", ""},
		{"p99-de passes", []string{"--p99-de", "4", p("a.ppm"), p("b.ppm")}, 0, "PASS", ""},
		{"p99-de fails", []string{"--p99-de", "0.5", p("a.ppm"), p("b.ppm")}, 1, "p99 deltaE", ""},
		{"raw via --raw", []string{"--raw", "8x6:rgb8", p("a.raw"), p("a.ppm")}, 0, "PASS", ""},
		{"raw via --raw-a", []string{"--raw-a", "8x6:rgb8", p("a.raw"), p("b.ppm")}, 1, "FAIL", ""},
		{"raw via --raw-b", []string{"--raw-b", "8x6:rgb8", p("a.ppm"), p("a.raw")}, 0, "PASS", ""},
		{"raw without geometry", []string{p("a.raw"), p("a.ppm")}, 2, "", "needs a geometry"},
		{"raw with wrong geometry", []string{"--raw", "9x6:rgb8", p("a.raw"), p("a.ppm")}, 2, "", "needs"},
		{"bad geometry", []string{"--raw", "8by6", p("a.raw"), p("a.ppm")}, 2, "", "geometry"},
		{"size mismatch", []string{p("a.ppm"), p("small.ppm")}, 2, "", "sizes differ"},
		{"missing file", []string{p("a.ppm"), p("nope.png")}, 2, "", "nope.png"},
		{"one file", []string{p("a.ppm")}, 2, "", "want two files"},
		{"three files", []string{p("a.ppm"), p("a.ppm"), p("a.ppm")}, 2, "", "want two files"},
		{"unknown flag", []string{"--nope", p("a.ppm"), p("a.ppm")}, 2, "", "usage:"},
		{"negative tolerance", []string{"--max-abs", "-1", p("a.ppm"), p("a.ppm")}, 2, "", "negative"},
		{"help", []string{"--help"}, 0, "usage:", ""},
	}
	for _, c := range cases {
		var stdout, stderr bytes.Buffer
		got := run(c.args, &stdout, &stderr)
		if got != c.want {
			t.Errorf("%s: exit %d, want %d\nstdout: %s\nstderr: %s", c.name, got, c.want, stdout.String(), stderr.String())
			continue
		}
		if c.out != "" && !strings.Contains(stdout.String(), c.out) {
			t.Errorf("%s: stdout lacks %q:\n%s", c.name, c.out, stdout.String())
		}
		if c.errs != "" && !strings.Contains(stderr.String(), c.errs) {
			t.Errorf("%s: stderr lacks %q:\n%s", c.name, c.errs, stderr.String())
		}
	}
}

func TestRunJSONAndDiffOut(t *testing.T) {
	dir := fixtures(t, 3)
	a, b := filepath.Join(dir, "a.ppm"), filepath.Join(dir, "b.ppm")
	diff := filepath.Join(dir, "diff", "d.png")

	var stdout, stderr bytes.Buffer
	if code := run([]string{"--json", "--max-abs", "2", "--diff-out", diff, a, b}, &stdout, &stderr); code != 1 {
		t.Fatalf("exit %d, stderr %s", code, stderr.String())
	}
	var res result
	if err := json.Unmarshal(stdout.Bytes(), &res); err != nil {
		t.Fatalf("%v\n%s", err, stdout.String())
	}
	if res.Pass || len(res.Violations) != 1 || res.Stats.MaxAbs != 3 || res.Stats.DiffPixels != 1 ||
		res.Stats.Width != 8 || res.Stats.Height != 6 || res.A != a || res.B != b {
		t.Fatalf("result: %+v", res)
	}
	img, err := golden.Load(diff)
	if err != nil || img.Width != 8 || img.Height != 6 {
		t.Fatalf("diff image: %v", err)
	}

	stdout.Reset()
	if code := run([]string{"--json", a, a}, &stdout, &stderr); code != 0 {
		t.Fatalf("exit %d", code)
	}
	if !strings.Contains(stdout.String(), `"psnr": null`) || !strings.Contains(stdout.String(), `"violations": []`) ||
		!strings.Contains(stdout.String(), `"pass": true`) {
		t.Fatalf("json for identical images:\n%s", stdout.String())
	}
}
