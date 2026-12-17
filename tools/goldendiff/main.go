// Command goldendiff compares two images, or raw pixel buffers, against a
// tolerance. It is the CLI over okphotos/internal/golden; see README.md.
//
// Exit codes: 0 within tolerance, 1 out of tolerance, 2 usage, I/O or format
// error (including images of different size).
package main

import (
	"encoding/json"
	"flag"
	"fmt"
	"io"
	"os"
	"strings"

	"okphotos/core/tests/helpers/golden"
)

const usage = `usage: goldendiff [flags] A B

Compares image A with image B. Formats: PNG, JPEG, PPM (P6), PGM (P5), and
headerless raw buffers (.raw/.bin, or any file named with --raw-a/--raw-b).

flags:
  --raw WxH:fmt     geometry of every .raw/.bin argument
  --raw-a WxH:fmt   read A as a raw buffer with this geometry
  --raw-b WxH:fmt   read B as a raw buffer with this geometry
                    fmt: rgba8 rgb8 rgba16 rgb16 gray8 gray16 (16-bit little-endian)
  --exact           every compared sample must be identical (default when no
                    tolerance flag is given)
  --max-abs N       largest sample difference, in 8-bit units
  --mean-abs X      largest mean sample difference, in 8-bit units
  --min-psnr X      smallest PSNR in dB
  --mean-de X       largest mean CIEDE2000
  --p99-de X        largest 99th-percentile CIEDE2000
  --max-de X        largest CIEDE2000
  --diff-out F.png  write a heat map of the differences
  --json            print the result as JSON

exit: 0 within tolerance, 1 out of tolerance, 2 usage or I/O/format error
`

// result is the --json output.
type result struct {
	A          string       `json:"a"`
	B          string       `json:"b"`
	Pass       bool         `json:"pass"`
	Violations []string     `json:"violations"`
	Stats      golden.Stats `json:"stats"`
}

func main() {
	os.Exit(run(os.Args[1:], os.Stdout, os.Stderr))
}

func run(args []string, stdout, stderr io.Writer) int {
	fs := flag.NewFlagSet("goldendiff", flag.ContinueOnError)
	fs.SetOutput(io.Discard)
	var (
		raw, rawA, rawB string
		tol             golden.Tolerance
		diffOut         string
		asJSON          bool
	)
	fs.StringVar(&raw, "raw", "", "")
	fs.StringVar(&rawA, "raw-a", "", "")
	fs.StringVar(&rawB, "raw-b", "", "")
	fs.BoolVar(&tol.Exact, "exact", false, "")
	fs.Float64Var(&tol.MaxAbs, "max-abs", 0, "")
	fs.Float64Var(&tol.MeanAbs, "mean-abs", 0, "")
	fs.Float64Var(&tol.MinPSNR, "min-psnr", 0, "")
	fs.Float64Var(&tol.MeanDE, "mean-de", 0, "")
	fs.Float64Var(&tol.P99DE, "p99-de", 0, "")
	fs.Float64Var(&tol.MaxDE, "max-de", 0, "")
	fs.StringVar(&diffOut, "diff-out", "", "")
	fs.BoolVar(&asJSON, "json", false, "")

	usageErr := func(format string, a ...any) int {
		fmt.Fprintf(stderr, "goldendiff: "+format+"\n\n", a...)
		fmt.Fprint(stderr, usage)
		return 2
	}

	// Flags may come before, between or after the two file arguments.
	var files []string
	rest := args
	for {
		if err := fs.Parse(rest); err != nil {
			if err == flag.ErrHelp {
				fmt.Fprint(stdout, usage)
				return 0
			}
			return usageErr("%v", err)
		}
		if fs.NArg() == 0 {
			break
		}
		files = append(files, fs.Arg(0))
		rest = fs.Args()[1:]
	}
	if len(files) != 2 {
		return usageErr("want two files, got %d", len(files))
	}

	// A limit of zero on a difference means "no difference allowed".
	anyTol := false
	fs.Visit(func(f *flag.Flag) {
		switch f.Name {
		case "max-abs", "mean-abs", "mean-de", "p99-de", "max-de":
			anyTol = true
			if f.Value.String() == "0" {
				tol.Exact = true
			}
		case "exact", "min-psnr":
			anyTol = true
		}
	})
	if tol.MaxAbs < 0 || tol.MeanAbs < 0 || tol.MinPSNR < 0 || tol.MeanDE < 0 || tol.P99DE < 0 || tol.MaxDE < 0 {
		return usageErr("tolerances must not be negative")
	}
	if !anyTol || tol.IsZero() {
		tol.Exact = true
	}

	var opts golden.Options
	opts.DiffOut = diffOut
	for i, spec := range []string{rawA, rawB} {
		if spec == "" && raw != "" && golden.IsRawPath(files[i]) {
			spec = raw
		}
		if spec == "" {
			continue
		}
		g, err := golden.ParseGeometry(spec)
		if err != nil {
			return usageErr("%v", err)
		}
		if i == 0 {
			opts.RawA = &g
		} else {
			opts.RawB = &g
		}
	}

	st, err := golden.CompareFiles(files[0], files[1], opts)
	if err != nil {
		fmt.Fprintf(stderr, "goldendiff: %v\n", err)
		return 2
	}
	violations := tol.Check(st)
	pass := len(violations) == 0

	if asJSON {
		if violations == nil {
			violations = []string{}
		}
		enc := json.NewEncoder(stdout)
		enc.SetIndent("", "  ")
		if err := enc.Encode(result{A: files[0], B: files[1], Pass: pass, Violations: violations, Stats: st}); err != nil {
			fmt.Fprintf(stderr, "goldendiff: %v\n", err)
			return 2
		}
	} else {
		report(stdout, st, violations)
	}
	if !pass {
		return 1
	}
	return 0
}

func report(w io.Writer, st golden.Stats, violations []string) {
	fmt.Fprintf(w, "size        %dx%d, %d channel(s) compared at %d bits\n", st.Width, st.Height, st.Channels, st.Depth)
	if st.Exact {
		fmt.Fprintf(w, "exact       yes\n")
	} else {
		fmt.Fprintf(w, "exact       no (%d of %d pixels differ)\n", st.DiffPixels, st.Pixels)
	}
	fmt.Fprintf(w, "max abs     %.4g (8-bit units; %d native)\n", st.MaxAbs, st.MaxAbsNative)
	fmt.Fprintf(w, "mean abs    %.4g\n", st.MeanAbs)
	if st.Exact {
		fmt.Fprintf(w, "psnr        inf\n")
	} else {
		fmt.Fprintf(w, "psnr        %.2f dB\n", st.PSNR)
	}
	if st.HasDE {
		fmt.Fprintf(w, "deltaE2000  mean %.4g  p99 %.4g  max %.4g\n", st.MeanDE, st.P99DE, st.MaxDE)
	}
	if len(violations) == 0 {
		fmt.Fprintf(w, "result      PASS\n")
	} else {
		fmt.Fprintf(w, "result      FAIL: %s\n", strings.Join(violations, "; "))
	}
}
