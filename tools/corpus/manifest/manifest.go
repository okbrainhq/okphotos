// Package manifest defines the local sample-set manifest
// ($OKPHOTOS_SAMPLES/manifest.json) and checks a sample set against it.
// The format is documented in tools/corpus/README.md. The manifest names
// private files and never goes into git.
package manifest

import (
	"crypto/sha256"
	"encoding/hex"
	"encoding/json"
	"fmt"
	"io"
	"io/fs"
	"os"
	"path/filepath"
	"sort"
	"strings"

	"okphotos/tools/corpus/census"
)

// Format is the value of Manifest.Format.
const Format = "okphotos-samples/1"

// Manifest lists every file of the sample set.
type Manifest struct {
	Format    string   `json:"format"`
	Created   string   `json:"created"`
	Generator string   `json:"generator"`
	Oracle    Oracle   `json:"oracle"`
	Samples   []Sample `json:"samples"`
}

// Oracle names the tool that produced the *.libraw.json files.
type Oracle struct {
	Tool          string `json:"tool"`
	LibRawVersion string `json:"libraw_version"`
}

// Sample is one file of the set. Paths are relative to the manifest's
// directory and use "/".
type Sample struct {
	ID      string   `json:"id"`
	File    string   `json:"file"`
	Size    int64    `json:"size"`
	SHA256  string   `json:"sha256"`
	Kind    string   `json:"kind"`           // raw | jpeg | tiff
	Body    string   `json:"body,omitempty"` // q2 | a7c2 | rx100m7 | a7m4
	Model   string   `json:"model,omitempty"`
	Roles   []string `json:"roles"`
	Damaged string   `json:"damaged,omitempty"` // "" | empty | truncated
	Pair    string   `json:"pair,omitempty"`    // file of the other half of a RAW+JPEG pair

	// LibRaw oracle output beside the file ("<file>.libraw.json"), for every
	// non-empty RAW. CFA hashes are copied here for convenience; the oracle
	// file is the reference.
	OracleFile      string `json:"oracle,omitempty"`
	CFASHA256       string `json:"cfa_sha256,omitempty"`
	CFAActiveSHA256 string `json:"cfa_active_sha256,omitempty"`
	Decodable       *bool  `json:"libraw_decodes,omitempty"`

	// Where the file came from on the drive (private; local only). Empty for
	// files that were in probe/ before WP-S0.
	Source string `json:"source,omitempty"`
	// Header census of the local copy.
	Header *census.Record `json:"header,omitempty"`
}

// Load reads a manifest.
func Load(path string) (*Manifest, error) {
	b, err := os.ReadFile(path)
	if err != nil {
		return nil, err
	}
	var m Manifest
	if err := json.Unmarshal(b, &m); err != nil {
		return nil, fmt.Errorf("%s: %w", path, err)
	}
	if m.Format != Format {
		return nil, fmt.Errorf("%s: format %q, want %q", path, m.Format, Format)
	}
	return &m, nil
}

// HashFile returns the SHA-256 and size of a file.
func HashFile(path string) (string, int64, error) {
	f, err := os.Open(path)
	if err != nil {
		return "", 0, err
	}
	defer f.Close()
	h := sha256.New()
	n, err := io.Copy(h, f)
	if err != nil {
		return "", 0, err
	}
	return hex.EncodeToString(h.Sum(nil)), n, nil
}

// OracleOutput is the part of an okcorpus-oracle JSON file that verify reads.
type OracleOutput struct {
	Format       string `json:"format"`
	LibRaw       string `json:"libraw_version"`
	OpenStatus   int    `json:"open_status"`
	UnpackStatus *int   `json:"unpack_status"`
	Model        string `json:"model"`
	CFA          *struct {
		SHA256Full   string `json:"sha256_full"`
		SHA256Active string `json:"sha256_active"`
	} `json:"cfa"`
}

// ParseOracle decodes oracle JSON.
func ParseOracle(b []byte) (*OracleOutput, error) {
	var o OracleOutput
	if err := json.Unmarshal(b, &o); err != nil {
		return nil, err
	}
	if o.Format != "okcorpus-oracle/1" {
		return nil, fmt.Errorf("oracle format %q", o.Format)
	}
	return &o, nil
}

// Report is the result of Verify.
type Report struct {
	Samples  int
	Bytes    int64
	ByKind   map[string]int
	ByBody   map[string]int
	ByRole   map[string]int
	Problems []string
	Unlisted []string // files under the set that the manifest does not list
}

// RunOracle runs the oracle on a file and returns its JSON output.
type RunOracle func(path string) ([]byte, error)

// Verify checks every sample: present, right size and hash, oracle output
// present and consistent. If run is not nil the oracle is re-run and its CFA
// hash compared with the recorded one.
func Verify(dir string, m *Manifest, run RunOracle) *Report {
	r := &Report{ByKind: map[string]int{}, ByBody: map[string]int{}, ByRole: map[string]int{}}
	listed := map[string]bool{"manifest.json": true}
	for _, s := range m.Samples {
		r.Samples++
		r.ByKind[s.Kind]++
		if s.Body != "" {
			r.ByBody[s.Body]++
		}
		for _, x := range s.Roles {
			r.ByRole[x]++
		}
		p := filepath.Join(dir, filepath.FromSlash(s.File))
		listed[s.File] = true
		sum, n, err := HashFile(p)
		if err != nil {
			r.Problems = append(r.Problems, fmt.Sprintf("%s: %v", s.ID, err))
			continue
		}
		r.Bytes += n
		if n != s.Size || sum != s.SHA256 {
			r.Problems = append(r.Problems, fmt.Sprintf("%s: size/hash mismatch", s.ID))
		}
		if s.Kind != "raw" || s.Size == 0 {
			continue
		}
		if s.OracleFile == "" {
			r.Problems = append(r.Problems, fmt.Sprintf("%s: no oracle output recorded", s.ID))
			continue
		}
		listed[s.OracleFile] = true
		b, err := os.ReadFile(filepath.Join(dir, filepath.FromSlash(s.OracleFile)))
		if err != nil {
			r.Problems = append(r.Problems, fmt.Sprintf("%s: %v", s.ID, err))
			continue
		}
		o, err := ParseOracle(b)
		if err != nil {
			r.Problems = append(r.Problems, fmt.Sprintf("%s: oracle output: %v", s.ID, err))
			continue
		}
		rec := ""
		if o.CFA != nil {
			rec = o.CFA.SHA256Full
		}
		if rec != s.CFASHA256 {
			r.Problems = append(r.Problems, fmt.Sprintf("%s: manifest CFA hash differs from oracle file", s.ID))
		}
		if s.Damaged == "" && rec == "" {
			r.Problems = append(r.Problems, fmt.Sprintf("%s: intact RAW without CFA hash", s.ID))
		}
		if run != nil {
			out, err := run(p)
			if err != nil {
				r.Problems = append(r.Problems, fmt.Sprintf("%s: oracle run: %v", s.ID, err))
				continue
			}
			o2, err := ParseOracle(out)
			if err != nil {
				r.Problems = append(r.Problems, fmt.Sprintf("%s: oracle run: %v", s.ID, err))
				continue
			}
			got := ""
			if o2.CFA != nil {
				got = o2.CFA.SHA256Full
			}
			if got != rec {
				r.Problems = append(r.Problems, fmt.Sprintf("%s: re-run CFA hash %q differs from recorded %q", s.ID, short(got), short(rec)))
			}
		}
	}
	// Files under set/ (and probe/) that the manifest does not list.
	for _, sub := range []string{"set", "probe"} {
		root := filepath.Join(dir, sub)
		filepath.WalkDir(root, func(p string, d fs.DirEntry, err error) error {
			if err != nil || d.IsDir() {
				return nil
			}
			rel, _ := filepath.Rel(dir, p)
			rel = filepath.ToSlash(rel)
			if !listed[rel] && !strings.HasPrefix(filepath.Base(rel), ".") {
				r.Unlisted = append(r.Unlisted, rel)
			}
			return nil
		})
	}
	sort.Strings(r.Unlisted)
	return r
}

func short(s string) string {
	if len(s) > 12 {
		return s[:12]
	}
	return s
}
