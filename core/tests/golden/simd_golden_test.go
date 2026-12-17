package rendergolden

// SIMD against the scalar reference on the goldens (WP-A6). Every case of TestRenderGolden
// (the chart, stages 7-13) and of TestBaseGolden (a synthetic DNG, stages 1-13 at every scale)
// is rendered twice by okphotoctl: as the library runs by default (the CPU's SIMD kernels on
// the worker pool) and with OKPHOTOS_SIMD=scalar (the scalar reference kernels). The scalar
// render must match the golden as the default one does, and the two renders may differ by at
// most one 8-bit code (docs/PIPELINE.md section 7). WP-A6's kernels are bit-identical to the
// scalar ones (core/src/pipeline/stages.h), and on x86-64, where the scalar files are plain
// IEEE arithmetic, the test requires that: zero differing values.

import (
	"bytes"
	"os"
	"os/exec"
	"path/filepath"
	"runtime"
	"testing"

	"okphotos/core/tests/helpers/golden"
)

// renderWith runs `okphotoctl render` with extra environment variables.
func renderWith(t *testing.T, env []string, args ...string) {
	t.Helper()
	cmd := exec.Command(ctl(t), append([]string{"render"}, args...)...)
	cmd.Env = append(os.Environ(), env...)
	var stderr bytes.Buffer
	cmd.Stderr = &stderr
	if err := cmd.Run(); err != nil {
		t.Fatalf("okphotoctl render %v (%v): %v: %s", args, env, err, stderr.Bytes())
	}
}

// sameWithin compares two renders value by value: the number of values that differ and the
// largest difference in 8-bit codes (16-bit values are divided by 257).
func sameWithin(t *testing.T, a, b *golden.Image) (differing int, worst float64) {
	t.Helper()
	if a.Width != b.Width || a.Height != b.Height || a.Channels != b.Channels || a.Depth != b.Depth || len(a.Pix) != len(b.Pix) {
		t.Fatalf("SIMD render %dx%dx%d/%d, scalar render %dx%dx%d/%d", a.Width, a.Height, a.Channels, a.Depth, b.Width, b.Height,
			b.Channels, b.Depth)
	}
	unit := 1.0
	if a.Depth == 16 {
		unit = 257
	}
	for i := range a.Pix {
		d := float64(a.Pix[i]) - float64(b.Pix[i])
		if d < 0 {
			d = -d
		}
		if d > 0 {
			differing++
		}
		if d/unit > worst {
			worst = d / unit
		}
	}
	return differing, worst
}

func checkSIMDScalar(t *testing.T, name string, simd, scalar *golden.Image) {
	t.Helper()
	n, worst := sameWithin(t, simd, scalar)
	if worst > 1 {
		t.Errorf("%s: SIMD and scalar renders differ by %.2f 8-bit codes (%d values); the contract allows 1", name, worst, n)
	}
	if runtime.GOARCH == "amd64" && n != 0 {
		t.Errorf("%s: %d values differ between the SIMD and the scalar render; on x86-64 the kernels are bit-identical", name, n)
	}
}

func TestRenderGoldenSIMDvsScalar(t *testing.T) {
	dir := goldenDir(t)
	tmp := t.TempDir()
	if v := os.Getenv(golden.UpdateEnv); v != "" && v != "0" {
		t.Skip("goldens are being written")
	}
	for _, c := range cases {
		t.Run(c.name, func(t *testing.T) {
			var img [2]*golden.Image
			for k, env := range [][]string{nil, {"OKPHOTOS_SIMD=scalar"}} {
				frame := filepath.Join(tmp, c.name+[]string{"-simd", "-scalar"}[k]+".ppm")
				renderWith(t, env, source, "--scale", scale, "--params", c.params, "--format", "ppm", "--out", frame)
				var err error
				if img[k], err = golden.Load(frame); err != nil {
					t.Fatal(err)
				}
			}
			if err := golden.CompareImage(img[1], filepath.Join(dir, c.name+".png"), tolerance); err != nil {
				t.Errorf("scalar render against the golden: %v", err)
			}
			checkSIMDScalar(t, c.name, img[0], img[1])
		})
	}
}

func TestBaseGoldenSIMDvsScalar(t *testing.T) {
	dir := baseGoldenDir(t)
	tmp := t.TempDir()
	if v := os.Getenv(golden.UpdateEnv); v != "" && v != "0" {
		t.Skip("goldens are being written")
	}
	dng := filepath.Join(tmp, "chart.dng")
	writeChartDNG(t, dng)
	for _, c := range baseCases {
		t.Run(c.name, func(t *testing.T) {
			var img [2]*golden.Image
			for k, env := range [][]string{nil, {"OKPHOTOS_SIMD=scalar"}} {
				frame := filepath.Join(tmp, c.name+[]string{"-simd.", "-scalar."}[k]+c.format)
				args := append([]string{dng, "--params", c.params, "--format", c.format, "--out", frame, "--scale", c.scale}, c.extra...)
				renderWith(t, env, args...)
				var err error
				if c.format == "rgb16" {
					// The size of the frame: the same command reports it; the base chart at scale 1.
					img[k], err = golden.LoadRaw(frame, golden.Geometry{Width: chartW, Height: chartH, Format: "rgb16"})
				} else {
					img[k], err = golden.Load(frame)
				}
				if err != nil {
					t.Fatal(err)
				}
			}
			tol := tolerance
			if c.format == "rgb16" {
				tol = golden.Tolerance{MaxAbs: 0.25, MeanDE: 0.05}
			}
			if err := golden.CompareImage(img[1], filepath.Join(dir, c.name+".png"), tol); err != nil {
				t.Errorf("scalar render against the golden: %v", err)
			}
			checkSIMDScalar(t, c.name, img[0], img[1])
		})
	}
}
