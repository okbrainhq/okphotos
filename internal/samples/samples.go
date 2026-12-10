// Package samples gives tests access to the local RAW sample set (docs/SAMPLES.md).
//
// The set lives outside git, in the directory named by OKPHOTOS_SAMPLES, and is described by
// manifest.json in the format "okphotos-samples/1" that tools/corpus writes (WP-S0). Tests that
// need it are named TestSamples* and start with samples.Open(t):
//
//	func TestSamplesDecodeMatchesOracle(t *testing.T) {
//	    set := samples.Open(t)
//	    for _, s := range set.Select(samples.Kind("raw"), samples.Intact()) {
//	        t.Run(s.ID, func(t *testing.T) { ... s.Path ... s.CFASHA256 ... })
//	    }
//	}
//
// `make test` leaves OKPHOTOS_SAMPLES unset, so these tests skip there. `make test-samples`
// sets it; with STRICT=1 a missing set is a failure instead of a skip.
//
// The samples are private photos. Tests may print sample ids (they describe why a file was
// picked) but never Sample.Source, and nothing read from the set may be written into the
// repository.
package samples

import (
	"os"
	"path/filepath"
	"testing"

	"okphotos/tools/corpus/manifest"
)

// Environment variables read by this package.
const (
	EnvDir    = "OKPHOTOS_SAMPLES"        // the sample directory
	EnvStrict = "OKPHOTOS_SAMPLES_STRICT" // "1": a missing set fails instead of skipping
	EnvUpdate = "OKPHOTOS_UPDATE_GOLDEN"  // "1": golden files are rewritten (internal/golden)
)

// Strict reports whether a missing sample set must fail the test.
func Strict() bool { return os.Getenv(EnvStrict) == "1" }

// Set is an opened sample set.
type Set struct {
	Dir      string // absolute path of the sample directory
	Manifest *manifest.Manifest
}

// Sample is one file of the set with its absolute path.
type Sample struct {
	manifest.Sample
	Path string
}

// Load opens the set in dir. It returns an error that satisfies os.IsNotExist when the
// directory has no manifest.
func Load(dir string) (*Set, error) {
	abs, err := filepath.Abs(dir)
	if err != nil {
		return nil, err
	}
	m, err := manifest.Load(filepath.Join(abs, "manifest.json"))
	if err != nil {
		return nil, err
	}
	return &Set{Dir: abs, Manifest: m}, nil
}

// Open returns the sample set for a test. Without a set it skips the test, or fails it in
// strict mode. A manifest that exists but cannot be read always fails.
func Open(t testing.TB) *Set {
	t.Helper()
	dir := os.Getenv(EnvDir)
	if dir == "" {
		if Strict() {
			t.Fatalf("samples: %s is not set (strict mode)", EnvDir)
		}
		t.Skipf("samples: %s is not set; run `make test-samples`", EnvDir)
	}
	set, err := Load(dir)
	if err != nil {
		if os.IsNotExist(err) && !Strict() {
			t.Skipf("samples: no manifest.json in %s; build the set with tools/corpus", dir)
		}
		t.Fatalf("samples: %v", err)
	}
	return set
}

// A Filter selects samples.
type Filter func(*manifest.Sample) bool

// Kind selects by kind: "raw", "jpeg" or "tiff".
func Kind(kind string) Filter { return func(s *manifest.Sample) bool { return s.Kind == kind } }

// Body selects RAW samples of one camera: "q2", "a7c2", "rx100m7" or "a7m4".
func Body(body string) Filter { return func(s *manifest.Sample) bool { return s.Body == body } }

// Role selects samples picked for a reason: "iso-spread", "focal-spread", "overexposed",
// "crop-mode", "sony-lens-params", "truncated", "zero-length", "raw+jpeg", "tiff-scan", "probe".
func Role(role string) Filter {
	return func(s *manifest.Sample) bool {
		for _, r := range s.Roles {
			if r == role {
				return true
			}
		}
		return false
	}
}

// Intact selects files that are neither empty nor truncated.
func Intact() Filter { return func(s *manifest.Sample) bool { return s.Damaged == "" } }

// Damaged selects empty and truncated files.
func Damaged() Filter { return func(s *manifest.Sample) bool { return s.Damaged != "" } }

// Decodable selects RAW samples that the LibRaw oracle decoded, which are the ones with a CFA
// hash to compare against.
func Decodable() Filter {
	return func(s *manifest.Sample) bool { return s.Decodable != nil && *s.Decodable && s.CFASHA256 != "" }
}

// Select returns the samples that pass every filter, in manifest order.
func (set *Set) Select(filters ...Filter) []Sample {
	var out []Sample
next:
	for i := range set.Manifest.Samples {
		s := &set.Manifest.Samples[i]
		for _, f := range filters {
			if !f(s) {
				continue next
			}
		}
		out = append(out, Sample{Sample: *s, Path: set.Path(s.File)})
	}
	return out
}

// Path turns a manifest path ("set/q2/q2-iso3200.DNG") into an absolute one.
func (set *Set) Path(rel string) string { return filepath.Join(set.Dir, filepath.FromSlash(rel)) }

// OracleJSON returns the LibRaw oracle output recorded beside a RAW sample ("okcorpus-oracle/1",
// tools/corpus/README.md): sizes, CFA layout, levels, white balance, matrices and the CFA hashes.
func (set *Set) OracleJSON(s Sample) ([]byte, error) {
	if s.OracleFile == "" {
		return nil, os.ErrNotExist
	}
	return os.ReadFile(set.Path(s.OracleFile))
}

// GoldenPath is where a golden image for one sample and test case lives:
// <samples>/golden/<sample id>/<name>. Ids are unique among RAW samples (the JPEG half of a
// RAW+JPEG pair shares the id of its RAW, and is never rendered). Golden files are derived from private photos, so they
// stay in the sample directory, never in git. internal/golden writes them when
// OKPHOTOS_UPDATE_GOLDEN=1.
func (set *Set) GoldenPath(sampleID, name string) string {
	return filepath.Join(set.Dir, "golden", sampleID, name)
}
