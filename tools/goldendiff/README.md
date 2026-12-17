# goldendiff

Compares two images, or raw pixel buffers, against a tolerance. It is the tool behind the golden
tests of the imaging core and the render path: a test renders something, and `goldendiff` says
whether the result is close enough to the stored reference.

It is a thin CLI over the Go package `okphotos/core/tests/helpers/golden`, which the optional
offline core quality/reference tests call directly. Pure Go, standard library only.

```
make goldendiff
# or: (cd tools/goldendiff && go build -o ../../build/goldendiff .)
build/goldendiff [flags] A B
```

Flags may come before, between or after the two files, with one or two dashes.

## Inputs

| Kind | How it is recognised | Notes |
|---|---|---|
| PNG | file content | 8- and 16-bit, gray, RGB, RGBA, paletted |
| JPEG | file content | read as 8-bit RGB or gray |
| PPM (`P6`), PGM (`P5`) | file content | binary only; maxval 255 or 65535; 16-bit samples big-endian (the Netpbm rule) |
| raw buffer | extension `.raw` or `.bin` with `--raw`, or any file named by `--raw-a` / `--raw-b` | headerless, rows top-down, no row padding; the file length must match the geometry exactly |

Raw geometry is `WxH:fmt`, for example `2048x1365:rgba8`. Formats: `rgba8`, `rgb8`, `rgba16`,
`rgb16`, `gray8`, `gray16`. 16-bit raw samples are **little-endian**.

- `--raw WxH:fmt` applies to every argument whose extension is `.raw` or `.bin`.
- `--raw-a WxH:fmt` and `--raw-b WxH:fmt` apply to A or B whatever the file is called, and win
  over `--raw`.

Image files are identified by their first bytes, not by their names.

## What is compared

- The two images must have the same width and height. A size mismatch is an error (exit 2), not a
  failed comparison.
- Gray compares only with gray. RGB and RGBA compare on the colour channels; **alpha is compared
  only when both images have it**, and never enters ΔE.
- If either image is 16-bit the comparison runs at 16 bits; an 8-bit image is widened by `v × 257`,
  so an 8-bit file and its exact 16-bit widening are identical.

Reported statistics:

| Field (`--json`) | Meaning |
|---|---|
| `exact` | every compared sample is identical |
| `diff_pixels`, `pixels` | pixels with at least one differing sample, and the total |
| `max_abs_native` | largest absolute sample difference at the comparison depth |
| `max_abs`, `mean_abs` | the same in **8-bit units** (16-bit differences divided by 257), and the mean over all compared samples |
| `psnr` | dB over the compared samples; `null` in JSON (printed `inf`) when the images are identical |
| `has_de`, `mean_de`, `p99_de`, `max_de` | CIEDE2000 for colour images: RGB read as sRGB → linear → XYZ (D65) → CIELAB. Mean and 99th percentile are over all pixels; the percentile is rounded up to a multiple of 0.01 |

ΔE follows Sharma, Wu and Dalal, "The CIEDE2000 Color-Difference Formula: Implementation Notes,
Supplementary Test Data, and Mathematical Observations" (2005); the unit tests check the paper's
test pairs. Note that CIEDE2000 is strict near neutral: one 8-bit step in a single channel of a
dark gray is a ΔE of about 1.

## Tolerance

| Flag | Passes when |
|---|---|
| `--exact` | `exact` is true |
| `--max-abs N` | `max_abs ≤ N` (8-bit units) |
| `--mean-abs X` | `mean_abs ≤ X` (8-bit units) |
| `--min-psnr X` | `psnr ≥ X` dB |
| `--mean-de X` | `mean_de ≤ X` |
| `--p99-de X` | `p99_de ≤ X` |
| `--max-de X` | `max_de ≤ X` |

- Every flag given must pass.
- **With no tolerance flag the default is `--exact`.**
- A limit of `0` on a difference (`--max-abs 0`, `--mean-de 0`, …) means `--exact`.
- A ΔE flag on gray images fails, because there is no ΔE to check.

In Go, the same limits are the fields of `golden.Tolerance`; a zero field is not checked, and
`golden.CompareRGBA8` treats an all-zero tolerance as exact.

## Output

Without `--json`, a short report:

```
size        2048x1365, 3 channel(s) compared at 8 bits
exact       no (1832 of 2795520 pixels differ)
max abs     2 (8-bit units; 2 native)
mean abs    0.0004
psnr        74.31 dB
deltaE2000  mean 0.0005  p99 0  max 1.21
result      PASS
```

With `--json`, one object on stdout: `{"a", "b", "pass", "violations": [...], "stats": {...}}`.

`--diff-out FILE.png` writes a heat map: identical pixels are black; differing pixels run on a
logarithmic scale from dark blue (one 16-bit step) through green (about one 8-bit step) and yellow
to red (full scale).

## Exit codes

| Code | Meaning |
|---|---|
| 0 | within tolerance |
| 1 | out of tolerance |
| 2 | usage error, unreadable or malformed file, size or gray/colour mismatch |

## Examples

A golden test renders with `okphotoctl` and compares with the stored reference:

```sh
build/okphotoctl render synthetic:960x640 --scale 2 --out "$tmp/chart.ppm"
build/goldendiff --max-de 1.0 --mean-de 0.2 --diff-out "$tmp/chart.diff.png" \
    "$tmp/chart.ppm" testdata/golden/chart-s2.png
```

A headerless render (`--format rgba8` or `rgb16`) needs its geometry:

```sh
build/okphotoctl render synthetic:960x640 --format rgb16 --out "$tmp/chart.raw"
build/goldendiff --raw-a 960x640:rgb16 "$tmp/chart.raw" testdata/golden/chart-16.png --max-abs 1
```

A decoder test compares a CFA dump bit for bit with the dump of the LibRaw oracle
(`tools/corpus`: `okcorpus-oracle --dump-cfa`; both are uint16 little-endian, row-major):

```sh
build/goldendiff --raw 8424x5632:gray16 "$tmp/cfa.raw" "$tmp/oracle-cfa.raw"
```

A render endpoint returns RGBA8 over HTTP; compare the saved body with a golden PNG:

```sh
build/goldendiff --raw-a 1024x683:rgba8 "$tmp/frame.body" testdata/golden/frame.png --max-abs 1
```

A JPEG encoder test checks its PSNR budget against the source pixels:

```sh
build/goldendiff --min-psnr 40 "$tmp/encoded.jpg" "$tmp/source.ppm"
```

From a Go test:

```go
// Exact by default; OKPHOTOS_UPDATE_GOLDEN=1 rewrites the golden file instead of comparing.
if err := golden.CompareRGBA8(frame, w, h, "testdata/golden/chart.png", golden.Tolerance{MaxDE: 1}); err != nil {
    t.Fatal(err)
}
```

The `okphotoctl` interface is specified in `docs/PIPELINE.md` section 10; where golden files
live and which tolerances to use is in `docs/SAMPLES.md` section 5.
