# OKPhotos imaging pipeline (contract)

Status: **contract**, frozen by WP-00 from `PLAN.md` sections 7.1–7.3, 7.6 and 7.7. Change it only
in a commit whose subject starts with `contract:`.

Readers: track A (A1–A8b, the C core), WP-C3 (the cgo bridge and render sessions), WP-B5 (import
uses `okphotoctl` as a worker), WP-E3 (proxies).

Related contracts: `core/include/okphoto.h` (the C API; the header is authoritative for
signatures and ownership rules), `docs/PARAMS.md` (develop parameters).

Contents: 1 camera support · 2 camera profiles · 3 stages · 4 colour and number conventions ·
5 the base image · 6 geometry · 7 render, views and histogram · 8 metadata JSON · 9 synthetic
chart · 10 `okphotoctl` · 11 source layout and build · 12 C rules · 13 performance targets ·
14 what is a stub today · 15 decisions beyond PLAN.md

---

## 1. Camera support (PLAN 7.1)

Verified against the owner's drive: the headers of all 12,608 readable RAW files were read and
twelve files were run through LibRaw. WP-S0's findings are in `tools/corpus/REPORT.md`.

| Camera | Model string | Container and compression | Bits | Stored raw size | Embedded JPEG |
|---|---|---|---|---|---|
| Leica Q2 | `LEICA Q2` | DNG 1.4, uncompressed packed (compression 1) | 14 | 8424 × 5632 | 8368 × 5584 |
| Sony A7C II | `ILCE-7CM2` | ARW, lossy compressed ARW2 (compression 32767) | 14 | 7040 × 4688 | 7008 × 4672 |
| Sony RX100 VII | `DSC-RX100M7` | ARW, lossy compressed ARW2 | 12 | 5504 × 3672 | 1616 × 1080 |
| Sony A7 IV | `ILCE-7M4` | ARW, lossy compressed ARW2 | 14 | 7040 × 4688 | 6224 × 4672 on the sample |

Rules that follow from it:

- **Two decoders in v1**: packed 14-bit DNG and Sony ARW2 (12- and 14-bit). Lossless-JPEG DNG,
  uncompressed ARW and Sony lossless tiles are WP-A2b, after v1. A file in such a format opens,
  reports its metadata and embedded preview, and has `developable: false` with
  `reason: "unsupported_compression"`.
- **The A7 IV is a fourth body**: same container and compression as the A7C II, its own profile.
- **CFA layout and active area are read from each file.** Nothing about geometry is hard-coded per
  model (LibRaw reports a different Bayer phase for the Q2 than for the Sony bodies; the A7 IV
  film scans carry an in-camera crop).
- **The embedded JPEG is full resolution on the Q2 and both A7 bodies**, so culling at 1:1 needs
  no RAW decode. The RX100 VII embeds 1616 × 1080 only; its previews are rendered.
- **Files without lens data** (the sampled A7C II files) take the no-op path for lens corrections
  and report `lens_data` all false.
- **Truncated files** (strip or tile data past the end of the file) open successfully with
  `truncated: true`, `developable: false`, `reason: "truncated"`; their embedded preview is served
  when it lies inside the file. No input may crash the parser: every read is bounds-checked
  against the mapped length.
- **Other kinds**: JPEG is handled in Go (`image/jpeg`), not by the core. Baseline TIFF (8- and
  16-bit RGB, uncompressed and LZW) is read by the core for thumbnails and previews (WP-A8b);
  Develop is disabled for it in v1. HEIC, video and everything else have no preview.

## 2. Camera profiles (PLAN 7.2)

A profile is a checked-in JSON file per camera in `profiles/`, compiled into the library by a
generator (WP-A3).

| Field | Leica Q2 | Sony bodies (A7C II, A7 IV, RX100 VII) |
|---|---|---|
| Colour matrices | read from the DNG (ColorMatrix1/2, ForwardMatrix, calibration illuminants); the profile holds fallbacks | per-model matrix in the profile |
| White balance | AsShotNeutral | as-shot levels from the maker data (encrypted SR2 block) |
| Black and white levels, active area | DNG tags | maker data, with profile fallbacks |
| Base look | BaselineExposure plus a standard tone curve | standard tone curve per model |
| Lens corrections | DNG opcode lists | embedded distortion, vignetting and CA parameters |

- **Matrix and level values are never typed from memory.** `tools/profile-dump` (WP-A3) links
  LibRaw at development time and dumps them from a sample file; the profile JSON records that
  provenance. LibRaw is a development-time oracle only and is never linked into the product.
- Profile ids are lower-case `a-z 0-9 _ - .`, at most 31 characters (they are the values of the
  `profile` parameter), for example `leica_q2` or `sony_ilce-7cm2`. WP-A3 fixes the four ids.
- Lens corrections are required for v1 (WP-A7): the Q2 and RX100 VII rely on software distortion
  correction.
- The Q2 crop modes (35/50/75 mm) and Sony in-camera aspect crops become the image's default crop
  (PARAMS.md section 7), never a hard crop of the base.
- Vendor looks are not reproduced.

## 3. Stages (PLAN 7.3)

Float32, linear, scene-referred until the output transform. Working space: linear Rec.2020, D65.

```
 1 unpack CFA (uint16)
 2 linearize: black subtract, white normalise, (DNG linearization table)
 3 pre-demosaic gain: DNG GainMap, as-shot white balance, highlight clip handling
 4 demosaic: 2x2 binning for preview scales; Malvar-He-Cutler for full resolution (v1)
 5 lens geometry: distortion and CA warp, vignetting gain
 6 camera RGB → XYZ (profile, dual-illuminant) → working space
 ───────────────────────────────────────────── base image (section 5)
 7 white balance delta (user temp/tint relative to as-shot)
 8 exposure
 9 tone: highlights, shadows, whites, blacks (global, luminance based in v1)
10 base curve (profile look) + contrast + user curve
11 colour: vibrance, saturation, HSL bands, in Oklab
12 crop, rotate, flip, resample
13 output: gamut map → sRGB (Display P3 later) → transfer curve → dither → 8 bit (or 16)
14 (export) output sharpening, JPEG/TIFF encode with ICC and EXIF
```

| Stages | Function | Owner | Runs |
|---|---|---|---|
| 1–6 | `okp_base_build` | A2 (1), A4 (2–4, 6), A7 (5), A3 (6 maths) | once per opened photo and scale; cancellable |
| 7–13 | `okp_render`, `okp_histogram` | A5 (scalar reference), A6 (SIMD), A7 (stage 12 resampling) | on every slider change |
| 1–14 | `okp_export` | A8b | per export, tile based |

Design points:

- The base image does not depend on any slider. It does depend on the three `lens.*` switches,
  which are passed to `okp_base_build` as flags (section 5); toggling one rebuilds the base. It is
  cached per open photo at a preview scale.
- White balance is applied before demosaicing at its as-shot value; the user's change is a
  relative gain at stage 7. Changing temperature never re-runs the demosaic. Export uses the same
  order, so preview and export match.
- Full resolution is tile based. For 1:1 only the visible tiles are demosaiced and cached; a
  47 MP float image is never held whole in memory.
- Every stage has a scalar reference implementation. SIMD versions are tested against it.
- A better demosaic and locally adaptive highlights/shadows are later upgrades behind the same
  parameters.

## 4. Colour and number conventions

- **Working space**: linear light, Rec.2020 primaries, D65 white. Values are scene-referred:
  `1.0` is the sensor's white level after white balance; values above 1.0 are valid highlight
  headroom and must survive until stage 9; small negative values can appear after stage 6 and must
  be tolerated (never `sqrt`/`pow` of a negative, never NaN out).
- **Output**: sRGB primaries, D65, the sRGB transfer curve of IEC 61966-2-1. Conversion between
  the two linear spaces uses the matrices of ITU-R BT.2087 (exported as `okp__rec2020_to_srgb` and
  `okp__srgb_to_rec2020` from `core/src/pipeline/chart.c`).
- **8-bit output** is `round(encoded × 255)`; 16-bit output is `round(encoded × 65535)` in native
  byte order. Alpha, where a format has it, is opaque.
- **Pixel coordinates**: pixel `(i, j)` covers `[i, i+1) × [j, j+1)`; its centre is
  `(i + 0.5, j + 0.5)`; the origin is the top-left corner. Normalised coordinates divide by the
  image size, so the image is `[0,1] × [0,1]` whatever its resolution.
- **Row order** is top to bottom everywhere.
- **NaN and Inf** never leave the library: outputs are clamped integers.

## 5. The base image

`okp_base_build(img, scale)` with `scale` 1, 2, 4 or 8 returns the image after stage 6:

- size `(W / scale, H / scale)` rounded down, at least 1 × 1, where `W × H` is the scale-1 size
  (`okp_image_info.width/height`: the active area after demosaicing);
- **sensor orientation**: EXIF orientation is *not* applied to the base (section 6 applies it);
- with the lens corrections named by the `lens` argument applied (`OKP_LENS_*` flags; WP-A7).
  Lens corrections are the one part of the params that belongs to the base and not to the render:
  the caller builds the base with `okp_params_lens_flags(params)`, keys its base cache on that
  value, and rebuilds when it changes. `okp_render` does not consult the lens switches.

Internal layout (`struct okp_base` in `core/src/okp_internal.h`, the hand-over point between A4
and A5):

- preview scales (2, 4, 8) and synthetic images hold the whole picture: interleaved RGB float32,
  3 floats per pixel, rows `stride` floats apart (`stride ≥ 3 × width`, a multiple of 16 floats so
  every row starts 64-byte aligned);
- scale 1 of a file-backed image is tile based with an LRU tile cache bounded by
  `okp_ctx_opts.tile_cache_bytes`; `px` is NULL and A4 defines the tile accessors beside the
  struct. A5 samples through those accessors.

## 6. Geometry: from the base to the developed image

```
base ──EXIF orientation──▶ upright ──crop rect + angle──▶ cropped ──rotate──▶ ──flip_h──▶ developed
```

Implemented once, as pure maths, in `core/src/geometry/developed.c` (`okp__geom_init`,
`okp__geom_dev_to_base`) and tested in `core/tests/test_geometry.c`. Render and export both go
through it. For a point `(u, v)` of the developed image in normalised coordinates:

1. **Undo flip**: if `flip_h`, `u ← 1 − u`.
2. **Undo rotate** (clockwise by `rotate`), giving `(s, t)` in the cropped picture:
   `0: (u, v)` · `90: (v, 1 − u)` · `180: (1 − u, 1 − v)` · `270: (1 − v, u)`.
3. **Crop**: with `Wu × Hu` the upright size, `cw = crop.w·Wu`, `ch = crop.h·Hu`, centre
   `(cx, cy) = (crop.x·Wu + cw/2, crop.y·Hu + ch/2)`, `a = crop.angle` in radians and
   `(lx, ly) = ((s − ½)·cw, (t − ½)·ch)`:
   `ux = cx + lx·cos a + ly·sin a`, `uy = cy − lx·sin a + ly·cos a`.
   A positive angle therefore turns the picture clockwise inside the crop frame.
4. **Undo EXIF orientation**, with `W × H` the base size (`Wu × Hu` is `H × W` for 5–8):

   | Orientation | Meaning | `(bx, by)` |
   |---|---|---|
   | 1 | upright | `(ux, uy)` |
   | 2 | mirrored left-right | `(W − ux, uy)` |
   | 3 | rotated 180° | `(W − ux, H − uy)` |
   | 4 | mirrored top-bottom | `(ux, H − uy)` |
   | 5 | transposed | `(uy, ux)` |
   | 6 | needs 90° clockwise | `(uy, H − ux)` |
   | 7 | transverse | `(W − uy, H − ux)` |
   | 8 | needs 270° clockwise | `(W − uy, ux)` |

`(bx, by)` are continuous base pixel coordinates (section 4). A sample outside `[0,W] × [0,H]`
is black.

**Developed size** at a base's scale: `round(cw) × round(ch)`, each at least 1, exchanged when
`rotate` is 90 or 270 (`okp_render_size`). With `OKP_VIEW_NO_CROP` the crop rectangle is the whole
upright image and the angle is 0; rotate and flip still apply.

## 7. Render, views and histogram

`okp_render(base, params, view, fmt, dst, stride, cancel, err)` renders stages 7–13 for one view.

- A **view** is a rectangle `x, y, w, h` of the developed image in normalised coordinates plus an
  output size `out_w × out_h` in pixels (`1..16384`; the API limits it to 8192). Output pixel
  `(ox, oy)` shows the developed point
  `(x + (ox + ½)/out_w · w, y + (oy + ½)/out_h · h)`. The rectangle is resampled to exactly the
  output size; the caller keeps the aspect ratio.
- **Choosing the scale** is the caller's job (WP-C3): use the smallest base whose developed pixel
  density covers the view (`w × developed_width ≥ out_w`), and scale 1 tiles for 1:1.
- **Resampling** (WP-A7): area-weighted when reducing, at least bilinear when enlarging. The stub
  is bilinear point sampling.
- **Formats**: `OKP_PIX_RGBA8` (the interactive format), `RGB8`, `RGBA16`, `RGB16`.
- **Colour space**: sRGB in v1. `OKP_CS_DISPLAY_P3` is reserved and returns `unsupported`.
- **Threads**: one render per base at a time (the caller serialises); renders on different bases
  run in parallel. Internally a render may use the context's worker pool (WP-A6).
- **Cancellation**: a raised `okp_cancel` makes the call return `cancelled` within about 10 ms.
  The destination then holds unspecified pixels.
- **Determinism**: the same base, params, view and format give the same bytes on one machine and
  build. Scalar and SIMD paths may differ by at most 1 code value in 8-bit output (WP-A6 tests
  this).

`okp_histogram(base, params, hist)` renders the whole developed image (crop applied) reduced so
its long edge is at most 1024 pixels and counts 8-bit sRGB values: `hist[0..2]` are R, G, B and
`hist[3]` is luma, `round(0.2126 R + 0.7152 G + 0.0722 B)` of the encoded values. Each row sums to
the number of sampled pixels. Bins 0 and 255 show clipping.

## 8. Metadata JSON (`okp_meta_json`, `okphotoctl meta`)

One object. Every key is always present; unknown values are `null`. WP-A1 implements it for
files; the synthetic image already returns this shape.

```json
{
  "v": 1,
  "format": "dng",
  "make": "LEICA CAMERA AG",
  "model": "LEICA Q2",
  "lens": "SUMMILUX 1:1.7/28 ASPH.",
  "captured_at": "2026-12-03T09:14:22",
  "utc_offset": "+09:00",
  "iso": 200,
  "shutter": 0.004,
  "aperture": 1.7,
  "focal": 28,
  "focal35": 28,
  "orientation": 1,
  "width": 8368,
  "height": 5584,
  "raw": {
    "width": 8424, "height": 5632, "bits": 14,
    "compression": "dng_packed",
    "cfa": "RGGB",
    "active_area": [0, 0, 8392, 5632],
    "black": [512, 512, 512, 512],
    "white": 16383
  },
  "default_crop": {"x": 0, "y": 0, "w": 1, "h": 1},
  "profile": "leica_q2",
  "wb_as_shot": {"temp": 5150, "tint": 6},
  "preview": {"width": 8368, "height": 5584, "bytes": 4812345},
  "lens_data": {"distortion": true, "vignette": true, "ca": false},
  "gps": null,
  "developable": true,
  "reason": null,
  "truncated": false
}
```

| Key | Meaning |
|---|---|
| `v` | version of this shape: 1 |
| `format` | `dng`, `arw`, `tiff` or `synthetic` |
| `make`, `model`, `lens` | strings as recorded (trimmed), or `null`. `model` is what profiles and the `camera` filter match |
| `captured_at` | EXIF DateTimeOriginal as camera wall-clock time, `YYYY-MM-DDTHH:MM:SS`, no zone; `null` when absent or unparsable |
| `utc_offset` | EXIF OffsetTimeOriginal (`"+09:00"`) or `null`. The API calls it `captured_offset` |
| `iso`, `shutter` (seconds), `aperture` (f-number), `focal` (mm), `focal35` | numbers or `null`. A recorded 0 (adapted manual lens) is reported as `null` |
| `orientation` | EXIF orientation 1–8; 1 when absent |
| `width`, `height` | the scale-1 base size: the active area after demosaicing, sensor orientation (equals `okp_image_info`) |
| `raw` | `null` for non-RAW. `compression`: `dng_packed`, `arw2`, `dng_ljpeg`, `arw_uncompressed`, `arw_lossless`, `other`. `cfa`: the 2 × 2 pattern at the active area's origin, row-major (`RGGB`, `BGGR`, `GRBG`, `GBRG`). `active_area`: `[x, y, w, h]` in stored raw pixels. `black`: per CFA position in `cfa` order. `white`: the saturation level |
| `default_crop` | the camera-recorded crop as a fraction of the upright image (`{0,0,1,1}` when none); the image-default `crop` of PARAMS.md section 7 |
| `profile` | id of the matching camera profile, or `null` |
| `wb_as_shot` | the as-shot white balance as `{temp, tint}` on the scales of PARAMS.md, or `null` (WP-A3) |
| `preview` | the largest embedded JPEG: pixel size and byte length, or `null` |
| `lens_data` | which corrections the file carries data for |
| `gps` | `{"lat": deg, "lon": deg, "alt": metres or null}` or `null` |
| `developable` | `okp_base_build` can produce pixels (`OKP_IMG_DEVELOPABLE`) |
| `reason` | `null` when developable; otherwise `truncated`, `unsupported_compression`, `unsupported_camera` (no profile), `reduced_size_raw` (Sony M/S modes), `not_raw` (TIFF) |
| `truncated` | pixel data runs past the end of the file |

Privacy: this JSON carries GPS and serial-free EXIF of the owner's photos. It goes into the
catalog and never into git, test fixtures or logs (PLAN 10.1).

## 9. Synthetic chart

`okp_open_synthetic(ctx, W, H)` (16..16384 each) opens a built-in test chart as if it were a
decoded photo. It is permanent API: tests, benches, the wave-0 UI and `GET /api/dev/chart` use it,
and it lets A5, C3 and D3 work before any decoder exists.

The chart is a **pure function of normalised position** (`okp__chart_rgb(u, v)`), sampled at pixel
centres, so every size and scale shows the same picture. Defined in linear sRGB, stored in the
working space. `u` runs left to right, `v` top to bottom:

| Region | Content (linear sRGB) | sRGB 8-bit at default params |
|---|---|---|
| frame, 0.4 % on every side | 18 % grey | 118 |
| corners, 5 % squares inside the frame | top-left red, top-right green, bottom-left blue, bottom-right white (identify rotation and flips) | 255 in the lit channels |
| `v < 0.30` | eight colour bars at 75 %: white, yellow, cyan, green, magenta, red, blue, black | 225 in the lit channels |
| `0.30 ≤ v < 0.42` | linear ramp 0 → 1 | |
| `0.42 ≤ v < 0.50` | highlight ramp 0 → 4 (scene values above white, for highlight recovery) | clips to 255 from `u = 0.25` |
| `0.50 ≤ v < 0.62` | 16 grey steps evenly spaced in sRGB code values | 17 × step |
| `0.62 ≤ v < 0.82` | hue sweep 0 → 360° at value 0.8: fully saturated above `v = 0.72`, half saturated below | |
| `v ≥ 0.82`, `u < 0.5` | zone plate (resampling and aliasing) | |
| `v ≥ 0.82`, `u ≥ 0.5` | six memory-colour patches: two skin tones, sky, foliage, sand, dark grey | |

`core/tests/test_render.c` pins the values in the right-hand column.

## 10. `okphotoctl`

The CLI over the library: tests, golden images, benches, batch export, and the daemon's
out-of-process worker for the first decode of every imported file (a malformed file can then
only crash the worker; a worker killed by a signal marks the file as undecodable).

```
okphotoctl version
okphotoctl meta SOURCE
okphotoctl preview SOURCE --out FILE.jpg
okphotoctl params default [SOURCE]
okphotoctl params check JSON|@FILE|-
okphotoctl render SOURCE --out FILE [--scale 1|2|4|8] [--params JSON|@FILE]
                  [--width N] [--height N] [--view X,Y,W,H] [--no-crop] [--format ppm|rgba8|rgb16]
okphotoctl histogram SOURCE [--scale N] [--params JSON|@FILE]
okphotoctl export SOURCE --out FILE [--params JSON|@FILE] [--format jpeg|tiff8|tiff16]
                  [--quality N] [--max-width N] [--max-height N]
```

- `SOURCE` is a file path, or `synthetic:WxH` for the chart.
- **Results** go to stdout as one JSON object on one line (`meta` prints the metadata JSON of
  section 8, `params` the params document, `render` `{"width","height","format","scale",
  "developed_width","developed_height"}`, `histogram` `{"r":[256],"g":[256],"b":[256],"luma":[256]}`).
- **Errors** go to stderr as `{"error": NAME, "message": TEXT}` plus `"field"` for params
  errors. `NAME` is `okp_status_name`: `invalid`, `nomem`, `io`, `format`, `unsupported`,
  `truncated`, `limit`, `params`, `not_found`, `cancelled`, `not_implemented`, `internal`.
- **Exit status**: 0 success · 2 usage error · 3 the library returned an error. Death by signal
  means a crash in the core.
- `render` writes the developed image at the base's scale by default; `--width` or `--height`
  alone keeps the aspect ratio. `ppm` is binary P6 (8-bit RGB); `rgba8` and `rgb16` are headerless
  (use `tools/goldendiff --raw WxH:fmt`).
- `export` writes to `FILE.part` and renames, so a failed export leaves no partial file.
- Tests find the binary through the environment variable `OKPHOTOS_CTL` (set by the Makefile).

## 11. Source layout and build

```
core/include/okphoto.h      the public API (contract)
core/src/okp_internal.h     internal structs and helpers shared across packages (okp__ prefix)
core/src/util/              errors, buffers, aligned alloc, cancel flags, JSON reader, context
core/src/container/         image.c (API entry points), synthetic.c, open.c (A1: TIFF/EXIF/DNG/ARW)
core/src/decode/            A2: dng_packed.c, arw2_lossy.c; A2b: lj92.c, arw_lossless.c, arw_raw.c
core/src/profile/           A3: generated profile table, matching, dual-illuminant maths
core/src/pipeline/          params.c, chart.c, base.c (A4), render.c (A5), stage files
core/src/geometry/          developed.c (the mapping of section 6), lens.c (A7), warp, resample
core/src/encode/            jpeg.c (A8a), export.c, icc.c, exif_write.c, tiff.c (A8b)
core/src/simd/              dispatch.c (A6); kernels as <name>.c (scalar), <name>_avx2.c, <name>_neon.c
core/src/cli/               okphotoctl.c
core/tests/                 okp_test.h, test_*.c, bench_*.c, fuzz_*.c, corpus/<fuzz target>/
```

`core/core.mk` finds everything by wildcard: a new `.c` file under `core/src/<dir>/` joins
`libokphoto.a`; a new `core/tests/test_*.c` is built and run by `make test`; `bench_*.c` by
`make bench`; `fuzz_*.c` by `make fuzz`. `*_avx2.c` files are compiled only on x86-64 (with
`-mavx2 -mfma`), `*_neon.c` only on arm64. No package needs to edit a makefile to add a file.

**Taking over a stub.** Each stub file is owned by one work package, named in its first comment:
`container/open.c` (A1), `decode/decode.c` (A2), `profile/profile.c` (A3), `pipeline/base.c`
(A4), `pipeline/render.c` (A5), `simd/dispatch.c` (A6), `geometry/lens.c` (A7), `encode/jpeg.c`
(A8a), `encode/export.c` (A8b). The owner replaces the body and makes the file's `okp__cap_*`
function return 1; `okp_capabilities()`, `okphotoctl version` and `GET /api/status` then report
the capability. The argument checks at the top of each public function are part of the contract
(the tests in `core/tests/test_api.c` pin them) and stay.

**Tests.** `core/tests/okp_test.h` is the whole harness (`CHECK`, `CHECK_EQ_INT`, `CHECK_NEAR`,
`CHECK_STR`, `RUN`). Tests that need real RAW files are Go tests named `TestSamples*` that drive
`okphotoctl` (docs/SAMPLES.md); C unit tests use synthetic input only.

## 12. C rules (PLAN 4 and 7.6)

- C11, `-Wall -Wextra -Wshadow -Wformat=2`, clean on gcc and clang. Runtime dependencies: libc,
  libm, pthreads. Nothing else is linked, on any platform.
- MIT licence. No code from GPL or LGPL projects (darktable, RawTherapee, LibRaw, rawspeed).
  Implement from specifications and papers and cite them in comments.
- SIMD kernels with runtime dispatch: AVX2+FMA on x86-64, NEON on arm64, a scalar reference
  always, selectable with `OKP_CTX_NO_SIMD`.
- A pthread worker pool schedules cache-sized tiles or row strips. ARW2 rows decode in parallel.
- `mmap` for input files, which are always SSD copies (inbox or cache), never a file on a storage
  root. Arena allocators for per-render scratch; no per-pixel `malloc`. Pixel buffers are 64-byte
  aligned (`okp__aligned_alloc`).
- `restrict`, aligned allocation, branch-free inner loops, lookup tables for curves and transfer
  functions.
- Every parser bounds-checks against the mapped length. Fuzz targets exist for the container
  parser, each decoder and the params JSON (`core/tests/fuzz_*.c`). `make core-asan` runs the C
  tests under ASan and UBSan.
- No global mutable state except tables initialised once (`pthread_once`). No function prints,
  exits or installs signal handlers. Thread-local "last error" does not exist: every fallible
  function takes `okp_err *`.
- Go never hands C a pointer that C keeps; C never calls back into Go.

## 13. Performance targets (PLAN 7.7)

Validated by `make bench` on this machine (24 threads, AVX2) and on Apple Silicon. WP-A6 turns
them into pass/fail budgets.

| Operation | Target |
|---|---|
| Slider change to new frame, 2048 px preview | ≤ 33 ms end to end, ≤ 16 ms in C |
| Open a cached 47 MP photo in Develop (preview base) | ≤ 300 ms |
| Full-resolution 47 MP export to JPEG | ≤ 1.5 s |
| Thumbnail + 2048 px preview during import | ≤ 250 ms per photo |
| Grid thumbnail served from SSD | ≤ 5 ms |

The wave-0 stub renders a 2092 × 1396 frame in about 70 ms single-threaded on this machine
(`core/tests/bench_render.c`); it is not gated.

## 14. What is a stub today

`okp_capabilities()` after WP-00: `synthetic`, `params`.

| Function | State after WP-00 |
|---|---|
| `okp_version`, `okp_abi_version`, `okp_capabilities`, `okp_status_name`, `okp_pixfmt_bytes` | real |
| `okp_ctx_new/free`, `okp_buf_free`, `okp_cancel_*`, `okp_pixels_alloc/free` | real (no thread pool yet) |
| `okp_open_synthetic`, `okp_close`, `okp_image_get_info`, `okp_meta_json` | real for synthetic images |
| `okp_params_init/default/parse/json` | real (no image-specific defaults until A7) |
| `okp_base_build`, `okp_base_free`, `okp_base_get_info` | real for synthetic images at all four scales; `not_implemented` for files (A4) |
| `okp_render_size` | real |
| `okp_render`, `okp_histogram` | **stub**: geometry (bilinear), `exposure`, plain sRGB output transform; all other parameters ignored (A5) |
| `okp_open_path`, `okp_open_mem`, `okp_embedded_preview` | `not_implemented` (A1) |
| `okp_jpeg_encode` | `not_implemented` (A8a) |
| `okp_export` | `not_implemented` (A8b) |

## 15. Decisions beyond PLAN.md

1. **Every fallible function takes a trailing `okp_err *`** (PLAN 7.5 sketched some without it).
   A goroutine can change OS thread between two cgo calls, so thread-local error state is out.
2. **Added to the 7.5 list**: `okp_open_synthetic`, `okp_image_get_info`, `okp_base_get_info`,
   `okp_render_size`, `okp_params_init`, `okp_params_json`, `okp_params_lens_flags`, `okp_cancel_new/free/request/reset/
   requested`, `okp_buf_free`, `okp_pixels_alloc/free`, `okp_capabilities`, `okp_status_name`,
   `okp_pixfmt_bytes`, version functions.
3. **`OKP_E_NOT_IMPLEMENTED`** is its own status so callers and tests can tell a stub from a file
   the core cannot handle.
4. **Cancel flags are C allocations** with atomic access through functions (cgo cannot express
   `_Atomic` struct members).
5. **Views are normalised rectangles of the developed image**, independent of the base scale;
   `OKP_VIEW_NO_CROP` exists for the crop tool.
15. **`okp_base_build` takes lens flags.** PLAN 7.5 gave it no way to know the `lens.*` switches,
    although lens correction is stage 5 and therefore part of the base.
    `okp_params_lens_flags` derives the flags from a params struct.
6. **`rotate` and `flip_h` are relative to the camera orientation**; the EXIF orientation is
   applied by the core, never by the caller.
7. **Crop angle sign**: positive turns the picture clockwise.
8. **Base size rounds down** (`W / scale`).
9. **`okp_histogram` works on a copy reduced to 1024 px** and reports luma as a fourth channel.
10. **JPEG options carry raw ICC and EXIF blobs**, so the encoder (A8a) needs no knowledge of
    either; `okp_export` (A8b) builds them.
11. **Cancel for export and JPEG encode** travels in the options struct, keeping the 7.5
    signatures.
12. **Truncated files open with `OKP_OK`** and are flagged, so import can still read their
    metadata and preview.
13. **Metadata JSON shape** (section 8) and the **`okphotoctl` interface** (section 10).
14. **The synthetic chart** layout (section 9), including a highlight ramp above white.
