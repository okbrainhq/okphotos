package profinspect

// Sample tests of the camera profiles and the colour maths (WP-A3, docs/SAMPLES.md section 4),
// for every RAW file of the local sample set:
//
//   - TestSamplesProfileColour: the profile each file gets, the metadata JSON fields, a neutral
//     patch at the as-shot white through stages 3 and 6, the white-balance round trip at the
//     as-shot point, the as-shot multipliers against LibRaw, and the plausibility of the
//     reported temperature (against the camera's own colour-temperature table for the Sony
//     bodies, and against LibRaw's D65 white for all of them).
//   - TestSamplesProfileProvenance: every number of every checked-in profile against the
//     LibRaw oracle output of the sample it was dumped from, and against every other sample of
//     the same camera. With OKPHOTOS_PROFILE_DUMP set (`make profiles-verify`) each profile is
//     also dumped again with tools/profile-dump and compared byte for byte.
//
// Sample ids may be printed; file paths, names and photo data may not (PLAN 10.1).

import (
	"bytes"
	"encoding/json"
	"math"
	"os"
	"os/exec"
	"path/filepath"
	"sort"
	"testing"

	"okphotos/core/tests/ctinspect"
	"okphotos/core/tests/helpers/samples"
)

// Tolerances, stated once (the same as core/tests/test_profile.c):
const (
	// |R-G|, |B-G| of a camera grey at the as-shot white after stages 3 and 6, relative to G.
	neutralTolDouble  = 1e-12 // double precision
	neutralTolFloat32 = 1e-6  // float32, as the pipeline computes; far below one 16-bit code (1.5e-5)
	// multipliers -> temp / tint -> multipliers at the as-shot point, relative.
	roundTripTol = 1e-9
	// Camera-labelled colour temperature against ours, relative (see checkSonyTable).
	cameraScaleTol = 0.13
)

var profileOfBody = map[string]string{
	"q2":      "leica_q2",
	"a7c2":    "sony_ilce-7cm2",
	"a7m4":    "sony_ilce-7m4",
	"rx100m7": "sony_dsc-rx100m7",
}

type metaJSON struct {
	Model   *string `json:"model"`
	Profile *string `json:"profile"`
	WB      *struct {
		Temp float64 `json:"temp"`
		Tint float64 `json:"tint"`
	} `json:"wb_as_shot"`
	Raw *struct {
		Black []float64 `json:"black"`
		White float64   `json:"white"`
	} `json:"raw"`
	Developable bool    `json:"developable"`
	Reason      *string `json:"reason"`
	Truncated   bool    `json:"truncated"`
}

type oracleJSON struct {
	LibRaw    string      `json:"libraw_version"`
	Black     float64     `json:"black"`
	CBlack    []float64   `json:"cblack"`
	Maximum   float64     `json:"maximum"`
	LinearMax []float64   `json:"linear_max"`
	CamMul    []float64   `json:"cam_mul"`
	PreMul    []float64   `json:"pre_mul"`
	CamXYZ    [][]float64 `json:"cam_xyz"`
	DNG       string      `json:"dng_version"`
	Illum1    int         `json:"dng_illuminant_1"`
	Illum2    int         `json:"dng_illuminant_2"`
	CM1       [][]float64 `json:"dng_color_matrix_1"`
	CM2       [][]float64 `json:"dng_color_matrix_2"`
	FM1       [][]float64 `json:"dng_forward_matrix_1"`
	FM2       [][]float64 `json:"dng_forward_matrix_2"`
	Baseline  *float64    `json:"dng_baseline_exposure"`
}

type provenance struct {
	SHA256   string `json:"sample_sha256"`
	SampleID string `json:"sample_id"`
	Tool     string `json:"tool"`
	LibRaw   string `json:"libraw"`
	Source   string `json:"source"`
	Date     string `json:"date"`
}

type profileJSON struct {
	Format string   `json:"format"`
	ID     string   `json:"id"`
	Name   string   `json:"name"`
	Models []string `json:"models"`
	Color  struct {
		PreferFile bool `json:"prefer_file"`
		Matrices   []struct {
			Illuminant int        `json:"illuminant"`
			CM         []float64  `json:"color_matrix"`
			FM         []float64  `json:"forward_matrix"`
			Provenance provenance `json:"provenance"`
		} `json:"matrices"`
	} `json:"color"`
	Levels struct {
		Black      []float64  `json:"black"`
		White      float64    `json:"white"`
		LinearMax  []float64  `json:"linear_max"`
		Provenance provenance `json:"provenance"`
	} `json:"levels"`
	Look struct {
		Baseline *struct {
			EV         float64    `json:"ev"`
			Provenance provenance `json:"provenance"`
		} `json:"baseline_exposure"`
		ToneCurve string `json:"tone_curve"`
	} `json:"look"`
	WBRef *struct {
		Points []struct {
			Kelvin float64   `json:"kelvin"`
			Mul    []float64 `json:"mul"`
		} `json:"points"`
		Provenance provenance `json:"provenance"`
	} `json:"wb_reference"`
}

const profilesDir = "../../../profiles"

func loadProfiles(t *testing.T) map[string]*profileJSON {
	t.Helper()
	files, err := filepath.Glob(filepath.Join(profilesDir, "*.json"))
	if err != nil || len(files) == 0 {
		t.Fatalf("no profiles in %s: %v", profilesDir, err)
	}
	out := map[string]*profileJSON{}
	for _, f := range files {
		b, err := os.ReadFile(f)
		if err != nil {
			t.Fatal(err)
		}
		var p profileJSON
		dec := json.NewDecoder(bytes.NewReader(b))
		dec.DisallowUnknownFields()
		if err := dec.Decode(&p); err != nil {
			t.Fatalf("%s: %v", filepath.Base(f), err)
		}
		if p.ID+".json" != filepath.Base(f) {
			t.Errorf("%s holds the id %q", filepath.Base(f), p.ID)
		}
		out[p.ID] = &p
	}
	return out
}

func oracle(t *testing.T, set *samples.Set, s samples.Sample) *oracleJSON {
	t.Helper()
	b, err := set.OracleJSON(s)
	if err != nil {
		t.Fatalf("oracle: %v", err)
	}
	var o oracleJSON
	if err := json.Unmarshal(b, &o); err != nil {
		t.Fatalf("oracle JSON: %v", err)
	}
	return &o
}

func meta(t *testing.T, path string) *metaJSON {
	t.Helper()
	ctl := os.Getenv("OKPHOTOS_CTL")
	if ctl == "" {
		t.Skip("OKPHOTOS_CTL is not set; run through `make test-samples`")
	}
	out, err := exec.Command(ctl, "meta", path).Output()
	if err != nil {
		t.Fatalf("okphotoctl meta failed: %v", err)
	}
	var m metaJSON
	if err := json.Unmarshal(out, &m); err != nil {
		t.Fatalf("meta output does not parse: %v", err)
	}
	return &m
}

// f32 reports whether two numbers are the same float32 (LibRaw holds matrices as float, the
// oracle prints them with 9 digits, the profile with the shortest decimal).
func f32(a, b float64) bool { return float32(a) == float32(b) }

func rel(a, b float64) float64 { return math.Abs(a/b - 1) }

func flat3(m [][]float64) []float64 {
	var out []float64
	for i := 0; i < 3 && i < len(m); i++ {
		out = append(out, m[i][:3]...)
	}
	return out
}

func sameF32(a, b []float64) bool {
	if len(a) != len(b) || len(a) == 0 {
		return false
	}
	for i := range a {
		if !f32(a[i], b[i]) {
			return false
		}
	}
	return true
}

// oracleBlack is the black level per position of the 2 x 2 CFA at the visible origin, composed
// as LibRaw does: black + cblack[colour] + the repeating pattern that starts at cblack[6]. All
// four v1 bodies have one level for all four positions, which the test also asserts.
func oracleBlack(o *oracleJSON) (float64, bool) {
	b := o.Black
	uniform := true
	if len(o.CBlack) >= 4 {
		for i := 1; i < 4; i++ {
			uniform = uniform && o.CBlack[i] == o.CBlack[0]
		}
		b += o.CBlack[0]
	}
	if len(o.CBlack) > 6 {
		for _, v := range o.CBlack[7:] {
			uniform = uniform && v == o.CBlack[6]
		}
		b += o.CBlack[6]
	}
	return b, uniform
}

func TestSamplesProfileColour(t *testing.T) {
	set := samples.Open(t)
	profiles := loadProfiles(t)
	raws := set.Select(samples.Kind("raw"))
	checked := map[string]int{}
	for _, s := range raws {
		if s.Damaged == "empty" {
			continue
		}
		s := s
		t.Run(s.ID, func(t *testing.T) {
			want, ok := profileOfBody[s.Body]
			if !ok {
				t.Fatalf("no expected profile for body %q", s.Body)
			}
			prof := profiles[want]
			if prof == nil {
				t.Fatalf("profiles/%s.json is missing", want)
			}

			// Metadata JSON: the fields WP-A3 fills in.
			m := meta(t, s.Path)
			if m.Profile == nil || *m.Profile != want {
				t.Fatalf("profile = %v, want %q", m.Profile, want)
			}
			if m.WB == nil {
				t.Fatalf("wb_as_shot is null")
			}
			if s.Damaged == "" {
				if !m.Developable || m.Reason != nil {
					t.Errorf("developable %v reason %v, want true / null", m.Developable, m.Reason)
				}
			} else if m.Developable || m.Reason == nil || *m.Reason != "truncated" {
				t.Errorf("truncated file: developable %v reason %v", m.Developable, m.Reason)
			}

			r, err := Inspect(s.Path)
			if err != nil {
				t.Fatal(err)
			}
			if r.Profile != want || r.Generic || !r.WBFromFile {
				t.Fatalf("profile %q generic %v wb_from_file %v", r.Profile, r.Generic, r.WBFromFile)
			}
			if !f32(m.WB.Temp, r.Temp) || !f32(m.WB.Tint, r.Tint) {
				t.Errorf("wb_as_shot %v / %v, the core reports %v / %v", m.WB.Temp, m.WB.Tint, r.Temp, r.Tint)
			}
			// The reported pair is the exact white, held as float32 (none of the samples is
			// outside the parameter ranges).
			if !f32(r.Temp, r.ExactTemp) || !f32(r.Tint, r.ExactTint) {
				t.Errorf("reported %v / %v, exact %v / %v", r.Temp, r.Tint, r.ExactTemp, r.ExactTint)
			}

			// Matrices: the Q2 uses its file's own tags (two illuminants), the Sony bodies the
			// profile's single D65 matrix.
			if s.Body == "q2" {
				if !r.FileColor || r.N != 2 || r.Illuminants[0] != 17 || r.Illuminants[1] != 23 {
					t.Errorf("file_color %v n %d illuminants %v, want the file's A and D50 matrices", r.FileColor, r.N, r.Illuminants)
				}
			} else if r.FileColor || r.N != 1 || r.Illuminants[0] != 21 || !sameF32(r.CM0, prof.Color.Matrices[0].CM) {
				t.Errorf("file_color %v n %d illuminants %v, want the profile's D65 matrix", r.FileColor, r.N, r.Illuminants)
			}

			// A neutral patch stays neutral: camera grey at the as-shot white -> R = G = B.
			if r.NeutralErrD > neutralTolDouble || r.NeutralErrF > neutralTolFloat32 {
				t.Errorf("neutral patch off by %.2e (double) / %.2e (float32)", r.NeutralErrD, r.NeutralErrF)
			}
			// multipliers -> temp / tint -> multipliers at the as-shot point.
			if r.RoundTripRC != 0 || r.RoundTripMul > roundTripTol {
				t.Errorf("as-shot round trip: rc %d, multipliers off by %.2e", r.RoundTripRC, r.RoundTripMul)
			}
			// Stage 7 at the reported values is the identity, and continuous around it.
			if !r.Stage7Ident || r.Stage7Near > 1e-5 {
				t.Errorf("stage 7 at the as-shot values: identity %v, one float32 step away %.2e", r.Stage7Ident, r.Stage7Near)
			}

			// The oracle: LibRaw's view of the same file.
			o := oracle(t, set, s)
			if len(o.CamMul) < 4 || len(o.PreMul) < 3 {
				t.Fatalf("oracle has no white balance")
			}
			g := o.CamMul[1]
			if o.CamMul[3] > 0 {
				g = (o.CamMul[1] + o.CamMul[3]) / 2
			}
			// As-shot multipliers equal LibRaw's cam_mul (which is float32).
			if rel(r.WBMul[0], o.CamMul[0]/g) > 1e-6 || rel(r.WBMul[2], o.CamMul[2]/g) > 1e-6 || r.WBMul[1] != 1 {
				t.Errorf("multipliers %v, LibRaw cam_mul %v", r.WBMul, o.CamMul)
			}

			// Plausibility of the temperature.
			// 1. Photographs are taken in light between candle-lit interiors and open shade;
			// tints beyond +-80 do not occur even under fluorescent or LED light (the set's
			// extremes: 3425 .. 8351 K, tint -30 .. +63).
			if r.Temp < 2500 || r.Temp > 10000 || math.Abs(r.Tint) > 80 {
				t.Errorf("as-shot %0.f K, tint %.1f is not a plausible light", r.Temp, r.Tint)
			}
			// 2. LibRaw's pre_mul are its multipliers for D65, computed from its own matrix for
			// the camera. Through our model of the same camera they must come out as D65.
			// (LibRaw computes them while unpacking, so a truncated file has none.)
			havePre := o.PreMul[0] > 0 && o.PreMul[1] > 0 && o.PreMul[2] > 0
			if !havePre && s.Damaged == "" {
				t.Fatalf("oracle of an intact file has no pre_mul: %v", o.PreMul)
			}
			var dt, dtint float64
			if havePre {
				var err error
				if dt, dtint, err = TempOf(s.Path, o.PreMul[0], o.PreMul[1], o.PreMul[2]); err != nil {
					t.Fatal(err)
				}
			}
			if !havePre {
				// nothing to compare with
			} else if s.Body == "q2" {
				// LibRaw's matrix here is its built-in D65 one; ours are the two the camera wrote
				// into the file (A and D50). Two independent calibrations of one sensor: they agree
				// on where D65 is to 5 %, measured 6221 K / tint +3.7 for all Q2 samples.
				if rel(dt, 6504) > 0.05 || math.Abs(dtint-10) > 12 {
					t.Errorf("LibRaw's D65 white through the file's matrices: %.0f K, tint %.1f", dt, dtint)
				}
			} else if math.Abs(dt-6503.7) > 2 || math.Abs(dtint-9.8) > 0.5 {
				// The same matrix on both sides: D65 (0.3127, 0.3290) is 6503.7 K, tint +9.8 on
				// our scale, and LibRaw's 9-digit multipliers must land there.
				t.Errorf("LibRaw's D65 white through the profile matrix: %.1f K, tint %.2f", dt, dtint)
			}
			// 3. Sony: the camera's own colour-temperature table.
			if prof.WBRef != nil {
				checkSonyTable(t, prof, r)
			}

			// Levels: the file's tags, equal to LibRaw's, with linear_max from the profile.
			if s.Damaged == "" {
				ob, uniform := oracleBlack(o)
				if !uniform {
					t.Errorf("oracle black levels differ per CFA position: %v", o.CBlack)
				}
				for i := range r.Black {
					if r.Black[i] != ob {
						t.Errorf("black[%d] = %v, LibRaw %v", i, r.Black[i], ob)
					}
				}
				if r.White != o.Maximum || !r.BlackFromFile || !r.WhiteFromFile {
					t.Errorf("white %v (from file %v), LibRaw %v", r.White, r.WhiteFromFile, o.Maximum)
				}
				if len(o.LinearMax) == 4 && o.LinearMax[0] > 0 && r.LinearMax != math.Min(o.LinearMax[0], o.Maximum) {
					t.Errorf("linear_max %v, LibRaw %v", r.LinearMax, o.LinearMax)
				}
			}
			checked[s.Body]++
			t.Logf("%s: %.0f K, tint %+.1f; neutral %.1e / %.1e", want, r.Temp, r.Tint, r.NeutralErrD, r.NeutralErrF)
		})
	}
	for body := range profileOfBody {
		if checked[body] == 0 {
			t.Errorf("no sample of body %s was checked", body)
		}
	}
}

// checkSonyTable compares the as-shot temperature with the camera's own scale. A Sony file
// lists the multipliers the camera uses at 2500, 3200, 4500, 6000 and 8500 K (kept in the
// profile as wb_reference). Interpolating that table at the as-shot multipliers (in mired,
// along log R/B) gives the colour temperature the camera itself would name for this white
// balance. Ours must be within 13 % of it: the two scales differ by design (the maker's
// definition of the white at each temperature, one D65 matrix on our side), by +11 % at
// 2500 K falling to -5 % at 8500 K on these bodies (core/tests/test_profile.c).
func checkSonyTable(t *testing.T, prof *profileJSON, r *Report) {
	t.Helper()
	pts := prof.WBRef.Points
	x := math.Log(r.WBMul[0] / r.WBMul[2])
	xs := make([]float64, len(pts))
	for i, p := range pts {
		xs[i] = math.Log(p.Mul[0] / p.Mul[2])
	}
	if !sort.Float64sAreSorted(xs) {
		t.Fatalf("wb_reference of %s is not monotone in R/B", prof.ID)
	}
	if x < xs[0] || x > xs[len(xs)-1] {
		t.Logf("as-shot white balance lies outside the camera's table; not compared")
		return
	}
	i := sort.SearchFloat64s(xs, x)
	if i == 0 {
		i = 1
	}
	f := (x - xs[i-1]) / (xs[i] - xs[i-1])
	mired := (1-f)*1e6/pts[i-1].Kelvin + f*1e6/pts[i].Kelvin
	camera := 1e6 / mired
	if rel(r.Temp, camera) > cameraScaleTol {
		t.Errorf("as-shot %.0f K, the camera's own table says %.0f K", r.Temp, camera)
	}
}

func TestSamplesProfileProvenance(t *testing.T) {
	set := samples.Open(t)
	profiles := loadProfiles(t)
	if len(profiles) != len(profileOfBody) {
		t.Errorf("%d profiles, want %d", len(profiles), len(profileOfBody))
	}
	bySHA := map[string]samples.Sample{}
	for _, s := range set.Select(samples.Kind("raw"), samples.Intact()) {
		bySHA[s.SHA256] = s
	}
	dumpTool := os.Getenv("OKPHOTOS_PROFILE_DUMP")
	if dumpTool == "" {
		t.Log("OKPHOTOS_PROFILE_DUMP is not set: profiles are checked against the recorded LibRaw oracle output only; `make profiles-verify` also dumps them again")
	}

	for body, id := range profileOfBody {
		body, p := body, profiles[id]
		if p == nil {
			t.Errorf("profiles/%s.json is missing", id)
			continue
		}
		t.Run(id, func(t *testing.T) {
			// One sample is the source of every number of the profile.
			sha := p.Levels.Provenance.SHA256
			src, ok := bySHA[sha]
			if !ok {
				t.Fatalf("the source sample of the profile (sha256 %s...) is not in the sample set", sha[:12])
			}
			if src.Body != body || src.ID != p.Levels.Provenance.SampleID {
				t.Errorf("source sample is %s (%s), the profile says %q", src.ID, src.Body, p.Levels.Provenance.SampleID)
			}
			if len(p.Models) != 1 || p.Models[0] != src.Model {
				t.Errorf("models %v, the sample's model string is %q", p.Models, src.Model)
			}
			provs := []provenance{p.Levels.Provenance}
			for _, m := range p.Color.Matrices {
				provs = append(provs, m.Provenance)
			}
			if p.Look.Baseline != nil {
				provs = append(provs, p.Look.Baseline.Provenance)
			}
			if p.WBRef != nil {
				provs = append(provs, p.WBRef.Provenance)
			}
			o := oracle(t, set, src)
			for _, pv := range provs {
				if pv.SHA256 != sha || pv.Tool != "profile-dump/1" || pv.LibRaw != o.LibRaw || pv.Source == "" || len(pv.Date) != 10 {
					t.Errorf("provenance record %+v: want one sample, tool profile-dump/1, LibRaw %s", pv, o.LibRaw)
				}
			}

			// Every sample of the body, the source first: what LibRaw recorded for it is what
			// the profile holds. So the profile describes the camera, not one file.
			all := append([]samples.Sample{src}, set.Select(samples.Kind("raw"), samples.Body(body), samples.Decodable())...)
			for _, s := range all {
				so := oracle(t, set, s)
				if so.DNG != "" {
					want := [][]float64{flat3(so.CM1), flat3(so.CM2)}
					ill := []int{so.Illum1, so.Illum2}
					if len(p.Color.Matrices) != 2 || !p.Color.PreferFile {
						t.Fatalf("a DNG camera needs two matrices and prefer_file")
					}
					for k, m := range p.Color.Matrices {
						if m.Illuminant != ill[k] || !sameF32(m.CM, want[k]) {
							t.Errorf("%s: ColorMatrix%d / illuminant %d differ from the profile (illuminant %d)", s.ID, k+1, ill[k], m.Illuminant)
						}
						// no ForwardMatrix in the file (all zero in LibRaw), none in the profile
						fm := flat3([][][]float64{so.FM1, so.FM2}[k])
						zero := true
						for _, v := range fm {
							zero = zero && v == 0
						}
						if zero != (m.FM == nil) {
							t.Errorf("%s: ForwardMatrix%d presence differs from the profile", s.ID, k+1)
						}
					}
					if p.Look.Baseline == nil || so.Baseline == nil || !f32(p.Look.Baseline.EV, *so.Baseline) {
						t.Errorf("%s: BaselineExposure differs from the profile", s.ID)
					}
					// And the container parser reads the same tags from the file itself.
					raw, err := ctinspect.Dump(s.Path)
					if err != nil {
						t.Fatal(err)
					}
					var d struct {
						Color struct {
							Illuminants []int     `json:"illuminants"`
							CM1         []float64 `json:"color_matrix_1"`
							CM2         []float64 `json:"color_matrix_2"`
							FM1         []float64 `json:"forward_matrix_1"`
						} `json:"color"`
					}
					if err := json.Unmarshal(raw, &d); err != nil {
						t.Fatal(err)
					}
					if !sameF32(d.Color.CM1, p.Color.Matrices[0].CM) || !sameF32(d.Color.CM2, p.Color.Matrices[1].CM) ||
						d.Color.Illuminants[0] != 17 || d.Color.Illuminants[1] != 23 || d.Color.FM1 != nil {
						t.Errorf("%s: the file's DNG colour tags differ from the profile's fallbacks", s.ID)
					}
				} else {
					if len(p.Color.Matrices) != 1 || p.Color.PreferFile || p.Color.Matrices[0].Illuminant != 21 ||
						p.Color.Matrices[0].FM != nil || !sameF32(p.Color.Matrices[0].CM, flat3(so.CamXYZ)) {
						t.Errorf("%s: LibRaw cam_xyz differs from the profile matrix", s.ID)
					}
					if p.Look.Baseline != nil {
						t.Errorf("a non-DNG profile carries a baseline exposure")
					}
				}
				ob, uniform := oracleBlack(so)
				for _, b := range p.Levels.Black {
					if b != ob || !uniform {
						t.Errorf("%s: black %v, the profile holds %v", s.ID, ob, p.Levels.Black)
						break
					}
				}
				if p.Levels.White != so.Maximum || !sameF32(p.Levels.LinearMax, so.LinearMax) {
					t.Errorf("%s: white %v linear_max %v, the profile holds %v / %v", s.ID, so.Maximum, so.LinearMax, p.Levels.White, p.Levels.LinearMax)
				}
			}
			if p.Look.ToneCurve != "standard" {
				t.Errorf("tone_curve %q", p.Look.ToneCurve)
			}
			if (p.WBRef != nil) != (body != "q2") {
				t.Errorf("wb_reference present: %v", p.WBRef != nil)
			}

			// With the tool at hand: the checked-in file is exactly what it writes today.
			if dumpTool != "" {
				pv := p.Levels.Provenance
				out, err := exec.Command(dumpTool, "--id", p.ID, "--name", p.Name, "--sample-id", pv.SampleID, "--date", pv.Date, src.Path).Output()
				if err != nil {
					t.Fatalf("profile-dump failed: %v", err)
				}
				have, err := os.ReadFile(filepath.Join(profilesDir, p.ID+".json"))
				if err != nil {
					t.Fatal(err)
				}
				if !bytes.Equal(out, have) {
					t.Errorf("profiles/%s.json is not what profile-dump writes for its source sample", p.ID)
				}
			}
		})
	}
}
