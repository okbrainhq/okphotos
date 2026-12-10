package cfacheck

// The WP-A2b decoders against LibRaw (docs/PIPELINE.md section 1; core/src/decode/decode.h).
//
// The owner's drive holds no file in these formats (PLAN 7.1), so the sample test
// (samples_test.go) cannot check them. Two tests stand in:
//
//   - TestOracleA2bSynthetic builds synthetic files (core/tests/lj92_build.h, through
//     synth.go), hands the same bytes to LibRaw (tools/corpus okcorpus-oracle, --dump-cfa) and to
//     the core, and requires both to return the CFA the file was built from, bit for bit. Where
//     LibRaw is known to read a layout differently from the specification the test pins that
//     difference instead (see `diverge` below), so a change on either side shows.
//   - TestSamplesCFAFiles is the check for real files later: every file named by
//     OKPHOTOS_CFA_FILES (a path list) or lying in $OKPHOTOS_SAMPLES/extra/ is decoded by the
//     core and by LibRaw, and the two CFAs must be identical. It runs in `make test-samples`.
//
// Both need the oracle binary: `make corpus-tools` builds it into tools/corpus/.build/, or
// OKPHOTOS_ORACLE names it. Without it TestOracleA2bSynthetic skips, and TestSamplesCFAFiles
// fails when it has files to check. CFACHECK_BREAK=1 flips one photosite of the core's CFA to
// show the comparisons can fail.

import (
	"encoding/binary"
	"encoding/json"
	"fmt"
	"os"
	"os/exec"
	"path/filepath"
	"strings"
	"testing"
)

func oracleBin(t *testing.T) string {
	t.Helper()
	if p := os.Getenv("OKPHOTOS_ORACLE"); p != "" {
		return p
	}
	p, err := filepath.Abs(filepath.Join("..", "..", "..", "tools", "corpus", ".build", "okcorpus-oracle"))
	if err != nil {
		return ""
	}
	if _, err := os.Stat(p); err != nil {
		return ""
	}
	return p
}

type oracleOut struct {
	Decoder      string `json:"decoder"`
	OpenStatus   int    `json:"open_status"`
	UnpackStatus int    `json:"unpack_status"`
	RawWidth     int    `json:"raw_width"`
	RawHeight    int    `json:"raw_height"`
	CFA          *struct {
		SHA256Full string `json:"sha256_full"`
	} `json:"cfa"`
}

// runOracle returns LibRaw's description of the file and its CFA (nil when it unpacks nothing).
func runOracle(t *testing.T, bin, file string) (*oracleOut, []uint16) {
	t.Helper()
	dump := file + ".libraw.cfa"
	defer os.Remove(dump)
	out, err := exec.Command(bin, "--dump-cfa", dump, file).Output()
	if err != nil {
		t.Fatalf("oracle: %v", err)
	}
	var o oracleOut
	if err := json.Unmarshal(out, &o); err != nil {
		t.Fatalf("oracle output: %v", err)
	}
	if o.CFA == nil {
		return &o, nil
	}
	b, err := os.ReadFile(dump)
	if err != nil {
		t.Fatalf("oracle dump: %v", err)
	}
	px := make([]uint16, len(b)/2)
	for i := range px {
		px[i] = binary.LittleEndian.Uint16(b[2*i:])
	}
	return &o, px
}

// coreCFA decodes a file with the core: the whole CFA, row-major, no padding.
func coreCFA(t *testing.T, file string) (*Image, []uint16, int, int, error) {
	t.Helper()
	im, err := Open(file, 0)
	if err != nil {
		return nil, nil, 0, 0, err
	}
	c, err := im.Decode()
	if err != nil {
		return im, nil, 0, 0, err
	}
	defer c.Free()
	px := make([]uint16, c.Width*c.Height)
	for y := 0; y < c.Height; y++ {
		copy(px[y*c.Width:(y+1)*c.Width], c.Pix()[y*c.Stride:y*c.Stride+c.Width])
	}
	if os.Getenv("CFACHECK_BREAK") == "1" {
		px[len(px)/2] ^= 1
	}
	return im, px, c.Width, c.Height, nil
}

func firstMismatch(a, b []uint16, w int) string {
	if len(a) != len(b) {
		return fmt.Sprintf("%d values against %d", len(a), len(b))
	}
	for i := range a {
		if a[i] != b[i] {
			return fmt.Sprintf("first difference at (%d, %d): %d against %d", i%w, i/w, a[i], b[i])
		}
	}
	return ""
}

// synthCFA: a smooth gradient with noise and clipped spots, `bits` deep.
func synthCFA(w, h, bits int, seed uint64) []uint16 {
	px := make([]uint16, w*h)
	r := rng(seed)
	mask := uint32(1)<<bits - 1
	for i := range px {
		v := uint32(i%w*37+i/w*11) + uint32(r.next(300))
		if r.next(40) == 0 {
			v = mask
		}
		px[i] = uint16(v & mask)
	}
	return px
}

type a2bCase struct {
	name   string
	format string // codec name the core must report
	o      SynthOpts
	bits   int
	// diverge: "" LibRaw and the core both return the source CFA. Otherwise the known
	// difference, checked as described in the switch of TestOracleA2bSynthetic.
	diverge string
}

func a2bCases() []a2bCase {
	var cs []a2bCase
	dng := func(name string, bits int, o SynthOpts) {
		if o.NComp == 0 {
			o.NComp = 2
		}
		if o.Predictor == 0 {
			o.Predictor = 1
		}
		o.Precision, o.SonyType = bits, -1
		cs = append(cs, a2bCase{name: name, format: "dng_ljpeg", o: o, bits: bits})
	}
	for _, bits := range []int{12, 14, 16} {
		for pv := 1; pv <= 7; pv++ {
			dng(fmt.Sprintf("dng-tiles-2c-%db-p%d", bits, pv), bits, SynthOpts{Predictor: pv, TileW: 64, TileH: 64})
		}
	}
	dng("dng-tiles-1c", 14, SynthOpts{NComp: 1, TileW: 64, TileH: 32, Predictor: 6})
	dng("dng-tiles-3c-padded", 14, SynthOpts{NComp: 3, TileW: 96, TileH: 40, Predictor: 4})
	dng("dng-tiles-4c-padded", 14, SynthOpts{NComp: 4, TileW: 96, TileH: 48, Predictor: 5})
	dng("dng-one-strip", 14, SynthOpts{Predictor: 7})
	dng("dng-shared-table", 14, SynthOpts{TileW: 64, TileH: 64, Tables: 1, Predictor: 3})
	dng("dng-long-codes", 14, SynthOpts{TileW: 64, TileH: 64, Tables: 2, Predictor: 2})
	dng("dng-two-rows-per-line", 14, SynthOpts{TileW: 64, TileH: 64, TwoLines: true, Predictor: 6})
	dng("dng-restart-every-line-p1", 14, SynthOpts{TileW: 64, TileH: 64, Restart: 32})
	dng("dng-restart-every-2-lines-p1", 14, SynthOpts{TileW: 64, TileH: 64, Restart: 64})
	dng("dng-1.4-category16", 16, SynthOpts{TileW: 64, TileH: 64})
	dng("dng-1.0-category16-16bits", 16, SynthOpts{TileW: 64, TileH: 64, DNG10: true, SSSS16Bits: true})
	// Known differences.
	multi := a2bCase{name: "dng-strips", format: "dng_ljpeg", bits: 14, diverge: "first-strip-only",
		o: SynthOpts{NComp: 2, Predictor: 1, Precision: 14, RowsPerStrip: 32, SonyType: -1}}
	cs = append(cs, multi)
	for _, pv := range []int{2, 6} {
		cs = append(cs, a2bCase{name: fmt.Sprintf("dng-restart-p%d", pv), format: "dng_ljpeg", bits: 14,
			diverge: "restart-rule",
			o:       SynthOpts{NComp: 2, Predictor: pv, Precision: 14, TileW: 64, TileH: 64, Restart: 32, SonyType: -1}})
	}

	arw := func(name, format string, bits int, o SynthOpts) {
		o.Sony = true
		o.Precision = bits
		if o.Predictor == 0 {
			o.Predictor = 1
		}
		cs = append(cs, a2bCase{name: name, format: format, o: o, bits: bits})
	}
	for pv := 1; pv <= 7; pv++ {
		// 3 x 3 tiles, padded at the right and bottom. (LibRaw takes a TileOffsets count of
		// exactly 4 for a Sinar 4-shot file, so no test uses four tiles.)
		arw(fmt.Sprintf("arw-lossless-p%d", pv), "arw_lossless", 14, SynthOpts{Predictor: pv, TileW: 128, TileH: 64, SonyType: -1})
	}
	arw("arw-lossless-type3-12b", "arw_lossless", 12, SynthOpts{TileW: 128, TileH: 64, SonyType: 3, Predictor: 6})
	arw("arw-lossless-restart", "arw_lossless", 14, SynthOpts{TileW: 128, TileH: 64, SonyType: -1, Restart: 64})
	for _, bits := range []int{12, 14} {
		arw(fmt.Sprintf("arw-uncompressed-%db-c1", bits), "arw_uncompressed", bits,
			SynthOpts{SonyUncompressed: 1, Compression: 1, SonyType: -1})
		arw(fmt.Sprintf("arw-uncompressed-%db-c32767", bits), "arw_uncompressed", bits,
			SynthOpts{SonyUncompressed: 1, Compression: 32767, SonyType: map[int]int{12: 1, 14: 0}[bits]})
	}
	arw("arw-uncompressed-12b-packed", "arw_uncompressed", 12, SynthOpts{SonyUncompressed: 2, Compression: 1, SonyType: -1})
	return cs
}

func TestOracleA2bSynthetic(t *testing.T) {
	bin := oracleBin(t)
	if bin == "" {
		t.Skip("LibRaw oracle not built (make corpus-tools, or set OKPHOTOS_ORACLE)")
	}
	const w, h = 320, 192
	dir := t.TempDir()
	agreed := map[string]int{}
	for i, c := range a2bCases() {
		c := c
		t.Run(c.name, func(t *testing.T) {
			src := synthCFA(w, h, c.bits, uint64(i+1))
			b, err := Synth(src, w, h, c.o)
			if err != nil {
				t.Fatalf("build: %v", err)
			}
			file := filepath.Join(dir, c.name)
			if err := os.WriteFile(file, b, 0o600); err != nil {
				t.Fatal(err)
			}
			im, ours, _, _, err := coreCFA(t, file)
			if im != nil {
				defer im.Close()
			}
			if err != nil {
				t.Fatalf("core: %v", err)
			}
			if got := im.CodecName(); got != c.format {
				t.Errorf("codec %s, want %s", got, c.format)
			}
			// The core reads every layout as the specification describes it.
			if d := firstMismatch(ours, src, w); d != "" {
				t.Fatalf("core CFA differs from the source: %s", d)
			}
			o, lr := runOracle(t, bin, file)
			if lr == nil {
				t.Fatalf("LibRaw did not unpack the file (decoder %q, open %d, unpack %d)", o.Decoder, o.OpenStatus, o.UnpackStatus)
			}
			if o.RawWidth != w || o.RawHeight != h {
				t.Fatalf("LibRaw raw size %dx%d", o.RawWidth, o.RawHeight)
			}
			switch c.diverge {
			case "":
				if d := firstMismatch(ours, lr, w); d != "" {
					t.Fatalf("core and LibRaw (%s) differ: %s", o.Decoder, d)
				}
				agreed[c.format]++
			case "first-strip-only":
				// LibRaw 0.22 reads only the first strip of a lossless JPEG DNG in strips and
				// leaves the other rows 0; DNG 1.4 chapter 3 allows any number of strips.
				rps := c.o.RowsPerStrip
				if d := firstMismatch(lr[:rps*w], src[:rps*w], w); d != "" {
					t.Fatalf("LibRaw's first strip differs from the source: %s", d)
				}
				for _, v := range lr[rps*w:] {
					if v != 0 {
						t.Fatalf("LibRaw read past the first strip: the known difference is gone, re-check")
					}
				}
			case "restart-rule":
				// T.81 H.1.2.1 codes the line after a restart as a first line; LibRaw keeps the
				// scan's predictor there. Pin both: LibRaw differs on the T.81 stream, and reads
				// a stream coded with its rule back to the source.
				if firstMismatch(ours, lr, w) == "" {
					t.Fatalf("LibRaw now reads restart intervals as T.81 does: re-check")
				}
				o2 := c.o
				o2.LibRawRestart = true
				b2, err := Synth(src, w, h, o2)
				if err != nil {
					t.Fatal(err)
				}
				f2 := file + "-librawrule"
				if err := os.WriteFile(f2, b2, 0o600); err != nil {
					t.Fatal(err)
				}
				if _, lr2 := runOracle(t, bin, f2); lr2 == nil || firstMismatch(lr2, src, w) != "" {
					t.Fatalf("LibRaw does not read a stream coded with its own restart rule back")
				}
			}
		})
	}
	t.Logf("core and LibRaw agree bit for bit on synthetic files: %v", agreed)
}

// TestSamplesCFAFiles checks real files of any format against LibRaw (see the top of this file).
// File names are private (PLAN 10.1): files are reported by their position in the list only.
func TestSamplesCFAFiles(t *testing.T) {
	var files []string
	if l := os.Getenv("OKPHOTOS_CFA_FILES"); l != "" {
		files = append(files, filepath.SplitList(l)...)
	}
	if dir := os.Getenv("OKPHOTOS_SAMPLES"); dir != "" {
		ents, _ := os.ReadDir(filepath.Join(dir, "extra"))
		for _, e := range ents {
			if e.Type().IsRegular() && !strings.HasSuffix(e.Name(), ".json") {
				files = append(files, filepath.Join(dir, "extra", e.Name()))
			}
		}
	}
	if len(files) == 0 {
		t.Skip("no files: set OKPHOTOS_CFA_FILES or put files into $OKPHOTOS_SAMPLES/extra/")
	}
	bin := oracleBin(t)
	if bin == "" {
		t.Fatal("LibRaw oracle not built: make corpus-tools (or set OKPHOTOS_ORACLE)")
	}
	for i, file := range files {
		file := file
		t.Run(fmt.Sprintf("file-%d", i+1), func(t *testing.T) {
			o, lr := runOracle(t, bin, file)
			im, ours, w, h, err := coreCFA(t, file)
			if im != nil {
				defer im.Close()
			}
			codec := "?"
			if im != nil {
				codec = im.CodecName()
			}
			t.Logf("core codec %s, reason %q; LibRaw decoder %s", codec, reasonOf(im), o.Decoder)
			switch {
			case lr == nil && err != nil:
				t.Logf("neither decodes it: core %v; LibRaw unpack status %d", err, o.UnpackStatus)
			case lr == nil:
				t.Errorf("the core decodes it, LibRaw does not (unpack status %d)", o.UnpackStatus)
			case err != nil:
				t.Errorf("LibRaw decodes it, the core does not: %v", err)
			case w != o.RawWidth || h != o.RawHeight:
				t.Errorf("raw size %dx%d, LibRaw %dx%d", w, h, o.RawWidth, o.RawHeight)
			default:
				if d := firstMismatch(ours, lr, w); d != "" {
					t.Errorf("CFA differs from LibRaw: %s", d)
				}
			}
		})
	}
}

func reasonOf(im *Image) string {
	if im == nil {
		return ""
	}
	return im.Reason()
}
