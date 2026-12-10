package samples

import (
	"encoding/json"
	"os"
	"path/filepath"
	"strings"
	"testing"

	"okphotos/tools/corpus/manifest"
)

// writeSet builds a tiny synthetic sample set in a scratch directory.
func writeSet(t *testing.T) string {
	t.Helper()
	dir := t.TempDir()
	put := func(rel string, data []byte) (string, int64) {
		p := filepath.Join(dir, filepath.FromSlash(rel))
		if err := os.MkdirAll(filepath.Dir(p), 0o755); err != nil {
			t.Fatal(err)
		}
		if err := os.WriteFile(p, data, 0o644); err != nil {
			t.Fatal(err)
		}
		sum, n, err := manifest.HashFile(p)
		if err != nil {
			t.Fatal(err)
		}
		return sum, n
	}
	yes := true
	cfa := strings.Repeat("ab", 32)
	oracle := `{"format":"okcorpus-oracle/1","libraw_version":"test","open_status":0,"unpack_status":0,` +
		`"model":"TEST","cfa":{"sha256_full":"` + cfa + `","sha256_active":"` + cfa + `"}}`
	put("set/q2/q2-iso100.DNG.libraw.json", []byte(oracle))
	rawSum, rawSize := put("set/q2/q2-iso100.DNG", []byte("not really a raw file"))
	jpgSum, jpgSize := put("set/pairs/pair-q2.JPG", []byte("not really a jpeg"))
	put("set/damaged/empty-dng.DNG", nil)
	emptySum, _, _ := manifest.HashFile(filepath.Join(dir, "set/damaged/empty-dng.DNG"))
	m := manifest.Manifest{
		Format: manifest.Format, Created: "2026-12-10T00:00:00Z", Generator: "test",
		Samples: []manifest.Sample{
			{ID: "q2-iso100", File: "set/q2/q2-iso100.DNG", Size: rawSize, SHA256: rawSum, Kind: "raw", Body: "q2",
				Roles: []string{"iso-spread"}, OracleFile: "set/q2/q2-iso100.DNG.libraw.json",
				CFASHA256: cfa, CFAActiveSHA256: cfa, Decodable: &yes},
			{ID: "pair-q2", File: "set/pairs/pair-q2.JPG", Size: jpgSize, SHA256: jpgSum, Kind: "jpeg", Roles: []string{"raw+jpeg"}},
			{ID: "empty-dng", File: "set/damaged/empty-dng.DNG", Size: 0, SHA256: emptySum, Kind: "raw",
				Roles: []string{"zero-length"}, Damaged: "empty"},
		},
	}
	b, err := json.Marshal(m)
	if err != nil {
		t.Fatal(err)
	}
	if err := os.WriteFile(filepath.Join(dir, "manifest.json"), b, 0o644); err != nil {
		t.Fatal(err)
	}
	return dir
}

func ids(list []Sample) string {
	var out []string
	for _, s := range list {
		out = append(out, s.ID)
	}
	return strings.Join(out, ",")
}

func TestLoadAndSelect(t *testing.T) {
	dir := writeSet(t)
	set, err := Load(dir)
	if err != nil {
		t.Fatal(err)
	}
	for _, c := range []struct {
		name    string
		filters []Filter
		want    string
	}{
		{"all", nil, "q2-iso100,pair-q2,empty-dng"},
		{"raw", []Filter{Kind("raw")}, "q2-iso100,empty-dng"},
		{"intact raw", []Filter{Kind("raw"), Intact()}, "q2-iso100"},
		{"decodable", []Filter{Decodable()}, "q2-iso100"},
		{"damaged", []Filter{Damaged()}, "empty-dng"},
		{"body", []Filter{Body("q2")}, "q2-iso100"},
		{"role", []Filter{Role("raw+jpeg")}, "pair-q2"},
		{"none", []Filter{Body("a7c2")}, ""},
	} {
		if got := ids(set.Select(c.filters...)); got != c.want {
			t.Errorf("%s: got %q, want %q", c.name, got, c.want)
		}
	}
	first := set.Select(Decodable())[0]
	if !filepath.IsAbs(first.Path) {
		t.Errorf("path is not absolute: %s", first.Path)
	}
	if _, err := os.Stat(first.Path); err != nil {
		t.Error(err)
	}
	raw, err := set.OracleJSON(first)
	if err != nil {
		t.Fatal(err)
	}
	if o, err := manifest.ParseOracle(raw); err != nil || o.CFA == nil || o.CFA.SHA256Full != first.CFASHA256 {
		t.Errorf("oracle output does not match the manifest: %v", err)
	}
	if _, err := set.OracleJSON(set.Select(Kind("jpeg"))[0]); !os.IsNotExist(err) {
		t.Errorf("jpeg sample has an oracle file: %v", err)
	}
	if got, want := set.GoldenPath("q2-iso100", "default.png"), filepath.Join(set.Dir, "golden", "q2-iso100", "default.png"); got != want {
		t.Errorf("GoldenPath = %s, want %s", got, want)
	}
	if rep := manifest.Verify(set.Dir, set.Manifest, nil); len(rep.Problems) != 0 {
		t.Errorf("synthetic set does not verify: %v", rep.Problems)
	}

	if _, err := Load(t.TempDir()); !os.IsNotExist(err) {
		t.Errorf("empty directory: err = %v, want not-exist", err)
	}
	bad := t.TempDir()
	os.WriteFile(filepath.Join(bad, "manifest.json"), []byte(`{"format":"something-else/9","samples":[]}`), 0o644)
	if _, err := Load(bad); err == nil || os.IsNotExist(err) {
		t.Errorf("foreign manifest format: err = %v", err)
	}
}

// recorder stands in for *testing.T to observe whether Open skips or fails.
type recorder struct {
	testing.TB
	skipped, failed bool
}

type stop struct{}

func (r *recorder) Helper() {}
func (r *recorder) Skipf(string, ...any) {
	r.skipped = true
	panic(stop{})
}
func (r *recorder) Fatalf(string, ...any) {
	r.failed = true
	panic(stop{})
}

func open(t *testing.T) (set *Set, r *recorder) {
	r = &recorder{TB: t}
	defer func() {
		if p := recover(); p != nil {
			if _, ok := p.(stop); !ok {
				panic(p)
			}
		}
	}()
	return Open(r), r
}

// Open skips without a sample set and fails in strict mode (make test-samples STRICT=1).
func TestOpenSkipAndStrict(t *testing.T) {
	good := writeSet(t)
	empty := t.TempDir()
	broken := t.TempDir()
	os.WriteFile(filepath.Join(broken, "manifest.json"), []byte(`{`), 0o644)
	for _, c := range []struct {
		name, dir, strict           string
		wantSet, wantSkip, wantFail bool
	}{
		{"unset", "", "", false, true, false},
		{"unset, strict", "", "1", false, false, true},
		{"no manifest", empty, "", false, true, false},
		{"no manifest, strict", empty, "1", false, false, true},
		{"broken manifest", broken, "", false, false, true},
		{"present", good, "", true, false, false},
		{"present, strict", good, "1", true, false, false},
	} {
		t.Run(c.name, func(t *testing.T) {
			t.Setenv(EnvDir, c.dir)
			t.Setenv(EnvStrict, c.strict)
			set, r := open(t)
			if (set != nil) != c.wantSet || r.skipped != c.wantSkip || r.failed != c.wantFail {
				t.Errorf("set=%v skipped=%v failed=%v, want %v/%v/%v", set != nil, r.skipped, r.failed, c.wantSet, c.wantSkip, c.wantFail)
			}
		})
	}
}

// TestSamplesManifest runs only under `make test-samples`: the local sample set is complete and
// every file has the size and SHA-256 its manifest records. This is the check that later
// TestSamples* tests (decoder bit-exactness, metadata, golden renders) build on.
func TestSamplesManifest(t *testing.T) {
	set := Open(t)
	if len(set.Manifest.Samples) == 0 {
		t.Fatal("the manifest lists no samples")
	}
	rep := manifest.Verify(set.Dir, set.Manifest, nil)
	for _, p := range rep.Problems {
		t.Error(p)
	}
	// Files are unique. Ids are unique per kind: the two halves of a RAW+JPEG pair share one.
	files, ids := map[string]bool{}, map[string]bool{}
	for _, s := range set.Manifest.Samples {
		if s.ID == "" || s.File == "" {
			t.Errorf("a sample has an empty id or file")
			continue
		}
		if files[s.File] {
			t.Errorf("sample %s: its file is listed twice", s.ID)
		}
		files[s.File] = true
		if key := s.Kind + "/" + s.ID; ids[key] {
			t.Errorf("sample id %q is used by two %s files", s.ID, s.Kind)
		} else {
			ids[key] = true
		}
	}
	t.Logf("%d samples, %.1f GB: by kind %v, by body %v", rep.Samples, float64(rep.Bytes)/1e9, rep.ByKind, rep.ByBody)
	if n := len(rep.Unlisted); n > 0 {
		t.Logf("%d file(s) under set/ or probe/ are not in the manifest", n)
	}
	// The four bodies of PLAN 7.1 each have at least one RAW that the oracle decoded.
	for _, body := range []string{"q2", "a7c2", "rx100m7", "a7m4"} {
		if len(set.Select(Body(body), Decodable())) == 0 {
			t.Errorf("no decodable RAW sample for body %s", body)
		}
	}
}
