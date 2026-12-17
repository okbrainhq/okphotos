package basecheck

// TestSamplesSIMDvsScalar (WP-A6): every intact RAW of the sample set, developed and rendered
// twice by okphotoctl, as the library runs by default (the CPU's SIMD kernels on the worker
// pool) and with OKPHOTOS_SIMD=scalar (the scalar reference kernels of stages 2-13): a scale-8
// preview with default params (8- and 16-bit), a 2048 px frame from the scale-4 base with
// every stage active, and a 512 x 512 window at 1:1 from the scale-1 tiles with every stage
// active. The two may differ by at most one 8-bit code (docs/PIPELINE.md section 7); on
// x86-64 the kernels are bit-identical to the scalar ones and the test requires zero
// differing values. Only sample ids and counts are printed (PLAN 10.1).

import (
	"bytes"
	"encoding/json"
	"fmt"
	"os"
	"os/exec"
	"path/filepath"
	"runtime"
	"testing"

	"okphotos/core/tests/helpers/golden"
	"okphotos/core/tests/helpers/samples"
)

const everything = `{"exposure":0.7,"wb":{"mode":"custom","temp":6500,"tint":10},"highlights":-50,"shadows":40,` +
	`"whites":10,"blacks":-10,"contrast":30,"curve":{"rgb":[[0,0],[0.3,0.25],[0.7,0.78],[1,1]],` +
	`"r":[[0,0],[1,0.95]],"g":null,"b":null},"vibrance":30,"saturation":15,` +
	`"hsl":{"h":[10,0,0,-20,0,0,0,0],"s":[0,20,0,0,0,30,0,0],"l":[0,0,0,10,0,-20,0,0]}}`

// renderEnv runs `okphotoctl render` with extra environment and loads the frame.
func renderEnv(t *testing.T, env []string, path, out, format string, args ...string) *golden.Image {
	t.Helper()
	all := append([]string{"render", path, "--out", out, "--format", format}, args...)
	cmd := exec.Command(ctl(t), all...)
	cmd.Env = append(os.Environ(), env...)
	var stdout, stderr bytes.Buffer
	cmd.Stdout, cmd.Stderr = &stdout, &stderr
	if err := cmd.Run(); err != nil {
		t.Fatalf("render %v (%v): %v: %s", args, env, err, stderr.Bytes())
	}
	var r struct {
		Width  int `json:"width"`
		Height int `json:"height"`
	}
	if err := json.Unmarshal(stdout.Bytes(), &r); err != nil {
		t.Fatalf("render output: %v", err)
	}
	var img *golden.Image
	var err error
	if format == "rgb16" {
		img, err = golden.LoadRaw(out, golden.Geometry{Width: r.Width, Height: r.Height, Format: "rgb16"})
	} else {
		img, err = golden.Load(out)
	}
	if err != nil {
		t.Fatal(err)
	}
	return img
}

func TestSamplesSIMDvsScalar(t *testing.T) {
	set := samples.Open(t)
	list := set.Select(samples.Kind("raw"), samples.Intact(), samples.Decodable())
	if len(list) == 0 {
		t.Fatal("no decodable RAW samples in the set")
	}
	var renders, values, differing int
	var worst float64
	perBody := map[string]int{}
	for _, s := range list {
		s := s
		t.Run(s.ID, func(t *testing.T) {
			tmp := t.TempDir()
			m := readMeta(t, s.Path)
			fw, fh := m.upright(1)
			vw, vh := 512/float64(fw), 512/float64(fh)
			centre := fmt.Sprintf("%.9f,%.9f,%.9f,%.9f", 0.5-vw/2, 0.5-vh/2, vw, vh)
			cases := []struct {
				name, format string
				args         []string
			}{
				{"s8-default", "ppm", []string{"--scale", "8"}},
				{"s8-default-16", "rgb16", []string{"--scale", "8"}},
				{"s4-everything-2048", "ppm", []string{"--scale", "4", "--params", everything, "--width", "2048"}},
				{"s1-everything-centre", "ppm", []string{"--scale", "1", "--params", everything, "--view", centre, "--width", "512", "--height", "512"}},
			}
			for _, c := range cases {
				simd := renderEnv(t, nil, s.Path, filepath.Join(tmp, c.name+"-simd"), c.format, c.args...)
				scalar := renderEnv(t, []string{"OKPHOTOS_SIMD=scalar"}, s.Path, filepath.Join(tmp, c.name+"-scalar"), c.format, c.args...)
				if simd.Width != scalar.Width || simd.Height != scalar.Height || len(simd.Pix) != len(scalar.Pix) {
					t.Fatalf("%s: SIMD %dx%d, scalar %dx%d", c.name, simd.Width, simd.Height, scalar.Width, scalar.Height)
				}
				unit := 1.0
				if simd.Depth == 16 {
					unit = 257
				}
				n, w := 0, 0.0
				for i := range simd.Pix {
					d := float64(simd.Pix[i]) - float64(scalar.Pix[i])
					if d < 0 {
						d = -d
					}
					if d > 0 {
						n++
					}
					if d/unit > w {
						w = d / unit
					}
				}
				renders++
				values += len(simd.Pix)
				differing += n
				if w > worst {
					worst = w
				}
				if w > 1 {
					t.Errorf("%s: SIMD and scalar differ by %.2f 8-bit codes (%d values); the contract allows 1", c.name, w, n)
				}
				if runtime.GOARCH == "amd64" && n != 0 {
					t.Errorf("%s: %d values differ between SIMD and scalar; on x86-64 the kernels are bit-identical", c.name, n)
				}
			}
			if !t.Failed() {
				perBody[s.Body]++
			}
		})
	}
	t.Logf("SIMD against scalar: %d renders of %d samples %v, %d output values, %d differ, largest difference %.2f codes",
		renders, len(list), perBody, values, differing, worst)
}
