package cfacheck

// Sample tests of the stage-1 decoders (WP-A2, docs/SAMPLES.md section 4): the unpacked CFA of
// every intact RAW sample must be bit-identical to LibRaw's (the oracle hash recorded beside
// each file), and every damaged file must fail cleanly.
//
// What is hashed, and how it maps onto LibRaw (tools/corpus/README.md, "CFA hash contract"):
//   - sha256_full: LibRaw's raw_image, raw_width x raw_height. Those are the ImageWidth /
//     ImageLength of the raw IFD, which is exactly okp__raw.width / height and therefore the
//     buffer okp__decode_cfa returns (stored raw coordinates, masked columns included).
//   - sha256_active: LibRaw's visible window (top_margin, left_margin, width, height from the
//     oracle). It is not A1's active area or default crop: LibRaw trims the Sony images to 7028
//     or 5496 columns from a table of its own, while the files carry no ActiveArea and A1
//     uses the whole stored image. The test hashes the window LibRaw reports, from the oracle
//     JSON, so both hashes are checked without importing LibRaw's geometry into the core.
//
// Sample ids may be printed; file paths, names and photo data may not (PLAN 10.1).

import (
	"encoding/json"
	"errors"
	"fmt"
	"os"
	"testing"

	"okphotos/core/tests/helpers/samples"
)

type oracleCFA struct {
	RawWidth  int `json:"raw_width"`
	RawHeight int `json:"raw_height"`
	CFA       *struct {
		Width        int    `json:"width"`
		Height       int    `json:"height"`
		SHA256Full   string `json:"sha256_full"`
		SHA256Active string `json:"sha256_active"`
		Active       struct {
			Top, Left, Width, Height int
		} `json:"active"`
		Min int64 `json:"min"`
		Max int64 `json:"max"`
		Sum int64 `json:"sum"`
	} `json:"cfa"`
}

func oracle(t *testing.T, set *samples.Set, s samples.Sample) *oracleCFA {
	t.Helper()
	b, err := set.OracleJSON(s)
	if err != nil {
		t.Fatalf("oracle: %v", err)
	}
	var o oracleCFA
	if err := json.Unmarshal(b, &o); err != nil {
		t.Fatalf("oracle: %v", err)
	}
	if o.CFA == nil {
		t.Fatalf("oracle has no cfa")
	}
	return &o
}

// rng is a small deterministic generator for the region positions.
type rng uint64

func (r *rng) next(n int) int {
	*r = *r*6364136223846793005 + 1442695040888963407
	return int(uint64(*r>>33) % uint64(n))
}

// firstDiff describes the first photosite where a buffer differs from the CFA window.
func firstDiff(c *CFA, x, y, w, h int, got []uint16) string {
	for j := 0; j < h; j++ {
		for i := 0; i < w; i++ {
			if want := c.At(x+i, y+j); got[j*w+i] != want {
				return fmt.Sprintf("first difference at (%d, %d): %d, want %d", x+i, y+j, got[j*w+i], want)
			}
		}
	}
	return ""
}

// checkRegions decodes a few windows on their own (one thread) and compares them with the
// whole decode: the region API A4 uses must agree with the full CFA.
func checkRegions(t *testing.T, im *Image, c *CFA, seed uint64) {
	t.Helper()
	r := rng(seed)
	wins := [][4]int{
		{0, 0, c.Width, 3},                  // whole first rows
		{c.Width - 37, c.Height - 5, 37, 5}, // the bottom-right corner, unaligned
		{r.next(c.Width - 300), r.next(c.Height - 100), 1 + r.next(299), 1 + r.next(99)},
		{r.next(c.Width - 64), r.next(c.Height - 64), 64, 64},
	}
	for _, wv := range wins {
		x, y, w, h := wv[0], wv[1], wv[2], wv[3]
		buf, err := im.Region(x, y, w, h, 1)
		if err != nil {
			t.Fatalf("region %d,%d %dx%d: %v", x, y, w, h, err)
		}
		if d := firstDiff(c, x, y, w, h, buf); d != "" {
			t.Errorf("region %d,%d %dx%d differs from the whole decode: %s", x, y, w, h, d)
		}
	}
}

// TestSamplesDecodeCFA: every intact RAW sample decodes to LibRaw's CFA, bit for bit.
func TestSamplesDecodeCFA(t *testing.T) {
	set := samples.Open(t)
	list := set.Select(samples.Kind("raw"), samples.Intact(), samples.Decodable())
	if len(list) == 0 {
		t.Fatal("no decodable RAW samples in the set")
	}
	breakValue := os.Getenv("CFACHECK_BREAK") == "1" // proves the comparison can fail
	perBody := map[string]int{}
	threadsChecked := map[string]bool{}
	for i, s := range list {
		s := s
		seed := uint64(i + 1)
		t.Run(s.ID, func(t *testing.T) {
			o := oracle(t, set, s)
			im, err := Open(s.Path, 0)
			if err != nil {
				t.Fatalf("open: %v", err)
			}
			defer im.Close()
			raw := im.Raw()
			if raw.Width != o.RawWidth || raw.Height != o.RawHeight {
				t.Fatalf("raw size %dx%d, oracle %dx%d", raw.Width, raw.Height, o.RawWidth, o.RawHeight)
			}
			if err := im.Check(); err != nil {
				t.Fatalf("check: %v", err)
			}
			c, err := im.Decode()
			if err != nil {
				t.Fatalf("decode: %v", err)
			}
			defer c.Free()
			if breakValue {
				c.Set(c.Width/2, c.Height/2, c.At(c.Width/2, c.Height/2)^1)
			}
			if got := c.SHA256(0, 0, c.Width, c.Height); got != s.CFASHA256 {
				t.Errorf("CFA sha256 %s, oracle %s", got, s.CFASHA256)
			}
			a := o.CFA.Active
			if got := c.SHA256(a.Left, a.Top, a.Width, a.Height); got != o.CFA.SHA256Active {
				t.Errorf("active-window sha256 %s, oracle %s", got, o.CFA.SHA256Active)
			}
			checkRegions(t, im, c, seed)

			// Once per body: the result must not depend on the thread count.
			if !threadsChecked[s.Body] {
				threadsChecked[s.Body] = true
				im1, err := Open(s.Path, 1)
				if err != nil {
					t.Fatalf("open: %v", err)
				}
				defer im1.Close()
				c1, err := im1.Decode()
				if err != nil {
					t.Fatalf("decode, 1 thread: %v", err)
				}
				defer c1.Free()
				if got := c1.SHA256(0, 0, c1.Width, c1.Height); got != s.CFASHA256 {
					t.Errorf("CFA sha256 with 1 thread %s, oracle %s", got, s.CFASHA256)
				}
			}
			if !t.Failed() {
				perBody[s.Body]++
			}
		})
	}
	t.Logf("bit-identical to LibRaw: %d of %d intact RAW samples %v", sum(perBody), len(list), perBody)
	for _, b := range []string{"q2", "a7c2", "rx100m7", "a7m4"} {
		if perBody[b] == 0 {
			t.Errorf("no sample of body %s matched", b)
		}
	}
}

func sum(m map[string]int) int {
	n := 0
	for _, v := range m {
		n += v
	}
	return n
}

// TestSamplesDecodeDamaged: truncated files open (A1 flags them) and every decode entry point
// returns "truncated"; empty files do not open. Nothing crashes.
func TestSamplesDecodeDamaged(t *testing.T) {
	set := samples.Open(t)
	list := set.Select(samples.Kind("raw"), samples.Damaged())
	truncated := 0
	for _, s := range list {
		s := s
		t.Run(s.ID, func(t *testing.T) {
			im, err := Open(s.Path, 0)
			if s.Damaged == "empty" {
				var e *Error
				if err == nil {
					im.Close()
					t.Fatal("an empty file opened")
				}
				if !errors.As(err, &e) || e.Status != "format" {
					t.Fatalf("open: %v, want a format error", err)
				}
				return
			}
			if err != nil {
				t.Fatalf("open: %v (truncated files must open)", err)
			}
			defer im.Close()
			raw := im.Raw()
			if !raw.Present || !raw.Truncated {
				t.Fatalf("raw image present %v, truncated %v", raw.Present, raw.Truncated)
			}
			want := func(what string, err error) {
				var e *Error
				if !errors.As(err, &e) || e.Status != "truncated" {
					t.Errorf("%s: %v, want a truncated error", what, err)
				}
			}
			want("check", im.Check())
			c, err := im.Decode()
			if c != nil {
				c.Free()
			}
			want("decode", err)
			_, err = im.Region(0, 0, 16, 16, 1)
			want("region", err)
			truncated++
		})
	}
	if truncated != 7 {
		t.Errorf("%d truncated samples checked, the set has 7", truncated)
	}
}
