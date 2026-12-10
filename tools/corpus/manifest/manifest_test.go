package manifest

import (
	"encoding/json"
	"os"
	"path/filepath"
	"strings"
	"testing"
)

func TestVerify(t *testing.T) {
	dir := t.TempDir()
	write := func(rel, s string) {
		p := filepath.Join(dir, rel)
		os.MkdirAll(filepath.Dir(p), 0o755)
		if err := os.WriteFile(p, []byte(s), 0o644); err != nil {
			t.Fatal(err)
		}
	}
	write("set/x/a.raw", "rawbytes")
	write("set/x/a.raw.libraw.json", `{"format":"okcorpus-oracle/1","unpack_status":0,"cfa":{"sha256_full":"abc"}}`)
	write("set/x/b.jpg", "jpeg")
	write("set/x/stray.bin", "?")
	sa, na, _ := HashFile(filepath.Join(dir, "set/x/a.raw"))
	sb, nb, _ := HashFile(filepath.Join(dir, "set/x/b.jpg"))
	m := &Manifest{Format: Format, Samples: []Sample{
		{ID: "a", File: "set/x/a.raw", Size: na, SHA256: sa, Kind: "raw", OracleFile: "set/x/a.raw.libraw.json", CFASHA256: "abc"},
		{ID: "b", File: "set/x/b.jpg", Size: nb, SHA256: sb, Kind: "jpeg"},
	}}
	r := Verify(dir, m, nil)
	if len(r.Problems) != 0 {
		t.Fatalf("problems: %v", r.Problems)
	}
	if len(r.Unlisted) != 1 || r.Unlisted[0] != "set/x/stray.bin" {
		t.Errorf("unlisted: %v", r.Unlisted)
	}

	// The re-run oracle disagrees.
	r = Verify(dir, m, func(string) ([]byte, error) {
		return []byte(`{"format":"okcorpus-oracle/1","cfa":{"sha256_full":"def"}}`), nil
	})
	if len(r.Problems) != 1 || !strings.Contains(r.Problems[0], "re-run") {
		t.Errorf("problems: %v", r.Problems)
	}

	// A changed file is caught.
	write("set/x/b.jpg", "JPEG")
	r = Verify(dir, m, nil)
	if len(r.Problems) != 1 || !strings.Contains(r.Problems[0], "mismatch") {
		t.Errorf("problems: %v", r.Problems)
	}

	// Round trip through JSON and Load.
	b, _ := json.Marshal(m)
	write("manifest.json", string(b))
	if _, err := Load(filepath.Join(dir, "manifest.json")); err != nil {
		t.Error(err)
	}
	write("manifest.json", `{"format":"other/9"}`)
	if _, err := Load(filepath.Join(dir, "manifest.json")); err == nil {
		t.Error("foreign format accepted")
	}
}
