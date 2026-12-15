# OKPhotos imaging pipeline (contract)

Status: **contract**, frozen by WP-00 from `PLAN.md` sections 7.1–7.3, 7.6 and 7.7. Change it only
in a commit whose subject starts with `contract:`.

Readers: track A (A1–A8b, the C core), WP-C3 (the cgo bridge and render sessions), WP-B5 (import
uses `okphotoctl` as a worker), WP-E3 (proxies).

Related contracts: `core/include/okphoto.h` (the C API; the header is authoritative for
signatures and ownership rules), `docs/PARAMS.md` (develop parameters).

Contents: 1 camera support (1.1 the formats of WP-A2b) · 2 camera profiles · 3 stages · 4 colour and number conventions ·
5 the base image · 6 geometry · 7 render, views and histogram · 8 metadata JSON · 9 synthetic
chart · 10 `okphotoctl` · 11 source layout and build · 12 C rules · 13 performance targets ·
14 what is a stub today · 15 decisions beyond PLAN.md · 16 stages 7–13 in detail
(16.10 the white-balance picker) · 17 stages 1–6 in detail · 18 lens corrections · 19 export,
stage 14 and the TIFF reader · 20 proxies · 21 the full-resolution demosaic (RCD) ·
22 develop brush layers · 23 presence: texture, clarity and dehaze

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
  uncompressed ARW and Sony lossless tiles were added by WP-A2b after v1 (section 1.1). A RAW
  file in a format or variant no decoder reads opens, reports its metadata and embedded
  preview, and has `developable: false` with `reason: "unsupported_compression"` (or
  `"not_raw"` when it holds no CFA image at all).
- **The A7 IV is a fourth body**: same container and compression as the A7C II, its own profile.
- **CFA layout and active area are read from each file.** Nothing about geometry is hard-coded per
  model (LibRaw reports a different Bayer phase for the Q2 than for the Sony bodies; the A7 IV
  film scans carry an in-camera crop).
- **The embedded JPEG is full resolution on the Q2 and both A7 bodies**, so culling at 1:1 needs
  no RAW decode. The RX100 VII embeds 1616 × 1080 only; its previews are rendered.
- **Files without lens data** (the sampled A7C II files with adapted lenses, the A7 IV film
  scans) take the no-op path for lens corrections and report `lens_data` all false. What each
  body's files carry and what is applied: section 18.
- **Truncated files** (strip or tile data past the end of the file) open successfully with
  `truncated: true`, `developable: false`, `reason: "truncated"`; their embedded preview is served
  when it lies inside the file. No input may crash the parser: every read is bounds-checked
  against the mapped length.
- **Other kinds**: JPEG files and embedded JPEG previews are decoded for thumbnails and previews
  by the core's JPEG decoder (`okp_jpeg_decode`, section 13.1; baseline and extended sequential
  Huffman JPEG), with Go's `image/jpeg` as the fallback for the variants it refuses; they are
  not developed. Baseline TIFF (8- and
  16-bit RGB or grey; uncompressed, LZW, Deflate or PackBits; strips or tiles; the horizontal
  predictor) is read by the core for thumbnails and previews, through `okp_export` (section
  19.6); Develop is disabled for it in v1. HEIC, video and everything else have no preview.

### 1.1 The formats of WP-A2b

No file on the owner's drive is in one of these formats (PLAN 7.1). They are read from their
specifications and checked on synthetic files: against an independent encoder in the unit
tests, and against LibRaw 0.22 (the oracle of the sample set) where LibRaw reads them.
`core/src/decode/decode.h` and the head of each file give the details and their sources.

| Codec (`raw.compression`) | Read | Refused (`unsupported_compression`) |
|---|---|---|
| `dng_ljpeg`: DNG Compression 7 (`lj92.c`) | CFA, one sample per pixel, strips or tiles; each chunk one ITU-T T.81 lossless (SOF3) stream with 1-4 interleaved components sampled 1 x 1, precision 2-16, predictors 1-7, restart intervals of whole lines; the samples fill the chunk row after row | other JPEG processes, subsampled components, several scans, a point transform, restarts inside a line, LinearRaw, more than one sample per pixel |
| `arw_lossless`: Sony lossless, full size (`arw_lossless.c`) | Compression 7, CFA, tiles; each tile a stream of tile width / 2 x tile height / 2 samples of 4 components, one per photosite of a 2 x 2 quad | the reduced-size M and S modes; any other tile layout |
| `arw_uncompressed` (`arw_raw.c`) | strips of 16-bit words (12- or 14-bit data); strips of packed 12-bit samples under Compression 1 | other packed sizes |

- **Agreement with LibRaw** (`core/tests/cfacheck/oracle_test.go`, needs `make corpus-tools`):
  bit for bit on tiled lossless JPEG DNGs (1-4 components, every predictor, 12-16 bits, edge
  padding, restart intervals with predictor 1, DNG 1.0 category-16 coding), a single-strip one,
  Sony lossless tiles and both uncompressed layouts. Two documented differences, where the
  core follows the specification: LibRaw reads only the first strip of a lossless JPEG DNG in
  several strips, and it codes the line after a restart marker with the scan's predictor where
  T.81 H.1.2.1 uses predictor 1 (the two agree for predictor 1).
- **Decoded chunks are cached.** A lossless JPEG chunk can only be decoded from its start, so
  each strip or tile is decoded once, on first use, into a cache that the image keeps until it
  is closed (up to 2 bytes per photosite of the stored raw image, on top of the mapped file).
  Tiles decode in parallel. The container validates every chunk header at open, so a variant
  that is not read is reported then rather than in Develop.
- **Checking real files later**: put them into `$OKPHOTOS_SAMPLES/extra/` (or name them in
  `OKPHOTOS_CFA_FILES`) and run `make corpus-tools test-samples`; `TestSamplesCFAFiles`
  compares the core's CFA with LibRaw's for each (docs/SAMPLES.md section 4).

## 2. Camera profiles (PLAN 7.2)

A profile is a checked-in JSON file per camera in `profiles/`, compiled into the library by a
generator (WP-A3).

| Field | Leica Q2 | Sony bodies (A7C II, A7 IV, RX100 VII) |
|---|---|---|
| Colour matrices | read from the DNG (ColorMatrix1/2, ForwardMatrix, calibration illuminants); the profile holds fallbacks | per-model matrix in the profile |
| White balance | AsShotNeutral | the WB levels of raw-IFD tag 0x7313 (plain; the encrypted SR2 block is not needed, `tools/corpus/REPORT.md`) |
| Black and white levels, active area | DNG tags, with profile fallbacks | raw-IFD tags 0x7310 and 0xC61D, with profile fallbacks; the level at which the sensor really clips (`linear_max`, 15360) is in no plain tag and comes from the profile |
| Base look | BaselineExposure plus a standard tone curve | standard tone curve per model |
| Lens corrections | DNG opcode lists | embedded distortion, vignetting and CA parameters |

- **Matrix and level values are never typed from memory.** `tools/profile-dump` (WP-A3) links
  LibRaw at development time and dumps them from a sample file; the profile JSON records that
  provenance. LibRaw is a development-time oracle only and is never linked into the product.
- Profile ids are lower-case `a-z 0-9 _ - .`, at most 31 characters (they are the values of the
  `profile` parameter). The four ids of v1: `leica_q2` (model string `LEICA Q2`),
  `sony_ilce-7cm2` (`ILCE-7CM2`), `sony_ilce-7m4` (`ILCE-7M4`), `sony_dsc-rx100m7`
  (`DSC-RX100M7`). A profile matches the EXIF Model string exactly; a RAW file whose model is
  in no profile is not developable (`reason: "unsupported_camera"`).
- The profile format (`okphotos-profile/1`), the provenance record every number carries, the
  generator and the stale check are specified in `profiles/README.md`; the internal API
  (lookup, stage 3 multipliers, stage 6 matrix, stage 7 matrix, levels) in
  `core/src/profile/profile.h`.
- **Temperature and tint** (PARAMS.md section 3) are defined by the profile maths: Robertson's
  isotemperature lines in CIE 1960 uv pick the white for `temp`; `tint` moves along the
  isotherm, 3000 units per unit of uv, positive towards green (so a higher tint renders more
  magenta). The camera multipliers of that white follow from the profile's matrices, which for
  two calibration illuminants are interpolated linearly in 1 / temperature (DNG 1.4,
  chapter 6). Towards green the tint is rolled off near the edge of the chromaticity diagram, so
  every pair of the parameter range is a real light (section 16.1).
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
 4 demosaic: 2x2 binning for preview scales; RCD (ratio-corrected, directional) for full
   resolution since wave 5 (section 21; Malvar-He-Cutler in v1, kept as the compare path)
 5 lens geometry: distortion and CA warp, vignetting gain
 6 camera RGB → XYZ (profile, dual-illuminant) → working space
 ───────────────────────────────────────────── base image (section 5)
 7 white balance delta (user temp/tint relative to as-shot)
 8 exposure
   (8b) dehaze (scene-linear atmospheric scattering / dark channel, section 23)
 9 tone: highlights, shadows, whites, blacks (luminance based; highlights and shadows locally adaptive, section 16.3)
10 base curve (profile look) + contrast + user curve (then display-linear clamp)
   (10b) presence: texture (band-pass) and clarity (midtone local contrast), luminance only (section 23)
11 colour: channel curves, vibrance, saturation, HSL bands, in Oklab
12 crop, rotate, flip, resample
13 output: gamut map → sRGB (Display P3 later) → transfer curve → dither → 8 bit (or 16)
14 (export) output sharpening, JPEG/TIFF encode with ICC and EXIF
```

| Stages | Function | Owner | Runs |
|---|---|---|---|
| 1–6 | `okp_base_build` | A2 (1), A4 (2–4, 6), A7 (5), A3 (6 maths) | once per opened photo and scale; cancellable |
| 7–13 | `okp_render`, `okp_histogram` | A5 (scalar reference), A6 (SIMD), A7 (stage 12 resampling) | on every slider change |
| 7 inverted | `okp_base_wb_pick` | A3 maths, C3 (section 16.10) | per WB-picker click |
| 1–14 | `okp_export` | A8b | per export: the render of stages 1–13 strip by strip, then 14 (section 19) |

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
- Both wave 5 upgrades are behind the same parameters. The better demosaic is done (section
  21): no parameter, no API and no preview pixel changed with it. Highlights and shadows are
  locally adaptive (section 16.3), behind the same two parameters.
- **Order of execution in a render.** The numbers above are the order in which the stages are
  *defined*. `okp_render` runs stage 12 first (it resamples the base to the output grid once, in
  scene-linear light) and then stages 7–11 and 13 on output pixels only. Stages 7 and 8 are linear
  and commute with resampling exactly; for the others this is the order a preview base already
  implies, since it is itself a reduction of the full-resolution image. Section 16 has the detail.

## 4. Colour and number conventions

- **Working space**: linear light, Rec.2020 primaries, D65 white. Values are scene-referred:
  `1.0` is the sensor's white level after white balance; values above 1.0 are valid highlight
  headroom and must survive until stage 9; small negative values can appear after stage 6 and must
  be tolerated (never `sqrt`/`pow` of a negative, never NaN out).
- **Output**: sRGB primaries, D65, the sRGB transfer curve of IEC 61966-2-1. Conversion between
  the two linear spaces uses the matrices of ITU-R BT.2087 (exported as `okp__rec2020_to_srgb` and
  `okp__srgb_to_rec2020` from `core/src/pipeline/chart.c`).
- **8-bit output** is `round(encoded × 255)` on average: it is dithered,
  `floor(encoded × 255 + d)` with an ordered pattern `d` of mean ½ that depends on the output
  pixel position only (section 16.8). A value that already sits on a code (black, white, a flat
  8-bit patch) is never changed by the dither. 16-bit output is `round(encoded × 65535)` in
  native byte order, not dithered. Alpha, where a format has it, is opaque.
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
- with the lens corrections named by the `lens` argument applied (`OKP_LENS_*` flags; section 18).
  Lens corrections are the one part of the params that belongs to the base and not to the render:
  the caller builds the base with `okp_params_lens_flags(params)`, keys its base cache on that
  value, and rebuilds when it changes. `okp_render` does not consult the lens switches.

Internal layout (`struct okp_base` in `core/src/okp_internal.h`, the hand-over point between A4
and A5):

- preview scales (2, 4, 8) and synthetic images hold the whole picture: interleaved RGB float32,
  3 floats per pixel, rows `stride` floats apart (`stride ≥ 3 × width`, a multiple of 16 floats so
  every row starts 64-byte aligned);
- scale 1 of a file-backed image is tile based with an LRU tile cache bounded by
  `okp_ctx_opts.tile_cache_bytes`; `px` is NULL and `tiles` is the cache. Every reader goes
  through `okp__base_read_rect` (`core/src/base/base.h`), which serves both kinds of base;
  section 17.6 has the cache, its bound and how `okp_render` reads it.

What the base of a RAW file covers, the scales, the highlight rule and the borders are defined
in section 17.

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
- **Resampling**: area-weighted when reducing, cubic (Catmull-Rom, overshoot limited) when
  enlarging, when shifting by a fraction of a pixel and under a crop angle (section 16.7). Up
  to 8× reduction per axis is filtered properly; beyond that the render undersamples, so pick
  a smaller base scale.
- **Formats**: `OKP_PIX_RGBA8` (the interactive format), `RGB8`, `RGBA16`, `RGB16`.
- **Colour space**: sRGB in v1. `OKP_CS_DISPLAY_P3` is reserved and returns `unsupported`.
- **Threads**: one render per base at a time (the caller serialises); renders on different bases
  run in parallel. Internally a render runs on the context's worker pool, in strips of rows
  (WP-A6; section 13).
- **Cancellation**: a raised `okp_cancel` makes the call return `cancelled` within about 10 ms.
  The destination then holds unspecified pixels.
- **Determinism**: the same base, params, view and format give the same bytes on one machine and
  build, whatever `okp_ctx_opts.threads` is (tested for 1, 2, 7 and 24 threads). Scalar and
  SIMD paths may differ by at most 1 code value in 8-bit output; WP-A6's AVX2 and NEON kernels
  are bit-identical to the scalar reference, so on x86-64 the two paths give the same bytes
  (tested on the goldens and every sample; on arm64 a compiler may fuse multiply-adds in the
  scalar files, and the 1-code bound is what holds there). The dither pattern is anchored at the top-left pixel of the *output buffer*, so two
  views of the same area with different origins can differ by one 8-bit code per channel; 16-bit
  views tile exactly (to rounding of the coordinates).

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
| `profile` | id of the camera profile that matches the model of a RAW file, or `null` (no profile lists the model; not a RAW file) |
| `wb_as_shot` | the as-shot white balance as `{temp, tint}` on the scales of PARAMS.md, or `null` (no profile, or the file records no white balance). The numbers are not rounded to whole kelvin: they are the 32-bit float values a params document holds, clamped to the ranges of PARAMS.md, so that `wb: {mode: "custom", temp, tint}` with exactly these values renders the same as `as_shot`. A UI rounds them for display |
| `preview` | the largest embedded JPEG: pixel size and byte length, or `null` |
| `lens_data` | which corrections the file carries data for that the core applies (section 18): a DNG `WarpRectilinear` (`distortion`; `ca` when it has three planes), `GainMap` or `FixVignetteRadial` (`vignette`); Sony tables whose status says the camera applies them. Sony's vignetting table is never applied, so `vignette` is false for ARW files. These are the switches of `lens` that change the picture |
| `gps` | `{"lat": deg, "lon": deg, "alt": metres or null}` or `null` |
| `developable` | `okp_base_build` can produce pixels (`OKP_IMG_DEVELOPABLE`) |
| `reason` | `null` when developable; otherwise `truncated`, `unsupported_compression`, `unsupported_camera` (no profile), `reduced_size_raw` (Sony M/S modes), `unsupported_opcode` (a DNG opcode that is not optional and that the core cannot apply, section 18.2), `not_raw` (TIFF) |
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

| Region | Content (linear sRGB) | sRGB 8-bit with look `linear` |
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

`core/tests/test_render.c` pins the values in the right-hand column. They are the chart's own
values, shown by `{"look":"linear"}` (no base curve). The generic defaults use look `standard`,
which keeps black, the 18 % frame (118), white and the pure corner markers where they are and
moves everything between: the 75 % bars render at about 234 to 239, the 50 % ramp at 199 instead
of 188.
`GET /api/dev/chart` renders with look `linear`. Reference renders for 21 sets of params are in
`testdata/golden/render/` (`core/tests/golden/render_golden_test.go`).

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
                  [--quality N] [--max-width N] [--max-height N] [--subsampling auto|444|420]
                  [--metadata all|no_gps|none] [--no-icc] [--no-sharpen]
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
- `export` writes to `FILE.part` and renames, so a failed export leaves no partial file. It
  prints `{"bytes": N}`. The options map onto `okp_export_opts` (section 19): `--quality`
  (0 = 90), `--max-width` / `--max-height` (0 = no limit), `--subsampling` (default `auto`),
  `--metadata no_gps` and `none` (`OKP_EXPORT_NO_GPS`, `OKP_EXPORT_NO_EXIF`), `--no-icc`,
  `--no-sharpen`. Without `--params` the generic defaults apply (like `render`); pass
  `params default SOURCE` for an image's own defaults. A TIFF source exports its pixels as
  stored (section 19.6): this is how import makes the previews of scans.
- Tests find the binary through the environment variable `OKPHOTOS_CTL` (set by the Makefile).

## 11. Source layout and build

```
core/include/okphoto.h      the public API (contract)
core/src/okp_internal.h     internal structs and helpers shared across packages (okp__ prefix)
core/src/util/              errors, buffers, aligned alloc, cancel flags, JSON reader, context
core/src/container/         image.c (API entry points), synthetic.c, open.c (A1: TIFF/EXIF/DNG/ARW)
core/src/decode/            A2: dng_packed.c, arw2_lossy.c; A2b: lj92.c, arw_lossless.c, arw_raw.c;
                            A8b: tiffrgb.c (the TIFF reader), inflate.c, lzw.c (LZW, PackBits)
core/src/profile/           A3: generated profile table, matching, dual-illuminant maths
core/src/pipeline/          params.c, chart.c, base.c (A4); stages 7-13 (A5): stages.h (the kernel
                            boundary), render.c (driver), plan.c, colourspace.c, wb.c, tone.c,
                            curves.c, colour.c, layers.c, resample.c, output.c
core/src/geometry/          developed.c (the mapping of section 6), lens.c (A7), warp, resample
core/src/encode/            jpeg.c, resize.c (A8a); export.c, icc.c, exif_write.c, tiff.c,
                            sharpen.c, stream.c (A8b; okp_export.h is their internal API)
core/src/simd/              dispatch.c (A6): CPU detection, OKPHOTOS_SIMD; okp_avx2.h, okp_neon.h helpers
                            SIMD kernels sit beside their stage: <name>.c (scalar), <name>_avx2.c,
                            <name>_neon.c, in any directory (pipeline/, base/, simd/)
core/src/util/pool.[ch]     the worker pool of a context (A6)
core/src/cli/               okphotoctl.c
core/tests/                 okp_test.h, test_*.c, bench_*.c, fuzz_*.c, corpus/<fuzz target>/,
                            golden/ (Go test over okphotoctl: reference renders of the chart),
                            exportcheck/ (Go test over okphotoctl: exports read back, section 19.8)
```

`core/core.mk` finds everything by wildcard: a new `.c` file under `core/src/<dir>/` joins
`libokphoto.a`; a new `core/tests/test_*.c` is built and run by `make test`; `bench_*.c` by
`make bench`; `fuzz_*.c` by `make fuzz`. `*_avx2.c` files, in any directory, are compiled only on
x86-64 (with `-mavx2 -mfma -ffp-contract=off`), `*_neon.c` only on arm64 (with
`-ffp-contract=off`); nothing else is compiled with them, so the library runs on any CPU of the
architecture. No package needs to edit a makefile to add a file. `make core-tsan` runs the C
tests under ThreadSanitizer; `make core-neon-check` compiles the NEON files for aarch64 with
clang on another machine, and `make core-neon-emul` runs their tests there through a C model of
the intrinsics (`core/tests/neon_emul/`; logic only, not an arm64 CPU).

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
  always, selectable with `OKP_CTX_NO_SIMD` per context or `OKPHOTOS_SIMD=scalar` in the
  environment for the whole process (read once). The SIMD kernels of WP-A6 compute exactly what
  the scalar ones compute, operation for operation (no fused multiply-add; `stages.h`,
  `base/base_simd.h`).
- A pthread worker pool per context schedules cache-sized tiles or row strips
  (`core/src/util/pool.h`): `okp_ctx_opts.threads - 1` workers started on first use and joined
  by `okp_ctx_free`; the calling thread works too. Any number of calls may use one context's
  pool at once; a piece may itself run a job on the pool (the calling thread then works on the
  inner job and waits only for pieces that are running, so nesting cannot deadlock); the cancel
  flag is read before every piece. ARW2 rows decode in parallel.
- `mmap` for input files, which are always SSD copies (inbox or cache), never a file on a storage
  root. Arena allocators for per-render scratch; no per-pixel `malloc`. Pixel buffers are 64-byte
  aligned (`okp__aligned_alloc`).
- `restrict`, aligned allocation, branch-free inner loops, lookup tables for curves and transfer
  functions.
- Every parser bounds-checks against the mapped length. Fuzz targets exist for the container
  parser, each decoder and the params JSON (`core/tests/fuzz_*.c`). `make core-asan` runs the C
  tests under ASan and UBSan.
- No global mutable state except tables initialised once (`pthread_once`; the instruction set
  and `OKPHOTOS_SIMD` are read that way). No function prints,
  exits or installs signal handlers. Thread-local "last error" does not exist: every fallible
  function takes `okp_err *`.
- Go never hands C a pointer that C keeps; C never calls back into Go.

## 13. Performance targets (PLAN 7.7)

Validated by `make bench` on this machine (24 threads, AVX2) and on Apple Silicon (not yet:
nothing has run on an arm64 machine). `make bench-gate` enforces them as the budgets of
`tests/bench/budgets.txt` (docs/GATES.md; best of three repetitions).

| Operation | Target |
|---|---|
| Slider change to new frame, 2048 px preview | ≤ 33 ms end to end, ≤ 16 ms in C |
| Open a cached 47 MP photo in Develop (preview base) | ≤ 300 ms |
| Full-resolution 47 MP export to JPEG | ≤ 1.5 s |
| Thumbnail + 2048 px preview during import | ≤ 250 ms per photo |
| Grid thumbnail served from SSD | ≤ 5 ms |

**Measured after WP-A6** on this machine (Intel Core Ultra 9 275HX: 8 performance and 16
efficiency cores, AVX2), which other work loads: the best of several runs at a load average of
2 to 5. "Pool" is the context's worker pool with its default 24 threads; the SIMD kernels are
AVX2 and give the same bytes as the scalar ones.

`core/tests/bench_render.c`: a 2048 × 1366 RGBA8 frame from the 2092 × 1396 base of a 47 MP
image (the slider change "in C"), in ms:

| Params | scalar, 1 thread | scalar, pool | SIMD, 1 thread | SIMD, pool |
|---|---|---|---|---|
| look `linear`, neutral (resample and output only) | 27 | 3.4 | 12 | 1.5 |
| defaults (look `standard`) | 35 | 4.4 | 15 | 1.8 |
| every stage active | 112–123 | 16 | 33 | 3.9 |
| every stage and a crop angle | 135 | 16–21 | 57 | 7.7 |
| histogram (long edge 1024), every stage | 32 | – | – | 4–6 |

Wave 5 (locally adaptive highlights and shadows, section 16.3), same frame, SIMD on the pool,
measured while other gates ran on the machine: highlights −100 with shadows +100 alone 4.6 ms
(`render.c.preview_tone_local`; the same two sliders through the old global table: the "tone"
row of `bench_render`, 4.3 ms with whites and blacks); every stage active 9.2 ms under that
load. The `tone_local` kernel costs 9.2 ns per pixel scalar and 2.9 ns with AVX2, against
4.0 and 1.0 ns for the global `tone` kernel. The one-off grid of a 2092 × 1396 base takes
1.8 ms (`render.c.tone_grid_build`), new coefficients after an exposure or white-balance
change 1.1 ms (scalar: 256 × 171 cells).

Through the daemon (`internal/develop` TestLatency2048, synthetic 47 MP base): a slider change
renders in 2.6 ms (70 ms before) and the JPEG frame's HTTP round trip takes 15–18 ms (80 ms
before), of which the JPEG encode of WP-A8a is about 13 ms. The resample of stage 12 is still
scalar; it is about half of the SIMD one-thread time, and with a crop angle (the per-pixel
affine sampler, a cubic tap since WP-A7) most of it. The lens warp of stage 5 is scalar too:
section 19.6 has its cost.

`core/tests/bench_base.c` (give it RAW files as arguments to measure them too): the base build,
stages 1–6, decode included, in ms:

| Base | scalar, 1 thread | scalar, pool | SIMD, 1 thread | SIMD, pool |
|---|---|---|---|---|
| Leica Q2 DNG 47 MP, scale 4 (2092 × 1396) | 95–104 | 18–19 | 69 | 13 |
| A7C II ARW 33 MP, scale 4 (1752 × 1168) | 130–150 | 21–24 | 115 | 18 |
| Q2, scale 1, the tiles under a 2048 × 1366 view, cold | 27–30 | 3.8–4.0 | 12.6 | 2.9 |
| Q2, scale 1, every tile (cache bound 512 MiB) | 393–438 | 74–82 | 300 | 50 |
| A7C II, scale 1, every tile | 362–413 | 54–63 | 309 | 50 |

(The three scale-1 rows are WP-A6's, with Malvar-He-Cutler. With the RCD demosaic of wave 5
every tile of the Q2 file takes 113 ms on the pool and 481 ms on one thread, the view 7.4 ms:
section 21.6.)

The preview base of a 47 MP photo is therefore about 13 ms against the 300 ms target; decoding
(`bench_decode`: 53 ms on one thread, 9 ms on the pool for the Q2 file) is now the larger part
of it. Every full-resolution tile of a 47 MP file develops in about 50 ms, the develop share of
the 1.5 s export (WP-A8b has the rest; its JPEG encode of 47 MP takes 85–115 ms).

**Thumbnail + preview during import** is met since the core has a JPEG decoder (section 13.1):
`internal/ingest` BenchmarkRenditionsQ2 (`import.renditions_q2`, enforced) takes 159–179 ms on
one thread, against 640–670 ms through `image/jpeg`; real camera previews take 29–107 ms.

`core/tests/bench_export.c` (WP-A8b) measures the whole export, decode to JPEG: 340–490 ms for a
47 MP Q2 file on all threads, 0.95–1.2 s on one; with the lens warp every real Q2 file carries
(WP-A7, stage 5 a scalar kernel) 1.08 s on all threads, 5.6–5.8 s on one (section 19.8). Both
budgets (`export.full_47mp`, `export.full_47mp_lens`) are enforced on all threads. With RCD
(wave 5): 430–500 ms and, with the warp, 1.14–1.26 s (section 21.6).

### 13.1 The JPEG decoder and the import renditions

The import makes a 2048 px preview and a 384 px thumbnail from the camera's embedded JPEG (or
from a JPEG original). Until this decoder existed Go's `image/jpeg` decoded the whole frame
(8368 × 5584 for a Leica Q2: about 340 ms of one core) and a Go area resize reduced it (about
175 ms), 660–700 ms per photo with the encodes.

**`okp_jpeg_read_info`, `okp_jpeg_decode`** (`core/src/decode/jpegdec.c`, kernels in
`core/src/simd/idct*.c`) decode baseline and extended sequential DCT JPEG (SOF0, SOF1): 8-bit
samples, Huffman coding, greyscale or Y'CbCr in one interleaved scan with any sampling whose
factors divide the largest (4:4:4, 4:2:2, 4:4:0, 4:2:0, 4:1:1), with or without restart
intervals, 8- and 16-bit quantisation tables; APPn and COM segments are skipped by their
length. Refused with `OKP_E_UNSUPPORTED` (the caller falls back to `image/jpeg`): progressive,
lossless, hierarchical and arithmetic-coded JPEG, 12-bit samples, four components (CMYK,
YCCK), three components stored as RGB, a frame split over several scans, a height given by
DNL. Every read is checked against the input length; a stream that ends early gives
`OKP_E_TRUNCATED`, a damaged one `OKP_E_FORMAT`, a frame above 200 megapixels `OKP_E_LIMIT`. No
partial picture is returned.

- **DCT-domain scaling.** The picture is decoded at 1/1, 1/2, 1/4 or 1/8 size: each 8 × 8 block
  becomes N × N samples (N = 8, 4, 2, 1) through the N-point inverse DCT of its first N
  coefficients per axis, which is the block's picture at N/8 size (N = 1 is the block mean). A
  subsampled chroma component takes a larger N where that removes the subsampling (4:2:2 at
  1/4: luma 2 × 2, chroma 4 wide × 2 high), so a reduced decode has full chroma resolution;
  where chroma still has fewer samples (1/1) they are replicated, as `image/jpeg` and the area
  resize treat them. The Q2 frame comes out at 2092 × 1396 without the 47 MP picture ever
  existing; the memory beside the output is one row of blocks.
- **IDCT.** Two passes of an exact integer matrix product with the basis scaled by 2^14 and
  saturating narrowing (`okp_simd.h`), so the scalar reference, AVX2 (`vpmaddwd`) and NEON
  give the same bytes; AVX2 and NEON take the 4- and 8-point sizes, the 2- and 1-point ones
  are scalar. Blocks with only a DC coefficient are filled directly. Y'CbCr → R'G'B' is the
  JFIF equations in 16.16 fixed point, rounded to nearest, also in AVX2 and NEON (Go's
  `color.YCbCrToRGB` has the same coefficients but is up to a level below the exact value in
  the shadows and above it in the highlights).
- **Entropy decoding** is most of the time of a reduced decode (the IDCT of a 2 × 2 block is a
  few multiplications): a 64-bit bit buffer refilled eight bytes at a time when none of them is
  0xFF; 10-bit lookahead tables whose entries give run, size and, for short codes, the value
  itself; and for the coefficients beyond the reduced IDCT a 12-bit table that steps over two
  symbols per lookup without building their values.
- **Threads.** One: the calling thread. The import already renders several photos in parallel
  on its own workers (Config.Workers, default 4), and no camera in the sample set writes
  restart markers that would let one photo be split (restart intervals are decoded, in order).

**In the import** (`internal/ingest/thumb.go`): the decode scale is the largest of 8, 4, 2
whose picture still has 2048 px on its long edge (1/4 for the Q2, 1/2 for the Sony bodies'
7008 and 6224 px previews, 1/1 for the RX100 VII's 1616 px one); the area resize takes the
result to the preview size (a factor below 2: three taps per axis); the EXIF orientation is
applied; the core's encoder writes preview and thumbnail as before. Sizes and orientation are
those of the `image/jpeg` path, which stays as the fallback for refused and damaged streams.

Measured on the embedded previews of the sample set (`TestSamplesRenditionTiming`: medians of
5, one thread, the machine quiet at a load average of 1.2–1.6), in ms:

| Embedded JPEG | decode scale | core decode | resize + orient + thumbnail resize | encodes (C) | whole rendition | before (`image/jpeg` path): decode, resize, whole |
|---|---|---|---|---|---|---|
| Q2, 8368 × 5584 | 1/4 | 22 | 26 | 16 | 66 | 219, 105, 348 |
| A7C II, 7008 × 4672 | 1/2 | 36 | 38 | 16 | 75 | 171, 93, 268 |
| A7 IV, 6224 × 4672 | 1/2 | 45 | 36 | 23 | 107 | 169, 90, 300 |
| RX100 VII, 1616 × 1080 | 1/1 | 7 | 11 | 13 | 29 | 14, 31, 58 |

The budget's benchmark (BenchmarkRenditionsQ2) is harder than a camera file: a synthetic
8368 × 5584 picture that Go's encoder turns into 35 MB of entropy-coded data (a Q2 preview is
1–3 MB). It takes 159–179 ms (`make bench-gate`: 161 and 174 ms in two runs, the best of three each), of which the core's
decode is about 80 ms; the same picture through the `image/jpeg` path
(BenchmarkRenditionsQ2ImageJPEG) takes 640–670 ms. With the machine busy (load 5–6) the same
measurements were 225 ms for the benchmark and 93, 104, 136 and 45 ms for the four cameras.

Quality (`TestSamplesJPEGDecoder`): PSNR of the 2048 px preview of both paths against a
reference, which is the full-size `image/jpeg` decode converted with the JFIF equations in
float and reduced with a Lanczos-3 filter.

| Stream | scaled decode | `image/jpeg` + area resize | difference |
|---|---|---|---|
| Q2 preview, 8368 × 5584 | 56.16 dB | 56.04 dB | +0.13 |
| Q2 JPEG original, 8368 × 5584 | 45.53 dB | 45.38 dB | +0.15 |
| A7 IV preview, 6224 × 4672 | 47.77 dB | 44.49 dB | +3.28 |
| A7C II preview, 7008 × 4672 | 53.68 dB | 55.00 dB | −1.32 |
| RX100 VII preview, 1616 × 1080 (not reduced) | 61.03 dB | is the reference | n/a |

The new path is as good or better where the filter matters, and 1.3 dB lower on the A7C II.
That difference is rounding and not filtering: both pictures are within a third of an 8-bit
level RMS of the reference; the reference is made from `image/jpeg`'s decode, so it shares the
old path's IDCT rounding, and the new path rounds to 8 bits once more (after the decode, before
the last resize). Where nothing is reduced the two decoders differ by the rounding of their
IDCTs only (61 dB). The test bounds a loss at 1.5 dB, with at least 45 dB for a reduced picture
and 58 dB for one that is not. (The comparison depends on the reference's colour arithmetic.
While the decoder and the reference both converted with `color.YCbCrToRGB`, the new path came
out ahead on every stream, by up to 6 dB: that measured the shared rounding, so the reference
now uses the exact equations and the decoder rounds to nearest.) All 59 JPEG streams of the sample set (56 embedded
previews, 3 originals; every one 4:2:2 baseline without restart intervals) are decoded by the
core; none needs the fallback.

Tests: `core/tests/test_jpegdec.c` (every sampling, restart setting and scale against the
writer's reference and against the full-size decode reduced; every truncation; random damage;
the refused variants; SIMD = scalar), `test_simd.c` (the kernels, also through the NEON
model), `core/tests/jpegcheck` TestDecoderAgainstGo (within 4 levels of `image/jpeg` at 1/1),
`fuzz_jpegdec.c`, `internal/ingest` TestRenditionsScaledDecodeMatchesGoPath and
TestRenditionsFallBackToGo.

## 14. What is a stub today

`okp_capabilities()` after WP-00: `synthetic`, `params`. WP-A5 adds `render`, WP-A3 `profiles`,
WP-A4 `base`, WP-A6 `simd`, WP-A7 `geometry`.

| Function | State after WP-00 |
|---|---|
| `okp_version`, `okp_abi_version`, `okp_capabilities`, `okp_status_name`, `okp_pixfmt_bytes` | real |
| `okp_ctx_new/free`, `okp_buf_free`, `okp_cancel_*`, `okp_pixels_alloc/free` | real; the context's worker pool since WP-A6 |
| `okp_open_synthetic`, `okp_close`, `okp_image_get_info`, `okp_meta_json` | real for synthetic images |
| `okp_params_init/default/parse/json` | real; `okp_params_default(img)` carries camera crop and Q2 camera preview settings (PARAMS.md section 7) |
| `okp_base_build`, `okp_base_free`, `okp_base_get_info` | real for synthetic images at all four scales and, since WP-A4, for RAW files (section 17): scales 2, 4, 8 held whole, scale 1 tile based. Since WP-A6 on the worker pool with SIMD kernels. Since WP-A7 with the lens corrections of section 18 (stage 5, the gains of stage 3) |
| `okp_render_size` | real |
| `okp_render`, `okp_histogram` | real since WP-A5 for bases held whole (every synthetic base, preview scales 2, 4, 8) and since WP-A4 for tile-based scale-1 bases (section 17.6): stages 7–13 (section 16), since WP-A6 with SIMD kernels on the worker pool (`OKP_CTX_NO_SIMD` and `threads` switch them). `sharpen` is stage 14, which only `okp_export` runs (section 19.3) |
| `okp_base_wb_pick` | real (section 16.10), on tile-based scale-1 bases since WP-A4 |
| `okp_open_path`, `okp_open_mem`, `okp_embedded_preview` | `not_implemented` (A1) |
| `okp_jpeg_encode` | `not_implemented` (A8a) |
| `okp_export` | real since WP-A8b (section 19): JPEG, 8- and 16-bit TIFF, ICC, EXIF, output sharpening, every size option; TIFF sources |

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
16. **Stage 12 runs first in a render** (section 3), and stages 7 + 8 are one matrix.
17. **Look `standard` is not the identity.** The chart values of section 9 are those of look
    `linear`; the generic default look moves everything between black, middle grey and white.
18. **Display-referred from stage 10 on.** Stage 10 ends with a clamp to 0..1 for every look
    (a curve "continues flat" outside its ends, so the identity curve already means that).
    Stages 11 and 13 work on display-referred values; scene values above 1 are brought into view
    by exposure, highlights and whites, before stage 10.
19. **Tone curves keep hue.** The look curve, contrast and `curve.rgb` are applied to the smallest
    and largest channel of a pixel, the middle one keeping its relative position; the same rule
    with a clamp in place of the curve is the clip of stage 10 and the gamut map of stage 13.
20. **`curve.r/g/b` act on the channels of the sRGB primaries**, the ones the histogram shows,
    whatever the working or output space.
21. **8-bit output is dithered** (section 4); 16-bit output is not.
22. **White balance without a camera**: an image with no camera profile behind it (the synthetic
    chart) counts as shot at 5500 K, tint 0, and its white-balance delta is a Bradford adaptation
    in the working space. Images with a profile use the profile's maths (section 16.1).
23. **HSL hue shifts can cross** when two neighbouring bands are pushed hard towards each other
    (±30° each, centres as little as 24° apart). The result stays continuous; keeping hue order
    would have meant a much weaker slider.
24. **`okp_base_wb_pick`** (added after WP-A5, for `POST /api/develop/wb-pick`): the inverse of
    stage 7 on a 5 × 5 base-pixel sample, so the WB picker needs no render and its answer is
    exact for the profile maths (section 16.10).
25. **Highlights are rebuilt from the unclipped colours, and white where nothing is left**
    (WP-A4, section 17.3), not clipped to white: clip-to-white would discard the top 0.6 to
    1.3 stops of red and blue that the Highlights and Whites sliders exist to bring back. The
    base therefore holds values up to `white_out` (about 1.9 to 2.5 for daylight), above 1.0.
26. **The base of a RAW file is the default crop inside the active area** (the rectangle A1
    reports as `okp_image_info.width/height`), read from the file, never from a per-model table.
    Camera crop modes are default crops of the params (A7), not crops of the base (section 17.1).
27. **`okp_base_build` at scale 1 decodes nothing**; tiles of 256 × 256 base pixels are developed
    when a render first needs them, so a decoder error of a scale-1 base surfaces from
    `okp_render` (section 17.6).
28. **Preview scales are binned, not demosaiced and reduced**: scale 2 is one pixel per Bayer
    quad, and scales 4 and 8 are box reductions of it (section 17.4). Scale 2 is therefore
    sited half a photosite off per colour plane compared with a box-reduced scale 1; the
    difference is bounded and tested (section 17.7).
29. **Output sharpening (stage 14) is export only** (WP-A8b, section 19.3). PARAMS.md first
    said that Develop views from the scale-1 base would show it; no `okp_render` view does, at
    any scale. `radius` is in output pixels of the file being made, which a zoomed or reduced
    view does not share; a view would need a margin of rendered pixels around it to sharpen its
    edges like the whole image, which breaks the "16-bit views tile exactly" rule of section 7
    and the bit-identical tile renders of section 17.6; and the reference renders and every
    test of stages 7–13 would change meaning. A Develop 1:1 view therefore shows the picture
    before output sharpening (as an editor's "sharpening off" preview does).
30. **TIFF files are exported, not developed** (section 19.6): `okp_export` reads a plain TIFF
    and writes it as stored (orientation applied, colour converted), which is how scans get
    thumbnails and previews; `okp_base_build` still refuses them (`not_raw`).

## 16. Stages 7–13 in detail (WP-A5)

The scalar reference implementation. Code: `core/src/pipeline/`; the per-stage kernels, their
tables and the strip driver are declared and documented in `core/src/pipeline/stages.h`, which is
the boundary WP-A6 (SIMD, threads) and WP-A8b (export) build on. WP-A6's AVX2 and NEON versions of
every kernel but resample (`<stage>_avx2.c`, `<stage>_neon.c`) are bit-identical to the scalar
ones, which stay the definition; `core/tests/test_simd.c` compares them. Every formula below is tested in
`core/tests/test_stages.c`; every slider end to end in `core/tests/test_sliders.c`.

A render builds a **plan** from the params (one 3 × 3 matrix and a handful of lookup tables; no
pixels, well under a millisecond), a **sampler** from the geometry and the view, and then runs
the kernels row by row on planar float32 scratch:

```
resample (12) → matrix (7 + 8) → tone_local, tone (9) → curve or clamp (10) → channel curves (10)
             → colour (11) → [brush layers (22)] → to_display (13a) → encode (13b)
```

A stage whose params are neutral is skipped. With look `linear` and everything else at its
default only resample, clamp, to_display and encode run: the pipeline is the identity up to the
output transform.

### 16.1 Stage 7: white balance delta

The base is balanced for the as-shot light and converted with the camera profile that `auto`
selects. Stage 7 is one 3 × 3 matrix in the working space that turns it into the picture
balanced for the light the params name, with the profile they name. Which light: `wb.c`; what
a light means for an image: the profile maths of WP-A3 (`core/src/profile/`, section 2).

- `(temp, tint)` → chromaticity (`okp__cct_to_xy`): Robertson's isotemperature lines in CIE
  1960 uv (the 31 lines of Wyszecki and Stiles, table 1(3.11), interpolated in reciprocal
  megakelvin) give the point of the Planckian locus for `temp` and the direction of constant
  temperature through it; `tint` moves along that direction by `tint / 3000`, towards green for
  a positive tint. A higher temperature therefore renders warmer and a higher tint more
  magenta, over the whole range (2000–50000 K, ±150). The inverse (`okp__cct_from_xy`) is exact.
  Below about 4000 K the locus runs close to the edge of the chromaticity diagram, so the
  offset towards green is rolled off (plain up to half the distance at which `z = 1 − x − y`
  would reach 0.02, exponential approach beyond): every pair in range is a light with some blue
  in it and the gains stay positive and bounded. The roll-off starts at tint +10 at 2000 K,
  +30 at 2750 K, +65 at 3800 K and is out of range above about 5800 K.
- **Image with a camera profile.** The as-shot camera neutral (`AsShotNeutral`, Sony WB levels)
  and the neutral of the chosen light (XYZ → camera matrix of the profile, interpolated for that
  light between the two calibration illuminants) give the relative gain of the camera
  multipliers, green fixed at 1. The matrix is: the as-shot stage 6 conversion undone, that gain
  applied in camera space, and the conversion redone with the matrices for the new light. A
  grey patch shot under the chosen light renders with R = G = B, and exposure does not move.
- **Reported as-shot values.** `wb_as_shot` of the metadata JSON is the as-shot white on these
  scales, clamped to the parameter ranges and held as 32-bit floats; `custom` with exactly
  those values is the identity (the unit matrix, bit for bit).
- **`profile`.** A profile id other than the automatic one is honoured here without rebuilding
  the base: the automatic profile's stage 6 matrix is undone and the named profile's applied
  (for its reading of the as-shot neutral, or for the light asked for). An id that names no
  profile renders as `auto`.
- **Image without a camera** (the synthetic chart): it counts as shot at 5500 K, tint 0, and
  the delta is a chromatic adaptation in the working space from the chosen white to the as-shot
  one: linear Bradford (Lam 1985), diagonal `as-shot / chosen` in cone space. `custom 5500 / 0`
  and `flash` are the identity.
- `as_shot`: identity. Presets: the pairs of PARAMS.md section 3. `custom`: the params' pair.
- `auto`: grey world on a grid of at most 256 × 256 base pixels (near-black and near-clipped
  pixels left out), as a diagonal gain that keeps the mean luminance, each gain within 0.25–4.

### 16.2 Stage 8: exposure

A gain of `2^exposure`, folded with stage 7 into one matrix.

### 16.3 Stage 9: tone

Luminance based: with `Y` the Rec.2020 luminance of a pixel, every channel gets
`rgb · gain + offset`, so hue and linear saturation are kept. Two kernels, in this order:
`tone_local` (highlights, shadows) and `tone` (whites, blacks). With `x = log2(Y / 0.18)` (stops
from middle grey), `a` = slider / 100 and `ss` = smoothstep, the maps are:

| Slider | Map of Y | Reach |
|---|---|---|
| `highlights` | `Y · 2^(a · ss(x; 0, 3.5))` | up to ±1 stop, reached at scene 2.0 (one stop above white); nothing below middle grey. −100 brings scene 2.0 down to 1.0 |
| `shadows` | `Y · 2^(2a · (1 − ss(x; −5, 0.5)))` | ±2 stops in the deep shadows; nothing above 0.25 |
| `whites` | `Y · 2^(a · ss(x; 0, 2.47))` | ±1 stop at scene white (1.0) and above: moves the white point |
| `blacks` < 0 | `Y · (1 − e^(−Y / t))`, `t = −0.04 a` | a soft toe; white stays |
| `blacks` > 0 | `Y + 0.02 a · e^(−Y / 0.25)` | lifts black to 0.02 (the only additive part: a grey veil) |

`whites` and `blacks` are **global**: a function of the pixel's own `Y` (after highlights and
shadows), as a table.

**Highlights and shadows are locally adaptive** (wave 5; `core/src/pipeline/tone_local.c`). Their
two maps (highlights, then shadows) give a gain `k`; that gain is looked up not for the pixel's
own luminance but for the luminance of its **base**:

```
L = log2(Y)            the pixel, Y clamped to [0.18 / 256, 16] (below and above, k is constant)
B = a(p) · L + b(p)    its base: an edge-aware local mean of L at the pixel's position p
rgb' = rgb · k(2^B)    the detail L − B keeps its contrast
```

`a` and `b` are the coefficients of a **guided filter** of `L` guided by itself (He, Sun, Tang
2010): `a = var / (var + ε)`, `b = mean · (1 − a)` over a window, each then averaged over the
same window; `ε = 0.25` stops². In a flat or finely textured area `a → 0` and `B` is the local
mean, so texture and local contrast pass with one gain, where the global curve compressed
them; at an edge stronger than about half a stop `a → 1` and `B` follows the pixel across the
edge, so there is no halo band. With `a = 1, b = 0` the stage **is** the global curve of the
table above; a flat area gets exactly that curve's value, so the reach of the sliders and the
statement of PARAMS.md (−100 recovers one stop above sensor white) are unchanged, and for a
fixed pixel the output still rises with its own `Y` (`0 ≤ a < 1`) and with each slider.

Why this filter: its result is linear in the guide inside a window, so the coefficients can be
computed on a small picture and applied to the full-resolution pixel's own `L` (He, Sun 2015,
"Fast guided filter"). A render then needs two smooth numbers per pixel from the rest of the
image, whatever its zoom, and the base still has the pixel's own edges. A bilateral grid needs
a third dimension for the same; a pyramid ties the result to the pixel grid of each render.

**The scale rule.** The coefficients live on **one grid per base image**: 256 cells along the
long edge of the base (sensor orientation, the whole base: no crop, no rotation, no view), each
cell the exact area mean of the linear RGB under it; the window radius is 10 cells, **3.9 % of
the long edge of the uncropped image**, never a number of output pixels. A render samples
`(a, b)` bilinearly at the base position of each output pixel (the sampler's affine map), so:

- a fit-to-view preview, a zoomed viewport, a tile and an export strip of the same picture
  read the same coefficients; strips need no overlap;
- a tile-based scale-1 base (1:1 views, `okp_export`) takes its grid from its scale-8
  overview (`okp__base_overview`, the picture `wb.mode: auto` already estimates from), a
  preview base from its own pixels: the same picture reduced two ways;
- cropping or straightening does not change the tones of the pixels that remain (the crop tool
  with `OKP_VIEW_NO_CROP` shows what the cropped picture will show). The radius is therefore
  relative to the uncropped frame, a deliberate choice over "relative to the crop".

**Caching.** The RGB grid is built once per base by the first render that needs it and lives
with the base (`okp_base.tone_grid`; freed by `okp_base_free`); the coefficients depend
further only on the luminance weights of stages 7 + 8 and are recomputed when white balance,
profile or exposure change, not when highlights, shadows or anything later changes. No Go
change: `internal/develop` keeps its bases, and the one-render-per-base rule covers the cache.
`highlights = 0` and `shadows = 0` (the default) is an exact no-op: the kernel does not run,
no grid is built, and the output is bit-identical to the pipeline before wave 5
(`test_tone_local.c test_noop`; the default goldens did not change).

**Histogram and WB picker.** `okp_histogram` is a render and reads the same grid; the picker
reads the base before stage 7 and is not affected.

**Measured** (`core/tests/test_tone_local.c`, synthetic scenes; 16-bit output):

| What | Result |
|---|---|
| flat area against the global curve | 2.8 × 10⁻⁴ relative (table interpolation) |
| halo at a step edge, highlights −100, edge of 0.5 / 1 / 2 / 4 / 6 stops | 0.044 / 0.10 / 0.13 / 0.027 / 0.023 stops of output |
| halo at a step edge, shadows +100, same edges | 0.000 / 0.040 / 0.13 / 0.13 / 0.010 stops; bound tested: 0.15 |
| local contrast of a ±0.25 stop texture, highlights −100 at 1.4 | kept 1.000; the global curve kept 0.779 |
| the same, shadows +100 at 0.02 | kept 0.999; the global curve kept 0.517 |
| every pixel of an HDR scene, each slider −100…100 | monotonic (one 16-bit step of slack) |
| neutrals | stay R = G = B bit for bit; channel ratios of colours within 16-bit rounding |
| a viewport against the crop of the full render | ≤ 1 of 65535 (coordinate rounding) |
| export-style strips against the whole | 0 of 65535 |
| base scales 2, 4, 8 against scale 1 (chart, 512 px frame) | mean difference no larger than with the sliders off |
| tiles with the overview's grid against the whole scale-1 base (`test_base.c`) | 118 of 65535 at worst |

On the sample set (38 RAW files of the four bodies, 1024 px renders from the preview base,
against the global curve of the build before wave 5; nothing of it is in the repository): with
both sliders at 0 all 38 renders are byte-identical; `highlights −100` keeps 1.09 × the fine
detail (RMS of luma against its 9 × 9 mean) in the bright areas of the 14 files that have
some (1.03–1.21) at the same mean brightness (210 against 208 of 255); `shadows +100` keeps
1.08 × in the dark areas of 27 files (1.00–1.32; mean 35.0 against 35.2). Preview against
export at the same size with both sliders at their ends differs by 2.8 codes of 255 on average
(old curve: 2.7; sliders off: 1.5), preview base against the scale-1 base by 1.5 (old: 1.5):
what remains is the old order-of-stages difference on noisy dark frames (tone after
resampling), which the grid neither causes nor removes.

Cost: section 13. The scalar kernel is the definition (`okp__tone_local_gain` in `stages.h`);
the AVX2 and NEON kernels perform the same operations and are compared bit for bit
(`test_tone_local.c`, `test_simd.c`).

### 16.4 Stage 10: look, contrast, curves

The master curve `T` is one function of one variable:

```
scene-linear → look curve → clamp 0..1 → sRGB encode → contrast → curve.rgb → sRGB decode
```

- **Look curve**: `y = (1 + s) xⁿ / (xⁿ + s)` (Naka–Rushton), `s` solved so that `0.18 → 0.18`;
  `0 → 0` and `1 → 1` always. `standard`: n = 1.4 (contrast 1.26 at middle grey); `neutral`:
  n = 1.15 (1.09); `linear`: identity. Looks change contrast, never exposure. A camera profile
  names the built-in curve its look `standard` uses (`look.tone_curve`, `profiles/README.md`);
  all four v1 profiles name `standard`, so there is nothing to switch yet.
- **Contrast**, on encoded values with pivot `p = encode(0.18) = 0.461`:
  `p (e / p)^k` below and `1 − (1 − p)((1 − e) / (1 − p))^k` above, `k = 2^(0.8 · contrast / 100)`.
  Black, middle grey and white stay.
- **Curves**: monotone cubic interpolation of the control points (Fritsch–Carlson; no overshoot
  between points), flat outside the first and last point. A falling curve is allowed.
- **How `T` meets a pixel**: it is evaluated for the smallest and the largest channel, and the
  pixel is mapped by the affine function that sends `min → T(min)`, `max → T(max)`. The middle
  channel keeps its relative position, so hue does not change, while saturation follows the
  curve as it would per channel. With `T` = clamp this is the stage's clip: an overexposed colour
  fades to white without a hue shift.
- **`curve.r`, `curve.g`, `curve.b`** run after that, per channel, on the sRGB-encoded channels
  of the **sRGB primaries** (convert with the stage 13 gamut map, apply, convert back).

### 16.5 Stage 11: colour in Oklab

Oklab (Ottosson 2020) of the display-referred value, with the matrices normalised so that a
neutral pixel has `a = b = 0` exactly and leaves the stage with `R = G = B` exactly. In order:

1. **HSL bands.** Centres are the Oklch hues of the sRGB colours of PARAMS.md section 4:

   | Band | red | orange | yellow | green | aqua | blue | purple | magenta |
   |---|---|---|---|---|---|---|---|---|
   | Oklch hue | 29.23° | 52.98° | 109.77° | 142.50° | 194.77° | 264.05° | 293.94° | 328.36° |

   Between two neighbouring centres the two weights cross over with a smoothstep (weight 1 at a
   band's own centre, 0 at its neighbours', sum 1 everywhere). With `H`, `S`, `L` the weighted
   sums of the band sliders / 100: hue turns by `30° · H` (positive = towards the next band in
   the list), chroma scales by `1 + S`, and lightness by `1 + 0.4 · L · C² / (C² + 0.04²)` (the
   last factor fades the change out for neutrals).
2. **Vibrance** `v`: chroma `C · (1 + v · w)`, `w = 0.1² / (0.1² + C²)`: full effect on muted
   colours, a tenth of it on the most saturated ones; the order of chromas is kept.
3. **Saturation**: chroma `C · (1 + saturation / 100)`; −100 is monochrome.

HSL runs before saturation, so with `saturation: -100` the band lightness sliders are a
black-and-white mixer.

### 16.6 Histogram

As section 7: `okp_histogram` is the count of an RGBA8 render of the whole developed image at
long edge ≤ 1024 (dither included, which keeps the histogram free of combing).

### 16.7 Stage 12: geometry and resampling

The mapping of section 6 is affine, so the sampler stores it as an origin and two step vectors.
With `f` the number of base pixels one output pixel covers along an output axis, an output
pixel is the average of `n = ceil(f)` taps per axis spread evenly over `f − 1` base pixels
(`n` is capped at 8 per axis), in scene-linear light. That is the exact box (area) average for
whole-number reductions and continuous in `f`. Two kernels share the rule:

- **Axis-aligned** (no crop angle; any rotation by 90°, flip and EXIF orientation), for views
  that reduce the picture or show it pixel for pixel. A tap is bilinear, the filter separable,
  and samples never leave the image (coordinates clamp at the edge). A tap on a pixel centre is
  that pixel: a 1:1 view copies the base.
- **Affine**, for everything where the single tap decides the quality: a crop angle, a view
  that enlarges the picture or shows it 1:1 shifted by a fraction of a pixel. A tap is **cubic**:
  Catmull-Rom (Keys' cubic convolution, a = −½) over 4 × 4 base pixels, limited to the range of
  the four pixels around the tap widened by an eighth. The cubic keeps the detail a bilinear tap
  blurs when a picture is straightened or enlarged; the limit bounds its overshoot to 0.2
  stops, which in scene-linear light would otherwise draw a dark line beside every blown
  highlight. A tap on a pixel centre is that pixel, bit for bit. A tap outside the image is
  black (section 6), which also anti-aliases the slanted edge of a turned picture; a tap inside
  whose 4 × 4 pixels reach past the edge continues the picture there in a straight line.

This is the "high quality resampling" of `OKP_CAP_GEOMETRY`. `okp_render_size` and `okp_render`
agree for every combination of EXIF orientation, crop, angle, quarter turn and flip
(`core/tests/test_framing.c` checks 1280 of them against what the renderer fills).

### 16.8 Stage 13: output

- **Gamut map** (`to_display`): Rec.2020 → linear sRGB (BT.2087 matrix); a colour with all three
  channels in 0..1 is untouched. Otherwise the smallest channel goes to `clamp(min)` and the
  largest to `clamp(max)` with the middle one keeping its relative position: a negative channel
  is raised to 0 (saturation clipped at the gamut surface, hue and value kept), a channel above
  1 is lowered to 1. Closed form, continuous, never amplifies a small excursion, never dulls a
  legal sRGB colour.
- **Transfer curve**: IEC 61966-2-1, from a table accurate to 1e-6.
- **Dither** (8 bit only): `d(ox, oy) = 1/64 + 31/32 · frac(ox · α₁ + oy · α₂)` with the R2
  sequence constants `α₁ = 0.7548776662`, `α₂ = 0.5698402910` (Roberts 2018), evaluated in
  32-bit integer arithmetic; one value for all three channels of a pixel, so greys stay grey.
  Because `d` keeps 1/64 away from 0 and 1, a value within 1/64 of a code is never moved.

### 16.9 Robustness

Any float in the base is accepted: negative values, values above 1, infinities and NaN come out
as ordinary pixels (stage 10 is where everything is forced into 0..1). `okp_render` checks the
cancel flag once per output row. `core/tests/fuzz_render.c` drives the whole path with fuzzed
params, views and planted float values under ASan and UBSan.

### 16.10 The white-balance picker (`okp_base_wb_pick`)

The light (`temp`, `tint`) under which a patch of the base is neutral: sent back as
`wb: {"mode": "custom", "temp", "tint"}`, it renders that patch with R = G = B. Code:
`core/src/pipeline/wbpick.c`; tests: `core/tests/test_wbpick.c`.

- **Where.** The point `(x, y)` (normalised, developed image, as a view; `OKP_VIEW_NO_CROP`
  allowed) is mapped to the base with the mapping of section 6, built from the params'
  geometry exactly as `okp_render` builds it. The sample is the mean of the 5 × 5 base pixels
  centred on the pixel under the point, clipped to the base at its edges (a corner gives
  3 × 3). A point that maps outside the base (a crop angle shows black there) is `too_dark`.
- **What.** Base values, before stage 7: nothing else of the params plays a part, except
  `profile`, which chooses the maths. Stage 7 for a light is
  `cam_to_work(light) · diag(g / n(light)) · W` (section 16.1; `W` undoes the base's stage 6,
  `g` is its reference neutral), and `cam_to_work` keeps white, so the patch is neutral exactly
  when its camera RGB `g ⊙ (W · b)` is the camera neutral `n` of the light. The neutral gives the
  white by the DNG fixed point (`okp__cam_neutral_to_xy`) and the white gives `temp` and `tint`
  by the exact inverse of the scale (`okp__cct_from_xy`). A named profile is the one stage 7
  would use (an unknown id counts as `auto`). Without a camera (the synthetic chart) the
  light is the white `Bradford(D65 → as-shot) · XYZ(b)`, the inverse of the adaptation of
  section 16.1, so the chart's greys give 5500 K, tint 0.
- **Result.** `temp` and `tint` as float32, clamped to the ranges of PARAMS.md. Inside the
  ranges the round trip is exact up to float32 rounding (tested to 2 × 10⁻⁴ relative through
  `okp_render`); a light outside them (a strongly coloured patch) comes back clamped.
- **`clipped`**: some pixel of the window has a channel of its camera RGB (the base undone
  through stage 6 and the as-shot multipliers of stage 3, in units of the white level) at or
  above the knee of the highlight rule of stage 3: 0.9 (`OKP__HL_KNEE`) × the clip level
  `(linear_max − black) / (white − black)` of the profile's levels (the largest of the four
  blacks). Below the knee a photosite is exactly what the sensor measured; from the knee on
  stage 3 may have put an estimate from the other two colours in its place (section 17.3), and
  an estimate made with the as-shot multipliers says nothing about the light. A rebuilt
  photosite is only ever raised, so it stays above the knee, and a blown area (`white_out` in
  every channel) is far above it. Without a camera (no stage 3) the base itself is compared
  with 0.98. `+Inf` counts as clipped. Measured on the sample set (WP-A4,
  `TestSamplesBaseWBPick`): the picker's scale agrees with the bases of real files (no window
  with a blown colour is accepted, none without a photosite near the knee is refused); the
  band between the knee and the clip level is 0.15 stop, and refusing it costs at most 1.8 %
  of the points of a body's samples (RX100 VII; Q2 0.5 %, A7C II 0.3 %, A7 IV none). With
  0.98 × the clip level, which this section named before the highlight rule existed, the rule
  had moved R/G or B/G by more than 1 % (up to 3 %) in 19 accepted scale-2 windows of the six
  overexposed files; with the knee 4 are left, of the kind described next.
  **Limit at preview scales**: a base pixel of scale 2, 4 or 8 is the mean of a block of
  photosites. A block with a few clipped photosites in it (a specular highlight, the edge of
  a blown area against something dark) has a mean far below any threshold, and the base keeps
  no clip mask, so such a window is accepted with the rebuilt photosites in its mean: the
  rule moved the colour by more than 1 % in 0.04 % (Q2, A7C II) and 0.2 % (RX100 VII) of the
  accepted windows of the samples, 2.2 % in the worst sample. A scale-1 pick reads photosites
  one by one and does not have this limit.
- **`too_dark`**: a channel of the sample's mean camera RGB is below 1/1024 of the white level
  (ten stops down), or not a number, or the colour names no light (a channel without light).
- Counts as a render for the one-call-per-base rule. On a tile-based scale-1 base the window is
  read through the tile cache (since WP-A4; a tile that is not resident is developed first, so
  the decoder's `format` error can surface here). The API samples the preview base anyway.

## 17. Stages 1–6 in detail (WP-A4)

The base of a RAW file. Code: `core/src/base/` (`base.h` is the internal API and states every
rule below next to the declarations), `core/src/pipeline/base.c` (the public entry points).
Tests: `core/tests/test_base.c`, `core/tests/golden/base_golden_test.go` with
`testdata/golden/base/`, `core/tests/basecheck/` (sample tests), `core/tests/fuzz_base.c`,
`core/tests/bench_base.c`.

One driver, `okp__develop_rect(dv, scale, x, y, w, h, dst, …)`, runs stages 1–6 for any
rectangle of the base at any scale. The preview builder calls it for bands of rows and the
tile cache for tiles; an export can call it strip by strip. The stages are separate scalar
kernels (one row in, one row out, `restrict`, no allocation); WP-A6 added AVX2 and NEON versions
beside each file (`linearize_avx2.c` …), bit-identical to the scalar ones, which the driver takes
from the context (`base/base_simd.h`):

| Stage | Kernel | File |
|---|---|---|
| 2 | `okp__k_linearize` | `linearize.c` |
| 3 | `okp__k_pregain` (white balance and the highlight rule) | `pregain.c` |
| 4 | scale 1: the six `okp__k_rcd_*` kernels, driven by `okp__rcd_rows` (section 21) | `rcd.c`, `develop.c` |
| 4 | `okp__k_bin2` (scale 2), `okp__k_box2` (scales 4, 8); `okp__k_mhc` (scale 1, compare path) | `demosaic.c` |
| 6 | `okp__k_cam_to_work` | `colour6.c` |

Scratch is about 10 bytes per photosite read (26 at scale 1: the four planes of section 21.3),
from a small pool on the develop state: nothing is allocated per pixel, row or (after warm-up)
tile.

### 17.1 What the base covers

The scale-1 base is the container's image rectangle (`okp__container.img_rect`, WP-A1): the
DNG default crop (`DefaultCropOrigin`, `DefaultCropSize`, which the Sony raw IFD carries too)
clipped to the active area. Its size is `okp_image_info.width × height`. Nothing is hard-coded
per model: the Bayer phase, the active area and the crop come from each file.

A crop the camera recorded inside that rectangle is a default *crop* of the develop params
(`okp_params_default(img)`, `default_crop` of the metadata JSON; PARAMS.md section 7), never a
crop of the base: DNG `DefaultUserCrop` (the Leica Q2's 35 / 50 / 75 mm crop modes) and Sony's
`SonyCropTopLeft` / `SonyCropSize` where they are smaller than the image rectangle (the
in-camera crop of the A7 IV samples). The base always covers the whole rectangle, so the user
can widen such a crop again.

Stages 3 and 4 read up to eleven photosites past the edge of the rectangle at scale 1 (one for
the 3 × 3 highlight stencil, ten for the RCD demosaic, section 21.3; three with
Malvar-He-Cutler's 5 × 5 filter) and one at the preview scales. Inside the active area they read the
real photosites; past it the CFA is mirrored about its last row or column, which keeps the
Bayer phase. A pixel's value therefore never depends on the rectangle it was computed in:
**tiles are bit-identical to a whole-image build**, for all four Bayer phases (tested).
`core/src/base/fp_exact.h` turns floating-point contraction off for the kernels so that this
also holds across compilers that would otherwise fuse a multiply and an add differently in
different loops.

### 17.2 Stage 2: linearize

`L = (T[code] − black[c]) / (white − black[c])`, float32 from here on. `T` is the DNG
`LinearizationTable` when the file has one (the last entry extends it, as the DNG specification
says); the decoders do not apply it. `black` is per CFA position (plus the DNG row and column
deltas), `white` the white level; both come from the profile layer (`okp__levels`), which has
already merged file tags and profile fallbacks. 1.0 is the white level. Values below black stay
negative: clipping them would raise the mean of the shadows. ARW2 values arrive after the Sony
tone curve, on the 14-bit scale, and may exceed the white level; they stay above 1.0.

Levels that make no picture (white ≤ black, a multiplier that is zero or not finite) give
`format` from `okp_base_build`.

### 17.3 Stage 3: white balance and the highlight rule

First the gains of DNG OpcodeList2 multiply the linear CFA: `GainMap` and `FixVignetteRadial`
(section 18.2), when the file has them and `lens.vignette` is on. (Before that, in stage 1,
`FixBadPixelsConstant` of OpcodeList1 repairs the photosites the camera marked.)

Then every photosite is multiplied by the as-shot multiplier of its colour (`okp__img_color.wb_mul`,
green = 1). A clipped photosite would then be worth (clip level × multiplier), so a blown area
would take the colour of the multipliers: magenta in daylight. **The rule**, for a site of
colour `c` with linear value `L` and `V = L · wb[c]`:

```
a    = smoothstep(L; knee[c], clip[c])              how clipped the site is, 0..1
LA, LB  mean linear value of each of the two other colours in the 3 × 3 neighbourhood
aA, aB  = smoothstep(LA or LB; knee, clip)          how clipped those are
MA, MB  = LA · wb[A], LB · wb[B]
m    = (MA + MB) / 2
E    = max(m, lerp(m, MA, aB), lerp(m, MB, aA))     at least the mean of the other two; all of
                                                    one of them once the other is clipped
E    = lerp(E, white_out, aA · aB)                  nothing measures any more: white
out  = min(lerp(V, max(V, E), a), white_out)
```

- `clip[c]` is the profile's `linear_max` on the linear scale: the level from which a site *may*
  be clipped (15360 of 16383 on the Sony bodies, the white level on the Q2). `knee = 0.9 clip`.
  `white_out = max over c of clip[c] · wb[c]` is the largest value a base holds.
- A site below its knee is not touched. No measured colour is changed, however bright.
- A clipped site is only ever raised: the sensor says "at least this much".
- A neutral subject stays neutral at every exposure: while one colour still measures, the
  clipped ones follow it (about one stop of real recovery above the green clip point in
  daylight); when the last one clips, all three reach `white_out` together.
- Green is never left below the mean of red and blue: never magenta.
- `E` never falls when a neighbour gets brighter or more clipped, so a gradient running into
  clipping shows no dark or tinted band where one more channel gives up.
- The estimate reads measured neighbours only (not rebuilt ones): one pass, any order, any
  tiling, branch-free arithmetic for WP-A6.

**Why not clip-to-white.** Cutting every colour at the lowest clip point is simpler and can
never tint, but it discards every red and blue value above the green clip point, which is the
headroom stage 9 (Highlights, Whites) works with, and it dulls saturated reds and blues that
never clipped. A coloured highlight with one clipped channel is a guess under either rule; this
one is bounded and continuous. The reasoning in full is at the top of `pregain.c`.

Values between 1.0 and `white_out` in the base are highlight headroom. With default params
stage 10 maps everything from 1.0 up to white, so a blown area renders as pure white.

### 17.4 Stage 4: demosaic and the scales

- **Scale 1**: RCD, a ratio-corrected directional demosaic (section 21), since wave 5. Like the
  filter it replaced it returns a field that is constant per colour exactly constant and does
  not clamp: negative values and values above 1.0 are kept (stage 10 clamps).
  Malvar-He-Cutler (the 5 × 5 linear filters of the 2004 paper, gains 1/2, 5/8, 3/4, written
  as "bilinear estimate plus a correction that is a sum of differences") stays in the library
  as the path to compare with: `OKPHOTOS_DEMOSAIC=mhc` in the environment of a process, for
  tests and benches only. It is not a parameter.
- **Scale 2**: 2 × 2 binning. Base pixel `(i, j)` is the Bayer quad whose top-left photosite is
  `(2i, 2j)` of the scale-1 base: its red site, the mean of its two green sites, its blue site.
- **Scales 4 and 8**: the 2 × 2 box reduction of scale 2, once or twice, in camera space
  (before stage 6), summed pairwise so that a flat field stays exactly flat.
- Size `(W / s, H / s)` rounded down: up to `s − 1` columns and rows at the right and bottom
  edge are not shown at a preview scale.

### 17.5 Stages 5 and 6

Stage 5 is the lens correction of section 18: one resampling of white-balanced camera RGB for
distortion and lateral chromatic aberration, and the radial vignetting gain.
`okp__develop_camera_rect` returns the picture up to stage 4, which is what the warp reads its
source pixels from; `okp__lens_develop_rect` the picture up to stage 5. A file without lens
data, or a base built with the switches off, takes the path it took before WP-A7 and gives the
same bits.

Stage 6 applies `okp__img_color.cam_to_work` (WP-A3: white-balanced camera RGB → XYZ → linear
Rec.2020, D65; dual-illuminant for the Q2). Its rows sum to 1, and the kernel uses that:
`out_i = g + M[i][0] (r − g) + M[i][2] (b − g)`, so a neutral pixel passes bit for bit.
`baseline_exposure` and the profile tone curve are not part of the base (stages 8 and 10).

### 17.6 The builder, the tile cache and rendering from tiles

- **Scales 2, 4, 8**: `okp_base_build` develops the whole picture in bands of 16 raw rows on
  the context's worker pool (`util/pool.h`, since WP-A6). Cancel is checked
  per band and inside the decoder. A picture that is warped (section 18) is developed whole up
  to stage 4 into the base's own buffer first and then warped and converted row by row, with
  one extra buffer of the base's size while the build runs.
- **Scale 1**: `okp_base_build` only resolves the image (levels, matrix, geometry; errors such
  as `truncated`, `unsupported` and `format` are reported here) and creates an empty cache of
  256 × 256 tiles. No pixel is decoded.
- **The bound.** The cache holds at most `okp_ctx_opts.tile_cache_bytes` of pixels, or one tile
  per thread that is reading at that moment if that is more. Room for a tile is made *before*
  it is allocated, by dropping the least recently used unpinned tiles. A reader pins one tile
  at a time while it copies from it. A tile being developed by one thread is waited for by the
  others, not developed twice. A 47 MP float image (535 MiB) is never resident with the default
  512 MiB bound; tests show the peak staying inside a bound of a few tiles while every tile of
  an image is read from several threads.
- **A warped tile** is developed from the camera image around it: the window of source pixels
  its warp reads is computed exactly, developed block by block (256 × 256 pixels of the tile
  at a time, so the extra memory is one block's window) and resampled. A pixel depends on its
  position in the base only, so tiles equal the whole image bit for bit with a warp as well.
- **Readers.** `okp__base_read_rect(base, x, y, w, h, dst, stride, threads, cancel, err)` copies
  any rectangle of any base; `okp__base_prefetch` develops the tiles under a set of rectangles
  in parallel first. Region decode (`okp__decode_region`) reads only the bytes under a tile and
  its margin.
- **`okp_render` on a tile-based base** (`render_tiled.c`) goes strip by strip: it asks the
  sampler which base pixels the strip reads, develops the missing tiles, copies that window
  out of the cache and runs the unchanged stage 7–13 kernels on it. The result is bit-identical
  to a render from the same pixels held whole (tested). With a crop angle a strip is also cut
  into column segments, so a window stays small whatever the angle. `okp_histogram` and
  `wb.mode = "auto"` use a scale-8 overview that the scale-1 base builds on first use.
- **What a base holds** (the figures `internal/imaging` accounts a base at, and its cache
  caps by). A preview base: `stride × height` floats with `stride = width × 3` rounded up to
  16 floats. A scale-1 base of a file: at most `tile_cache_bytes`; the scale-8 overview (1/64
  of the float image, 9 MB for 47 MP) is charged to the same budget as the tiles when it is
  built, and room is made for it first. Memory a build or a tile needs while it runs (decoded
  CFA rows, per-thread scratch) is freed when it returns, also when it is cancelled or fails,
  and is in neither figure.
- **Full-resolution iteration for export and proxies** (WP-A8b, WP-E3): read the scale-1 base
  in strips with `okp__base_read_rect` (memory: the strip plus the cache bound), or bypass the
  interactive cache with `okp__develop_rect` on `okp__base_develop(base)`. Both apply the lens
  corrections the base was built with (section 18.5).
- **Errors.** `truncated` and `unsupported` come from `okp_base_build` at every scale. A
  decoder error inside the data (`format`) comes from `okp_base_build` at scales 2, 4, 8 and
  from `okp_render` at scale 1. `cancelled` from either.

### 17.7 What is tested

- Kernels against closed forms: linearize (table, levels, deltas), white balance, the highlight
  rule (neutral at every exposure for the multipliers of all four bodies, never magenta,
  monotone ramps), MHC against the published 5 × 5 masks for all four Bayer phases, binning
  and box reduction, stage 6. The RCD kernels: section 21.5.
- The whole pipeline against an independent double-precision reference, per pixel, for every
  phase and scale; flat fields stay flat to the border; the margin past the base rectangle is
  really read; a neutral ramp stays neutral through stage 6 for every profile.
- Tiles equal the whole image bit for bit; thread count does not change a bit; renders from
  tiles equal renders from whole bases.
- **Scale consistency**: scale 2 against the 2 × 2 box reduction of scale 1 on a smooth scene
  (values 0.06 to 0.62, fastest period about 370 photosites): within 0.003 at worst and 0.0008
  on average. The two are different estimates of the same block (binning takes each colour
  from its own photosites of the quad; decision 28), so the bound is for smooth content and
  fine detail differs by design. Scales 4 and 8 equal the box reduction of scale 2 (to 2 × 10⁻⁶
  after stage 6).
- The cache bound under concurrent readers, cancel during a preview build and during a tile
  read, error statuses, a LinearizationTable in a file, ARW2 files.
- Golden base images of a synthetic RAW chart (`testdata/golden/base/`): grey steps, colour
  patches, a neutral ramp and a skin-coloured ramp running into clipping, at every scale.
- Samples (`make test-samples`, `core/tests/basecheck/`): every intact RAW develops at every
  scale and renders; the truncated files fail with `truncated`; clipped regions render neutral
  and the same measurement finds magenta with the rule switched off; the default render is
  compared with the camera's JPEG (exposure offset and ΔE per body, reported). Golden renders
  of the samples live beside the set (`docs/SAMPLES.md` section 5). The white-balance picker
  on real bases (`TestSamplesBaseWBPick`): `clipped` against the photosites of the file, a
  patch that is neutral as shot gives the as-shot light back, and a picked patch renders with
  R = G = B through `okp_render`, at scale 8 and from the tiles of scale 1.

Measured on the sample set (49 intact RAW files, 4 bodies):

- Highlights: of 1.18 million green-clipped pixels at scale 8, 25 (0.002 %) are more than 2 %
  magenta with the rule (worst 3.5 %); with the rule switched off, 92 % are.
- Default render against the embedded JPEG, mid-tones, mean per body: Q2 −1.04 EV, A7C II
  −1.44 EV, RX100 VII −0.82 EV, A7 IV −1.38 EV; mean ΔE 9 to 12, and 2 to 7 once the exposure
  offset is taken out. The render is darker because nothing applies a baseline exposure or
  the camera's tone curve yet (`baseline_exposure` and `tone_curve` are resolved by WP-A3 and
  not connected; the Sony bodies record no baseline exposure). This is reported, not tuned.

## 18. Lens corrections (WP-A7)

`core/src/geometry/lens.[ch]`. The lens switches of the params (`lens.distortion`,
`lens.vignette`, `lens.ca`, all on by default) belong to the base: `okp_base_build(img, scale,
okp_params_lens_flags(params), …)`. A flag for a correction the file has no data for changes
nothing. Without any applicable data, or with the flags off, the develop driver takes the path
it took before this package existed and the output is bit-identical to it (tested).

### 18.1 What the files of the four bodies carry

Verified on the sample set (49 intact RAW files; census in `tools/corpus/REPORT.md`):

| Body | Lens data in the file | Applied |
|---|---|---|
| Leica Q2 (DNG) | OpcodeList1: `FixBadPixelsConstant` (constant 0). OpcodeList3: `WarpRectilinear`, three planes, radial terms only, centre 0.5, 0.5. No OpcodeList2, no `FixVignetteRadial`, no `GainMap` | bad pixels (always); distortion; lateral CA. `lens_data` = distortion, ca |
| Sony RX100 VII (ARW) | raw-IFD tables 0x7032 vignetting (16 values, status 257), 0x7035 chromatic aberration (2 × 11, status 1), 0x7037 distortion (11 values, status 17) | distortion; lateral CA. Not the vignetting table. `lens_data` = distortion, ca |
| Sony A7C II (ARW), FE 35mm F2.8 ZA | the same tags, 16 knots; distortion status 0, CA status 1, vignetting status 272 | lateral CA only: with status 0 the camera left the distortion uncorrected, in its own JPEG too. `lens_data` = ca |
| Sony A7C II, A7 IV with adapted manual lenses | status 255 / 511, tables of zeros | nothing: the no-op path |

### 18.2 DNG opcodes

Lists are read as the DNG specification (1.4, chapter 7) lays them out: big-endian, a count,
then per opcode id, version, flags and parameter length. Every read is bounds-checked against
the list, which the container parser has bounds-checked against the file.

| Opcode | List | What happens |
|---|---|---|
| `FixBadPixelsConstant` (4) | 1 | stage 1: a raw value equal to the constant is rebuilt from the nearest photosites of its own colour. Not a lens switch |
| `GainMap` (9) | 2 | stage 3: a bilinear gain per CFA plane on the linear CFA (`lens.vignette`) |
| `FixVignetteRadial` (3) | 2, 3 | a radial gain `1 + k0 r² + … + k4 r¹⁰`, in stage 3 or stage 5 (`lens.vignette`) |
| `WarpRectilinear` (1) | 3 | stage 5: one or three planes of radial and tangential terms (`lens.distortion`; three planes: `lens.ca`) |
| any other id, a known one in a list where it does not apply, or parameters that do not parse or are not plausible | any | **optional** (flag bit 0): skipped, as the specification allows. **Not optional**: the file is not developable, `reason` is `unsupported_opcode`, `okp_base_build` answers `OKP_E_UNSUPPORTED`. A list that does not parse to its end counts the same way. Nothing is applied half, and nothing renders silently wrong |

Not exercised by any sample and implemented from the specification alone: tangential terms,
`FixVignetteRadial`, `GainMap`, a one-plane warp.

### 18.3 Sony tables

Sony does not document the tags. The model was **derived from the sample set** and is tested
against it; the measurements are recorded at the top of `lens.c`. Value `i` of `n` belongs to
the radius `i / (n − 1)` of the half diagonal of the image rectangle; values are joined by a
Catmull-Rom spline; a point of the corrected picture at radius `r` reads the sensor at
`r · D(r)` with `D = 1 + v / 2¹⁴` (distortion), and the red and blue planes at that radius
times `1 + v / 2²¹` (first and second half of the CA table). A table is applied when its status
is neither 255 (no table) nor 0 (the camera did not apply it). The vignetting table is never
applied: the raw data already contains that compensation (the camera's JPEG and the
uncorrected render agree over the radius within 0.02 stops where the table asks for 1.9, and
the raw noise grows towards the corners as a digital gain makes it grow).

### 18.4 Stage 5: the warp and the gain

- **One resampling.** Distortion and lateral CA are one map: each colour plane of the
  white-balanced camera RGB is read at its own source position. The three switches work on
  their own: distortion without CA moves all planes with the green one; CA without distortion
  leaves green untouched and registers red and blue to it.
- **Kernel**: Catmull-Rom cubic convolution, 4 × 4 taps, limited to the range of the four
  pixels around the source position widened by an eighth (as stage 12, section 16.7). It
  interpolates: a plane that does not move is returned bit for bit. Taps past the edge of the
  base repeat the edge pixel. A scalar reference kernel; cost in 18.6.
- **Scales.** Each base is warped at its own scale from the camera image of that scale, so
  the geometry is the same at scales 1, 2, 4 and 8 (tested on a synthetic grid: lines bent by
  many pixels come back straight and in place within about 0.1 pixel of the scale, at scales 1,
  2 and 4; tiles, the preview builder and the rectangle driver agree bit for bit at all four).
- **Vignetting gain** in linear light: OpcodeList2 gains on the linear CFA before white
  balance (stage 3), OpcodeList3 gains on camera RGB in stage 5, before or after the warp as
  the list orders them, limited to the white level the highlight rule works with.
- **The white-balance picker** needs nothing new: it reads the base, which is the corrected
  picture, through the geometry of stage 12.

### 18.5 What a base depends on

A base is a function of the file's bytes, the scale and the lens flags it was built with
(`okp_base_info.lens`). Nothing else of the params enters. A cache of bases or of anything
derived from them (proxies, WP-E3) is keyed by the file (its content hash), the scale, **the
lens flags masked with the file's `lens_data`** (flags for data the file does not have change
nothing) and the core's version, since a change to these kernels changes the pixels. An export
(WP-A8b) builds its scale-1 base with `okp_params_lens_flags(params)` like every render, and
then gets the same corrections at full resolution.

### 18.6 Measurements

Sample set, `make test-samples` (`core/tests/lenscheck/`), 2026-12-10. Geometry is the
distance between where a detail lies in the default render and in the camera's embedded JPEG,
in percent of the half diagonal, over a 32 × 22 grid of patches; the gate of PLAN.md is 0.5 %.

| Body | Files judged | Corrected: median / 95th percentile (worst file) | Uncorrected |
|---|---|---|---|
| Leica Q2 | 13 of 16 | 0.08 % / 0.18 % (0.10 % / 0.28 %) | 0.55 % / 4.3 % (1.5 % / 6.0 %) |
| Sony RX100 VII, 9 to 72 mm | 14 of 15 | 0.01 % / 0.03 % (0.01 % / 0.07 %) | 1.0 % / 2.3 % (1.8 % / 7.9 %) |
| Sony A7C II | 13 of 13 | 0.01 % / 0.02 % (0.04 % / 0.16 %) | no distortion data applied |
| Sony A7 IV | 4 of 5 | 0.01 % / 0.02 % (0.01 % / 0.02 %) | no distortion data |

Files not judged have too little detail that both pictures show (blown, dark or unsharp
frames). The Q2 figure contains a constant offset of about 2 pixels of the full picture
between the camera's JPEG and the DNG default crop, with and without the correction.

Lateral CA, red and blue against green in camera RGB beyond 0.6 of the half diagonal, in
pixels of the full picture (medians over the files that could be measured): Q2 red 1.2 → 0.2,
blue 0.8 → 0.2; RX100 VII red 1.1 → 0.1, blue 0.9 → 0.3. A single file is good to about 0.2
pixels in red and 0.5 in blue. The 35 mm lens on the A7C II has too little aberration to
measure (0.2 to 0.3 pixels with and without). Vignetting: the camera's JPEG and the render
agree over the radius within 0.06 stops for every body, with no gain applied.

Cost (`core/tests/bench_base.c`, synthetic 47 MP Q2 file with the warp of a sample file, 24
threads, a loaded machine): the scale-4 preview base takes 55 to 60 ms against 14 ms without
the warp (one thread: 320 ms against 90 ms, above the 300 ms target, which the pool meets);
the tiles under a 2048 × 1366 view at scale 1 take 60 ms against 3 ms; every scale-1 tile
takes 0.8 to 0.9 s against 0.05 s (one thread: 5.5 s). The warp is a scalar kernel of about
110 ns per pixel and thread; a SIMD version is the obvious next step for exports.

## 19. Export, stage 14 and the TIFF reader (WP-A8b)

`okp_export(img, params, opts, write, user, err)`: the developed image at full resolution (or
fitted into a size), stages 1–14, encoded as JPEG or TIFF with an ICC profile and EXIF, streamed
to `write` in order. Code: `core/src/encode/` (`export.c` is the driver; `okp_export.h` the
internal API of the parts), `core/src/decode/tiffrgb.c` and its codecs. Tests:
`core/tests/test_export.c`, `test_tiffrgb.c`, `fuzz_tiffrgb.c`, `core/tests/exportcheck/`
(Go, through `okphotoctl`, with independent readers), `bench_export.c`.

### 19.1 What runs

```
source rows (W0 x H0, the developed image)
  RAW, synthetic   okp_render of the scale-1 base, strips of 128 rows, RGB16
  TIFF             the TIFF reader, orientation applied, colour converted (19.6)
→ resize           only when the output is smaller (19.2), linear light
→ stage 14         output sharpening (19.3), sRGB-encoded values
→ quantise         8 bit: floor(v · 255 + d(x, y)), the dither of section 16.8 at the output
                   pixel's position; 16 bit: round(v · 65535)
→ sink             JPEG (A8a's streaming encoder) or TIFF (19.5), ICC and EXIF (19.4)
```

- **Stages 1–13 are the Develop view's.** A strip is the view `{0, y0 / H0, 1, n / H0}` at 1:1,
  rendered from a scale-1 base the export builds with `okp_params_lens_flags(params)`: the same
  base, tile cache, sampler, plan and kernels as `okp_render` (A6's kernels and A7's lens
  corrections apply without change). For axis-aligned views the export runs the kernels of
  `pipeline/stages.h` itself, rows in parallel (`okp__render_rows` on the window that
  `okp__base_read_rect` develops on the context's threads); with a crop angle, or a developed
  image wider than `OKP_MAX_OUT_DIM` (then in column blocks), it calls `okp_render`. Either
  way a strip is exactly what `okp_render` gives for that view, and since 16-bit output is not
  dithered, strips tile exactly: **an unsharpened, full-size 16-bit export equals
  `okp_render`'s RGB16 of the whole developed image, sample for sample**, and an 8-bit export
  equals its RGB8 except for at most one code where the 16-bit rounding crosses a dither
  decision (measured: under 0.5 % of the samples).
- **Memory.** Every stage keeps only the rows the next one reads (ring buffers indexed by row
  number): the render strip (128 rows of RGB16), the window of base pixels under it, the
  resize window (one filter span of output-width rows), the sharpening window (2 taps + 1 +
  128 rows) and one batch of quantised rows. The export's base has a tile cache of its own whose
  bound is lowered to what one strip reads: three rows of tiles across the base (columns when
  the developed image is turned a quarter; both with a crop angle), plus the scale-8 overview.
  The JPEG encoder with optimised Huffman tables (A8a) keeps the coded symbols of the whole
  image, about 1.2 bytes per pixel for a photograph at quality 90. A 47 MP float image is never
  held: peak resident memory of a whole `okphotoctl export` of a 47 MP Q2 file, the mapped
  85 MB DNG included, is in 19.8.
- **Threads.** Within a batch rows are independent and run on `okp__parallel_ranges` with the
  context's thread count; tiles are developed on the same threads; the JPEG encoder gets the
  thread count too. Output bytes do not depend on the thread count (tested).
- **Cancel** (`opts->cancel`) is checked before every batch and inside the parallel pieces and
  the render: `OKP_E_CANCELLED` within a batch's time. A write function that returns nonzero
  stops the export with `OKP_E_IO`. In both cases the caller discards what was written
  (`okphotoctl` writes to `FILE.part`, the daemon to a hidden temporary file).

### 19.2 Sizes

`max_width` and `max_height` (0 = no limit on that axis): the output is the largest size with
the developed image's aspect ratio that fits, never larger than the developed image, each side
rounded to the nearest pixel and at least 1 (`okp__fit_size`, the rule of A8a's thumbnails).
API.md's `long_edge` is both limits at once. When the output is smaller the image is reduced by
a separable **Lanczos-3** filter widened by the reduction factor (the filter of A8a's
`okp_resize.h`; Duchon 1979), on float rows in **linear light**, output pixel `i` sampling the
source at `(i + 0.5) · in / out`, taps past the edge dropped and the weights renormalised;
negative lobes are clamped to 0..1 before the transfer curve. The full-resolution render runs
first, so a reduced export costs about as much as a full one plus the filter (stage 12's own
filter is a preview filter: area-like and limited to 8× reductions).

### 19.3 Stage 14: output sharpening

An unsharp mask on luma, applied to the output pixels (after the resize) in sRGB-encoded
values, before quantisation:

```
Y'  = 0.2126 R' + 0.7152 G' + 0.0722 B'             encoded values 0..1 (Rec. 709 luma)
G   = Gaussian, sigma = sharpen.radius output pixels, taps to ceil(3 sigma) on each side,
      weights normalised, edges repeat the outermost pixel
D   = G * Y' − Y'                                   computed as sum of w (Y'_neighbour − Y'_centre)
out = clamp01(c − (sharpen.amount / 100) · D)       for c = R', G', B'
```

- The same change is added to R', G' and B': no colour fringes, greys stay grey.
- `D` is evaluated as weighted differences (a horizontal pass of differences, then a vertical
  pass of those plus a vertical pass of differences of luma), so a flat field gives exactly 0:
  flat areas, black and white are never touched, bit for bit.
- At a step of height `h` the overshoot on each side is at most `amount / 100 · h / 2`, then
  clamped to 0..1; it grows with `amount` and with `radius`.
- `amount` 0, or `OKP_EXPORT_NO_SHARPEN`, does not run the stage at all: the file is the same
  bytes either way.
- Encoded rather than linear values, because the transfer curve is close to perceptually
  uniform: a halo is about equally visible on dark and light sides of an edge.
- Streaming: the stage reads a window of `2 · taps + 1` rows; the result is the same as a
  whole-image filter (tested against a direct two-dimensional double-precision mask).
- `okp_render` never applies it (decision 29): previews at every scale, the 1:1 view included,
  show the picture before output sharpening. API.md's `sharpen` option chooses `none`, the
  edit's own sharpening (`screen`), or a stronger and wider one (`print`).

### 19.4 Metadata

**ICC profile** (`encode/icc.c`), embedded unless `OKP_EXPORT_NO_ICC`: a compact ICC v2.1
display profile generated in code from IEC 61966-2-1 (sRGB primaries, D65 white, the sRGB
transfer curve as a 1024-entry `curv`, colorants Bradford-adapted to the D50 PCS and rounded so
that they sum to the PCS white exactly; description "sRGB IEC61966-2.1"), deterministic, 2,524
bytes. No vendor profile is copied. Version 2 because every colour-managed reader handles it;
a reader that ignores the profile assumes sRGB, which is what the file holds. In JPEG it is APP2
`ICC_PROFILE` (ICC.1 annex B.4); in TIFF tag 34675. A Display P3 profile is built by the same
code and tested, for when `OKP_CS_DISPLAY_P3` becomes available; today it gives
`OKP_E_UNSUPPORTED`.

**EXIF** (`encode/exif_write.c`), written unless `OKP_EXPORT_NO_EXIF`: the source's own tags,
copied value for value from a whitelist and written little-endian:

| Where | Copied | Written by the export |
|---|---|---|
| IFD0 | Make, Model, DateTime, ImageDescription, Artist, Copyright, X/YResolution and ResolutionUnit (72 dpi when the source has none) | Orientation 1 (the pixels are upright), Software `OKPhotos <version>`, YCbCrPositioning 1 (JPEG) |
| Exif IFD | ExposureTime, FNumber, ExposureProgram, ISO and the sensitivity tags, DateTimeOriginal / Digitized, OffsetTime / Original / Digitized, SubSecTime*, the APEX values, ExposureBias, MaxAperture, SubjectDistance, MeteringMode, LightSource, Flash, FocalLength, SensingMethod, CustomRendered, ExposureMode, WhiteBalance, DigitalZoomRatio, FocalLengthIn35mmFilm, SceneCaptureType, GainControl, Contrast, Saturation, Sharpness, SubjectDistanceRange, LensSpecification, LensMake, LensModel | ExifVersion 0232, FlashpixVersion 0100, ColorSpace 1 (sRGB), PixelXDimension / PixelYDimension of the output, ComponentsConfiguration (JPEG) |
| GPS IFD | every GPS tag (0–31), unless `OKP_EXPORT_NO_GPS` | |

Never written: MakerNote (the camera's private processing data, whose offsets break when
moved), UserComment, serial numbers (body and lens), ImageUniqueID, the thumbnail IFD (IFD1
would show the unedited picture), the interoperability IFD, XMP, IPTC and Photoshop blocks
(they can carry the source's develop settings and a stale orientation). A lens name the
container found outside the Exif IFD is written as LensModel. In JPEG the block is APP1
`Exif`, at most 65,527 bytes: copied strings are dropped, longest first, until it fits. In TIFF
the same tags are part of the file's own IFD0 with Exif and GPS sub-IFDs. A synthetic image has
only the generated tags.

### 19.5 Formats

- **JPEG** (`OKP_EXPORT_JPEG`): A8a's encoder, streaming, `jpeg_quality` 1–100 (0 = 90),
  `jpeg_subsampling` auto / 4:4:4 / 4:2:0, optimised Huffman tables, then APP0 JFIF, APP1 EXIF,
  APP2 ICC. At most 65,535 pixels a side.
- **TIFF** (`OKP_EXPORT_TIFF8`, `TIFF16`): baseline TIFF 6.0, little-endian, RGB, chunky,
  **uncompressed** (as the contract's format names say: every reader opens it, it streams at
  disk speed; Deflate would save 30–50 % but costs more time than the rest of the export),
  strips of about 256 KiB. The header, every directory and value (ICC, Exif and GPS IFDs)
  come first and the strips last, so the file is written front to back in one pass. Classic
  TIFF has 32-bit offsets: a 47 MP 16-bit file is 280 MB and the largest image the render can
  produce (16,384²) 1.6 GB, so BigTIFF is never needed; a file that would pass 4 GiB is
  `OKP_E_LIMIT` (tested). 16-bit samples are `round(v · 65535)` of the sRGB-encoded value.
- `colorspace`: `OKP_CS_SRGB`. `OKP_CS_DISPLAY_P3` gives `OKP_E_UNSUPPORTED`.

### 19.6 TIFF sources and the TIFF reader

A plain TIFF (format `tiff`, `not_raw`) opens through the container parser (A1); `okp_export`
reads its pixels with the baseline reader (`decode/tiffrgb.h`) and writes them **as stored**:
EXIF orientation applied, converted to the output colour space, fitted and sharpened as the
options and `params.sharpen` say; every other develop parameter is ignored (Develop is not
available for TIFF in v1). Import makes the previews of scans this way: `okphotoctl export
SCAN --max-width 2048 --max-height 2048 --no-sharpen --metadata none`.

Read (IFD0): photometric RGB (3 or more samples, extra samples ignored) and grey
(BlackIsZero, WhiteIsZero); 8 or 16 bits per sample, unsigned; chunky (planar only with one
sample); strips or tiles; compression none, LZW (TIFF 6.0 section 13, MSB-first codes with the
early change), Deflate (8 and 32946: zlib, RFC 1950 / 1951, Adler-32 checked) and PackBits;
predictor 1 or 2; either byte order. Not read (`OKP_E_UNSUPPORTED`; the file still opens and
reports its metadata): JPEG-in-TIFF, old-style LZW, CCITT, floating point and predictor 3,
1/2/4-bit, palette, CMYK, YCbCr, CIELab, FillOrder 2, planar RGB. The two sample scans are 8-bit
RGB, Deflate with predictor 2, 16 rows per strip and an sRGB profile; LZW, 16-bit, tiles and
the other variants are covered by synthetic files, by files written with Go's zlib and by
libtiff's own (`exportcheck`).

**Colour.** An embedded ICC profile of the matrix / TRC kind (RGB: rXYZ, gXYZ, bXYZ, the three
TRCs as `curv` or `para`; grey: kTRC) is applied: TRC to linear, the colorants to XYZ (D50),
Bradford to D65, then stage 13a's gamut map into the output space. A profile that is sRGB as
far as 8 or 16 bits can tell (colorants within 2 × 10⁻³, curves within 1/1024) is treated as
sRGB exactly, so an sRGB scan exported at full size without sharpening reproduces its pixels
bit for bit (tested on both sample scans). Without a profile, or with one of another kind
(LUT-based), the pixels are taken as sRGB.

**Safety.** Every strip and tile is checked against the file size when the reader opens
(`OKP_E_TRUNCATED` past the end); decoders write into a buffer of the chunk's exact decoded
size and stop there, so no input can make them produce more (the decompression-bomb limit is
the image size, which `max_pixels` bounds); a band (a strip, or a row of tiles) over 256 MiB
or more than 2²⁰ strips or tiles is `OKP_E_LIMIT`; a stream that ends early leaves the rest of
its chunk black, a malformed one is `OKP_E_FORMAT`. Orientations 5–8 need the image's columns:
the file is decoded whole (at most 1 GiB, else `OKP_E_LIMIT`); 1–4 stream by bands.
`core/tests/fuzz_tiffrgb.c` fuzzes the codecs, the ICC reader, the reader and the export.

### 19.7 Errors

`OKP_E_INVALID` (NULL, unknown format, flag, subsampling or colour space value, quality outside
0–100, geometry out of range), `OKP_E_PARAMS` (`sharpen` out of range, with the field),
`OKP_E_UNSUPPORTED` (Display P3; an image that cannot be developed or a TIFF variant that is not
read), `OKP_E_TRUNCATED`, `OKP_E_FORMAT` (from the base or the TIFF reader), `OKP_E_LIMIT`,
`OKP_E_NOMEM`, `OKP_E_IO` (the write function failed), `OKP_E_CANCELLED`. Nothing is written
when an option is invalid.

### 19.8 Measured

On this machine (24 threads, AVX2; stages 1–13 with WP-A6's SIMD kernels on the context's
worker pool, which the export's own row splits use too), shared with other work while measured:

| Export | All threads | One thread |
|---|---|---|
| 47 MP Q2 DNG (synthetic, `bench_export`) → JPEG q90 4:2:0, default params (sharpening 40) | 340–490 ms | 0.95–1.2 s |
| the same → 16-bit TIFF | 240–260 ms | |
| the same file with a Q2's WarpRectilinear (lens corrections on, WP-A7) → JPEG | 1.08 s | 5.6–5.8 s |
| a real Q2 sample (its own warp) → JPEG, the same settings | 1.04 s | 5.8 s |

Breakdown of 340 ms (all threads): stages 1–13 (tiles developed and the render kernels, rows
in parallel) 114 ms, RGB16 to float 13, sharpening 20, sharpened rows quantised 43, JPEG
encoder 149 (A8a's encoder, which runs threads of its own; the larger part on a detailed
photo). Before WP-A6 (scalar kernels) the same export took 490 ms, 1.55 s on one thread. With
the warp, stages 1–13 take 870 ms of 1.08 s (5.25 s of 5.8 s on one thread): stage 5 is the
scalar reference kernel of section 18.4 run on every pixel; a SIMD version of it is what would
bring a Q2 export back to about 0.4 s. The PLAN 7.7 target (≤ 1.5 s) is enforced by
`make bench-gate` for both (`export.full_47mp`, `export.full_47mp_lens`); the one-thread
figures are reported only. These are the figures of WP-A8b, with Malvar-He-Cutler; section 21.6
has both demosaics measured side by side (wave 5).

Whole `okphotoctl export` processes on the sample set (`TestSamplesExport`, default params of
each file, so the lens corrections of section 18 on; JPEG q90 4:2:0; process start, the mapped
file and the write included), measured with WP-A7 merged on a machine at load 18–20: median
1.46 s for a Q2 file (1.13–2.36 s), 0.70 s A7C II, 1.2 s A7 IV, 1.46 s RX100 VII (stage 5
runs for every file with lens data, section 18.1); before WP-A7, on a quieter machine, 890,
560, 450 and 330 ms. Peak resident memory (the whole process, the mapped RAW file included):
298–444 MiB for the Q2 files (47 MP; their float image alone would be 535 MiB), 227–290 MiB
A7C II, 243–269 MiB A7 IV, 198–235 MiB RX100 VII; the test bounds it at 700 MiB. One Q2 file
through `bench_export --rss`: 230 MiB on one thread, 283 MiB on 24. The JPEG and the 16-bit
TIFF of a file differ by 0.4–0.5 codes on average over 8 × 8 blocks (JPEG coding). The two
scans export at full size in 40 and 74 ms with every sample equal to the file's, and their
2048 px previews take 63 and 103 ms.

## 20. Proxies (WP-E3)

A proxy (`.okpx`) is one preview base (scale 2, 4 or 8) of a RAW file saved with everything a
render needs except the RAW. Develop keeps one per asset in `CACHE/proxies/ab/cd/<sha>.okpx`
(STORAGE.md 4) to open a photo again at once, and when its original is not on the SSD and its
root is offline. Code: `core/src/container/proxy.c`; API in `okphoto.h` (`okp_proxy_write`,
`okp_open_proxy`, `okp_open_proxy_mem`, `okp_proxy_get_key`, `OKP_IMG_PROXY`). Tests:
`core/tests/test_proxy.c`, `core/tests/fuzz_proxy.c`, `internal/imaging/proxy_samples_test.go`.

### 20.1 What an image opened from a proxy is

An `okp_image` with `OKP_IMG_PROXY` and `OKP_IMG_DEVELOPABLE`, the original's size,
orientation and `OKP_IMG_LENS_*` flags, and no embedded preview. `okp_base_build` on it succeeds
for the stored scale and lens flags that mask to the stored ones (18.5), copying the stored
pixels, and answers `OKP_E_NOT_FOUND` for anything else. `okp_meta_json` returns the original's
metadata JSON as it was written; `okp_params_default` the original's defaults.

**Renders are the same bytes as from the live base** (tested on the synthetic RAW chart at every
scale and lens setting, and on two files of each body at scales 2, 4 and 8, with params that use
every stage, a named profile, a custom white balance, rotate, flip and an angled crop; histogram
and white-balance picker too). That is by construction, not by tolerance: the pixels are the
base's float32 values, and stage 7 and the picker resolve the image's colour (profile by camera
model; the file's colour matrices, calibration, analog balance, as-shot neutral or white,
baseline exposure; the camera crop) from a container that the proxy rebuilds with exactly those
fields of the original's (`okp__proxy_container`).

Leica Original uses the Q2's largest complete JPEG when its supported header dimensions match
those of the full RAW base (at most 64 MiB, EOI in the final 4 KiB). The base key is
`OKP_BASE_CAMERA_JPEG` instead of RAW lens flags. Decode at preview scale, undo the sRGB
transfer and convert to linear Rec.2020, then run stages 7 onward. At 1:1 retain RGB8 and a
scale-8 overview, converting windows as requested rather than allocating a full float base.
Unedited JPEG export may bypass rendering entirely (API.md 6.6).

For the monochrome RAW fallback (PARAMS.md 7), the original checks the
largest small, complete JPEG (64–1024 px wide, 48–1024 px high, at most 1 MiB; normally the
720 × 480 companion), never decompressing the full-size preview. At 1/8 decode every RGB
triple must have identical channels and the range must span at least eight levels. Colour,
flat, missing and undecodable thumbnails retain the generic colour settings. This check runs
for defaults and proxy creation, not on slider changes. The proxy stores the result because it
has no JPEG. Version 1 and 2 proxies still work except for Q2 DNGs, which must rebuild from the
original once rather than silently reverting to colour.

### 20.2 The format, version 3

All integers little-endian. Pixels are float32 in little-endian byte order (the format is only
written and read on little-endian machines: x86-64, arm64).

| Offset | Size | Field |
|---|---|---|
| 0 | 8 | magic `89 4F 4B 50 58 0D 0A 1A` (`\x89OKPX\r\n\x1a`) |
| 8 | 4 | format version, 3 |
| 12 | 4 | header size, 256 |
| 16 | 8 | checksum: XXH64 (seed 0) of bytes 24 to the end of the file |
| 24 | 8 | file size |
| 32 | 24 | core version (`OKP_VERSION_STRING`, NUL padded) |
| 56 | 4 | base revision (`OKP__BASE_REVISION`, `core/src/base/base.h`) |
| 60 | 4 | Q2 flags: bit 0 monochrome, bit 1 full-frame JPEG |
| 64 | 32 | key: SHA-256 of the original |
| 96 | 4 | key: scale, 2, 4 or 8 |
| 100 | 4 | key: RAW lens flags masked with the file's lens data, or `OKP_BASE_CAMERA_JPEG` |
| 104 | 4 | the original's `OKP_IMG_DEVELOPABLE` and `OKP_IMG_LENS_*` flags |
| 108 | 12 | full width, full height (the scale-1 base), orientation 1–8 |
| 120 | 8 | base width, base height (`full / scale` rounded down, at least 1) |
| 128 | 8 | colour block offset (256) and size |
| 136 | 8 | metadata JSON offset (right after the colour block) and size (1 B to 1 MiB) |
| 144 | 16 | pixel offset (a multiple of 64, at most 63 zero bytes after the JSON) and size (`width × height × 12`) |
| 160–255 | | zero |

The colour block holds, in a fixed order: EXIF make and model (64 bytes each, NUL padded),
the container format, `raw.present`, and every field of the container's `okp__color` (colour
planes, ColorMatrix, ForwardMatrix, CameraCalibration 1 and 2 with their illuminants,
AnalogBalance, AsShotNeutral, AsShotWhiteXY, BaselineExposure, the Sony WB levels, the as-shot
multipliers), then the camera crop and whether there is one. Booleans are 32-bit 0 or 1,
numbers float64. The pixels are rows of `width × 3` floats, no padding; nothing follows them.

**Opening checks the whole file before it returns**: magic, version, header fields and
section bounds (`OKP_E_FORMAT`, `OKP_E_TRUNCATED` when the file is shorter than its size field,
`OKP_E_UNSUPPORTED` for another format version, core version or base revision), the key against
the one asked for (`OKP_E_NOT_FOUND`, before reading the pixels), the checksum over everything,
every pixel finite, the colour block (printable names, booleans, a crop inside the picture) and
the metadata being one JSON object. A file that opens renders what was saved; one that does not
is never half used. Fuzzed by `fuzz_proxy` (inputs as they are, and with size and checksum
fixed up so the checks behind the checksum see hostile values).

**Why the core version and the base revision**: a change to stages 1–6 changes the pixels of a
base (18.5), and a proxy must equal the base the core would build. `OKP__BASE_REVISION` is bumped
in every change that alters the bits of a base (the golden bases of `testdata/golden/base`
changing is the sign); the version string changes with releases.

### 20.3 Why uncompressed float32

The goal was a proxy whose renders are the renders of the live base, and an open well under
100 ms. Measured on the sample set (2026-12-10, `internal/imaging` `TestSamplesProxyRoundTrip`,
24 threads, warm page cache):

| Body | Default preview scale | Proxy at it | Open + base | Scale 4 | Scale 8 |
|---|---|---|---|---|---|
| Leica Q2, 47 MP | 4 (2092 × 1396) | 35.0 MB | 14 ms | 35.0 MB, 14 ms | 8.8 MB, 3 ms |
| Sony A7C II, 33 MP | 2 (3504 × 2336) | 98.2 MB | 39 ms | 24.6 MB, 11 ms | 6.1 MB, 2 ms |
| Sony A7 IV, 33 MP | 2 | 98.2 MB | 40 ms | 24.6 MB, 8 ms | 6.1 MB, 2 ms |
| Sony RX100 VII, 20 MP | 2 (2736 × 1824) | 59.9 MB | 21 ms | 15.0 MB, 4 ms | 3.7 MB, 1 ms |

(The default preview scale is the coarsest whose long edge reaches 2048 pixels.) The load is a
memory copy and a checksum: about 2.5 GB/s, so reading the file from the SSD dominates when it
is not cached. Against the alternatives:

- **Half floats** would halve the files and cost about 0.05 % of a value (11-bit mantissa),
  under one 8-bit code in most renders but not always; renders would no longer be bit-identical
  and every test of 19.1 would turn into a tolerance. Not worth a 2× size on an SSD cache.
- **16-bit integers** cannot hold the negative values and the highlight headroom above 1.0
  without a scale chosen per file, with the same loss.
- **Lossless compression** (byte planes and an entropy coder) would save perhaps a third to a
  half at tens of milliseconds per open, and needs an entropy coder the core does not have
  (no dependencies, PLAN 4). It is the obvious step if the cap holds too few proxies.

With the default 20 GB cap (`proxies_cap_bytes`) that is about 570 Q2 proxies, 200 of the 33 MP
Sony bodies and 330 RX100 VII ones: the photos of the last several Develop sessions, which is
what a proxy is for.


### 20.4 When proxies are written

After every preview base Develop builds from an original at the asset's preview scale (the
first open, and again when the lens switches change), in the background (`internal/develop`
`proxy.go`): one second later, one write at a time, without the base's render slot, cancelled
with the daemon; a failure is logged and the proxy is simply missing. **Not at import**: the
import builds its rendered preview in an `okphotoctl` child (WP-B5) within 250 ms per photo,
and a proxy there would add the write of 35 to 98 MB per photo and, worse, fill the 20 GB cap
with every card imported (500 A7C II files are 49 GB of proxies), evicting the proxies of the
photos actually being developed. Libraries are never proxied in the background.

## 21. The full-resolution demosaic: RCD (wave 5)

PLAN 7.3 names "a better demosaic (RCD class)" as an upgrade behind the same parameters. Since
wave 5 stage 4 at scale 1 is a ratio-corrected, directional demosaic of that class
(`core/src/base/rcd.c`, `rcd_vec.h`, `rcd_avx2.c`, `rcd_neon.c`; the driver `okp__rcd_rows` in
`develop.c`). It applies to scale 1 only: 1:1 Develop tiles and export. The preview scales bin
(section 17.4) and never run a demosaic.

### 21.1 The method and where it comes from

Written from the published description of *Ratio Corrected Demosaicing* by Luis Sanz
Rodríguez (2017, v2.x; as described in its method notes and in the RawTherapee and darktable
manuals). No source code of another implementation was copied or translated; the arrangement
into row kernels, the exact-arithmetic forms and the handling of values outside 0..1 are this
project's. Per photosite, on the white-balanced CFA of stage 3:

1. **High-pass energies** in four directions (vertical, horizontal and the two diagonals): the
   square of `(c[-3] - c[-1] - c[+1] + c[+3]) - 3 (c[-2] + c[+2]) + 6 c[0]` along the direction.
2. **Direction maps**: `VH = sV / (sV + sH)` and `PQ = sP / (sP + sQ)`, where each `s` is the
   sum of that energy at the site and its two neighbours along the direction (at least 1e-10).
3. **Low-pass**: the 3 × 3 filter `1 2 1 / 2 4 2 / 1 2 1` over 16.
4. **Green at a red or blue site**: from each of the four green neighbours an estimate
   `g + g (lpf - lpf') / (1e-5 + |lpf| + |lpf'|)` (`lpf'` two sites further in that direction:
   the ratio correction), the two of an axis blended towards the side with the smaller
   gradient, the two axes blended by `VH` (the more decided of its value at the site and the
   mean of its four diagonal neighbours).
5. **Red at blue sites and blue at red sites**: colour differences to green along the two
   diagonals, blended the same way with `PQ`.
6. **Red and blue at green sites**: colour differences to green along the two axes, blended
   with `VH`.

Differences from the published method, all on purpose:

- **No clamp to 0..1**, in or out. Stage 3 keeps values below black negative and highlight
  headroom above 1.0 (sections 4 and 17.3), and so does this. The ratio correction divides by
  `eps + |lpf| + |lpf'|` (the published form has no absolute values), so the factor applied to a
  green neighbour stays within 0..2 where noise takes the low-pass through zero.
- **Exactness.** Every blend is "one estimate plus a weight times the difference to the
  other", every colour difference "neighbour plus (green here minus green there)". On a field
  that is constant per colour all differences are exactly zero, so the field comes out exactly
  constant whatever the direction maps say: a blown area stays exactly white (the highlight
  rule of section 17.3 relies on it) and smooth areas gain no rounding noise.
- The mean of a dark, noisy field is not moved (the method is not linear, so this is measured:
  section 21.5).

### 21.2 Kernels, SIMD, threads

Six row kernels (`okp__k_rcd_hpf`, `_dir`, `_lpf`, `_green`, `_cross`, `_rgb`; `base.h` has
what each reads and writes): `restrict` pointers, a row stride, no allocation, no state. The
scalar ones are the reference. The AVX2 (8 sites) and NEON (4 sites) versions are one text,
`rcd_vec.h`, compiled twice; they perform the scalar operations in the scalar order (no fused
multiply-add; division is correctly rounded in both instruction sets) and are **bit-identical**
to the scalar kernels, like every other base kernel (section 11, `base_simd.h`). They are in
the base kernel table behind the runtime dispatch of WP-A6 (`OKP_CTX_NO_SIMD`,
`OKPHOTOS_SIMD=scalar`).

Threads: `okp__develop_rect` runs on its caller's thread, as before. Scale 1 is developed tile
by tile (and, for a warped picture, block by block), and those tiles are spread over the
context's worker pool by `okp__parallel_ranges` in `okp__base_read_rect` / `okp__base_prefetch`
(section 17.6) and by the export's strips: the demosaic is as parallel as the tiles are.

### 21.3 Neighbourhood, tile padding and memory

An output pixel depends on the CFA up to **10 photosites** away in every direction
(`OKP__RCD_MARGIN`): step 6 reads step 5 three sites away, step 5 reads green two sites away
diagonally, green reads `VH` one site away diagonally, `VH` reads the CFA four sites away
(3 + 2 + 1 + 4). The highlight rule adds one. `okp__develop_camera_rect` therefore reads the
rectangle plus 11 photosites on every side (3 with Malvar-He-Cutler), real photosites inside
the valid CFA and mirrored ones past it (section 17.1), and `okp__rcd_rows` computes each
intermediate plane on exactly the margin the next step reads: the energies and the low-pass on
7, `VH` on 6, green on 5, `PQ` on 4, step 5 on 3. No value depends on the rectangle it is
computed in, and with bit-identical SIMD it does not depend on which lane or scalar tail
computed it either: **tiles equal the whole image bit for bit** (tested, section 21.5).

A 256 × 256 tile reads 278 × 278 photosites (262 × 262 before): 13 % more decode, linearize
and stage 3 work per tile. Scratch per rectangle being developed: 26 bytes per photosite read
(10 before): the four planes of the driver (`VH`, `PQ`, low-pass then step 5, green) and twelve
rows. That is 2.0 MB per tile and thread instead of 0.7 MB, from the same pool of at most 64
blocks; the tile cache and its bound (section 17.6) are untouched, so memory at scale 1 is
bounded as before: `tile_cache_bytes` plus one tile and one scratch block per thread.

### 21.4 Proxies and `OKP__BASE_REVISION`

Not bumped (it stays 1), on purpose. A proxy holds a preview base only: `okp_proxy_write`
refuses scale 1 and the reader refuses a header with any scale other than 2, 4, 8 (section
20.2). The preview scales do not run the demosaic, and their bases are the same bits as before
this change: the golden bases under `testdata/golden` did not change, `test_pipeline_reference`
compares every preview scale under both demosaics, and the scale-8 goldens of all 48 real
samples still match. So every proxy on disk is exactly what a new build gives, a stale one
cannot exist, and 1:1 tiles are never served from a proxy (section 20.1). A bump would only
have made every library rebuild its proxies.

### 21.5 Quality, measured

`core/tests/test_demosaic.c`: known linear RGB pictures rendered to a mosaic, demosaiced by
both and compared with the picture. Mean of the four Bayer phases, 320 × 256 pixels, true
photosites in the margin. PSNR in dB (peak 1.0); dE is the mean CIE 1976 difference; false
colour is the mean error of R − G and B − G, × 1000; zipper the mean second difference of the
green error, × 1000.

| Picture | PSNR RCD / MHC | dE RCD / MHC | False colour RCD / MHC | Zipper RCD / MHC |
|---|---|---|---|---|
| Zone plate, below 0.5 of Nyquist | 39.46 / 31.84 | 1.69 / 4.29 | 20.0 / 37.2 | 43.6 / 98.9 |
| Zone plate, 0.5–0.8 of Nyquist | 23.12 / 21.41 | 6.48 / 11.32 | 81.2 / 133.3 | 177.0 / 147.2 |
| Zone plate, above 0.8 of Nyquist | 12.33 / 14.93 | 30.59 / 26.71 | 432.8 / 365.3 | 894.7 / 547.4 |
| Slanted grey edges, seven angles | 49.16 / 34.31 | 0.073 / 0.947 | 0.78 / 8.58 | 2.72 / 16.95 |
| Fine diagonal lines (1.2 photosites wide) | 30.00 / 24.35 | 5.19 / 14.86 | 59.9 / 115.6 | 120.6 / 198.0 |
| Colour chart (saturated patches, soft borders) | 34.53 / 30.48 | 0.72 / 1.81 | 7.8 / 21.1 | 1.2 / 32.3 |
| Smooth scene, no noise | 70.94 / 73.13 | 0.042 / 0.028 | 0.48 / 0.32 | 0.48 / 0.66 |
| Smooth scene + noise, σ 0.5 % of white | 46.91 / 46.39 | 0.670 / 0.668 | 6.73 / 6.47 | 10.6 / 12.9 |
| Smooth scene + noise, σ 2 % | 34.89 / 34.34 | 2.55 / 2.68 | 24.5 / 25.8 | 42.2 / 51.6 |
| Smooth scene + noise, σ 5 % | 26.94 / 26.40 | 6.37 / 6.77 | 59.9 / 64.7 | 105.6 / 129.2 |

RCD is clearly better where aliasing and false colour decide (edges + 15 dB with a tenth of
the false colour; lines + 5.6 dB; colour edges + 4 dB; the zone plate + 7.6 dB up to half of
Nyquist) and 0.5 dB better under noise at every level. Where it is **not** better, stated
plainly:

- **Above 0.8 of Nyquist** a Bayer mosaic no longer holds the picture. Both demosaics return
  patterns that are not in the scene; the linear filter a low-contrast one, RCD a
  higher-contrast one, so its error is larger there (− 2.6 dB). Zipper in the 0.5–0.8 band is
  higher for the same reason while every other number of that band is better. The test bounds
  the loss so that it cannot grow unseen.
- **The noise-free smooth scene**: 70.9 against 73.1 dB, both below a quarter of an 8-bit code.
- **Lateral CA.** Stage 4 runs before stage 5, on a mosaic whose red and blue are still
  displaced. The linear filter leaves each plane where it was and the warp registers them
  (0.045 px apart on the 0.9-pixel lines of `test_lens.c`, with 1.1 px of CA); RCD interpolates
  red and blue as differences to green along green's direction, which pulls a thin line's red
  and blue towards its green before the warp moves them: 0.156 px remain (the preview scales
  carry 0.25 px by binning alone). Bounded by `RCD_CA_TOL` in `test_lens.c`. The cure is to
  correct CA on the mosaic before the demosaic, which is a change of stage 5's place, not of
  this kernel.

A dark flat field under noise as large as itself (many photosites below zero): the mean of
each channel stays within the sampling error of the truth for both, and RCD's output noise is
12–18 % lower (`test_dark_noise_is_unbiased`).

On the real samples (`TestSamplesDemosaicCompare`, the 512 × 512 window at 1:1 in the centre of
each of the 48 intact RAW files, default render, 8-bit codes; numbers only, PLAN 10.1): edge
chroma is the RMS of the 5 × 5 high-pass of Cb and Cr over the pixels with a luma edge, flat
chroma the same over the others, acutance the mean gradient of luma reduced 2 × 2 over its
edge pixels.

| Body (samples with edges) | Edge chroma RCD / MHC | Ratio (per sample) | Flat chroma RCD / MHC | Acutance RCD / MHC |
|---|---|---|---|---|
| Leica Q2 (11 of 16) | 2.58 / 3.27 | 0.79 (0.47–0.96) | 1.72 / 1.76 | 11.08 / 11.62 |
| A7C II (10 of 13) | 2.98 / 3.66 | 0.81 (0.67–0.98) | 1.93 / 2.11 | 11.16 / 11.64 |
| A7 IV (4 of 5) | 1.35 / 1.39 | 0.97 (0.93–1.08) | 1.02 / 1.01 | 11.53 / 11.76 |
| RX100 VII (15 of 15) | 3.22 / 3.51 | 0.92 (0.58–1.05) | 2.62 / 2.66 | 14.19 / 14.70 |

Less colour along edges on every body (a fifth less on the Q2 and the A7C II), no more chroma
noise in flat areas, and a luma gradient 2–5 % lower. Part of that last figure is overshoot
that the linear filter's negative lobes add at an edge and RCD does not; a real photo cannot
say how much, so it is reported as it is and bounded at 7 %. On individual samples of the A7 IV
and the RX100 VII edge chroma is up to 8 % higher (2 of 4 and 6 of 15 samples).

Also tested: scalar == AVX2 == (emulated) NEON for every kernel, bit for bit, on random,
clipped, negative, denormal and flat data, every row length and alignment (`test_simd.c`
`test_rcd_kernels`) and for the whole driver on every picture above; a rectangle equals that
part of the whole (`test_demosaic.c`), tiles equal the whole image and the tile cache equals a
whole build through the public API (`test_base.c`), for all four Bayer phases and with the
base against the mirrored border; flat fields exactly flat to the border; the highlight tests
of WP-A4 unchanged (`test_overexposed_renders_white`, `TestSamplesBaseHighlights`).

### 21.6 Speed, measured

Same machine as section 13 (24 threads, AVX2), shared with other work: load average 10–15
while measured, so each figure is the best of two runs taken alternately with
`OKPHOTOS_DEMOSAIC=mhc` and without (`build/core-tests/bench_base`, `bench_export`; the
synthetic 47 MP Q2 DNG, 8368 × 5584). In ms.

| Every scale-1 tile, stages 1–6, decode included | MHC | RCD |
|---|---|---|
| scalar kernels, 1 thread | 399 | 982 |
| scalar kernels, pool | 75 | 200 |
| AVX2, 1 thread | 281 | 481 |
| AVX2, pool | 50 | 113 |
| AVX2, pool, with the Q2 lens warp (stage 5) | 739 | 813 |
| AVX2, 1 thread, with the warp | 4574 | 4852 |
| 33 MP A7C II, AVX2, pool / 1 thread | 50 / 299 | 94 / 422 |
| The tiles under a 2048 × 1366 view, cold, AVX2, pool / 1 thread | 3.0 / 11.8 | 7.4 / 25.3 |
| the same with the warp, pool | 48 | 55 |

RCD costs about 200 ms of one core for 47 MP with AVX2 (4.3 ns per pixel; 580 ms with the
scalar kernels) and about 63 ms on the pool. The driver sweeps a tile once, each step a few
rows behind the one before, so that its working set stays in the first-level caches; as
separate passes over the planes it took 792 ms instead of 630 ms on one thread and 165 instead
of 136 ms on the pool at the load of that moment.

| Whole export to JPEG q90 4:2:0 (`bench_export`) | MHC | RCD | Budget |
|---|---|---|---|
| all threads (`export.full_47mp`) | 352–419 | 430–437 | 1500 |
| one thread | 1166–1243 | 1171–1213 | – |
| 16-bit TIFF, all threads | 272–288 | 324–327 | – |
| with the lens warp, all threads (`export.full_47mp_lens`) | 1119–1181 | 1140–1149 | 1500 |
| with the lens warp, one thread | 5703–6389 | 5628–5781 | – |

Both budgets hold without touching the warp: `make bench-gate` measured 502 ms and 1262 ms
(best of three, at load 13–15; the warp row spread 1.43 × between repetitions, as it did with
Malvar-He-Cutler, because 870 ms of it is the scalar stage-5 kernel on a loaded machine). The
JPEG of an RCD picture is 12 % smaller (0.45 against 0.51 bits per pixel on this file: less
zipper and less chroma noise to code), which gives back in the encoder part of what the
demosaic costs: on one thread the export is as fast as before. The warp row has about 240 ms
of room under its budget at this load; a SIMD stage 5 (section 19.8) is still what a Q2
export needs most, and it was not needed to keep this budget.

For the optional CUDA JPEG warp, updated CPU timings and the Metal port plan, see [EXPORT_GPU.md](EXPORT_GPU.md).

## 22. Develop brush layers (`core/src/pipeline/layers.c`)

Non-destructive local adjustments masked by painted brush strokes (wire contract in
`docs/PARAMS.md` section 2.1; tests in `core/tests/test_params.c` and `core/tests/test_layers.c`).

### 22.1 Storage and ABI

`okp_params` stays a flat POD struct (no pointers; `OKP_ABI_VERSION` bumped to 2) holding up to
`OKP_MAX_LAYERS` (8) layers, a shared pool of `OKP_MAX_STROKES` (256) strokes and
`OKP_MAX_STROKE_POINTS` (8192) `[x, y]` float32 points (~76 KiB total). Internal library paths
heap-allocate temporary `okp_params` rather than placing them on worker stacks. When
`layer_count == 0` (or when every layer is hidden, paintless/erase-only, or all-neutral),
`plan->layers` is `NULL`, zero extra scratch memory is allocated, and the render path is
bit-identical to the layer-free pipeline.

### 22.2 Upright isotropic coordinate mapping and mask rasterisation

`okp__sampler_init` records an affine map from output pixel centres `(ox, oy)` into **isotropic
shorter-side upright coordinates** `[0, up_w / S] × [0, up_h / S]` where `S = min(up_w, up_h)`
(via `okp__geom_dev_to_upright` in `core/src/geometry/developed.c`). Stroke points are converted
to the same metric space once per plan, so a brush diameter `size` has exact radius `R = size / 2`
along both axes (true circles on non-square images) and stays locked to the image through EXIF
orientation 1–8, `crop`, `crop.angle`, `rotate`, `flip_h`, zoom sub-views, `OKP_VIEW_NO_CROP`,
scale-1 tiled bases and export strips. Masks are clipped to `[0, up_w] × [0, up_h]` so pixels
outside a straightened frame stay black.

Each stroke is compiled into segments grouped in 16-segment chunks with bounding boxes
(`layer_chunk`, `layer_seg`). For each output row `oy`:

- A slab line-vs-AABB test (`clip_row_box`) trims the row to the image bounds, the layer's paint
  union AABB, each stroke AABB, each chunk AABB and each segment AABB.
- Within a stroke, squared distance to a single-point dab or connected polyline segments is
  combined by `min(d^2)` (exact continuous capsule envelope / `max` over infinitely many dabs).
- Feather falloff maps `d <= R(1 - feather)` to `1`, `d >= R` to `0`, and `u = (R - d) / (R * feather)`
  through cubic smoothstep `u^2 (3 - 2u)`; `feather == 0` is a hard disk (`d <= R`).
- Strokes combine sequentially per layer: paint sets `mask = max(mask, alpha)`; erase sets
  `mask *= (1 - alpha)` (leading erase strokes before the first paint stroke are skipped).

### 22.3 Sequential layer evaluation, export and trade-offs

Active layers execute in bottom-to-top stack order on the current underlying **display-linear
Rec.2020** row between global stage 11 (`colour`) and stage 13 (`to_display`), using `5 * row_len`
floats of per-thread scratch (3 layer RGB planes + `mask` + `d2`, plus `1 * row_len` for
pre-layer `ref_luma` when any active layer uses `clarity` or `dehaze`) allocated only when
`plan->layers != NULL`. For each active layer's tight non-zero mask span `[nz0, nz1)`:

1. Copy underlying `(r, g, b)` into the layer scratch span.
2. Run active local kernels through `job->k` (reusing the context's AVX2/NEON or scalar kernels):
   - **Matrix (WB + exposure):** if `wb_mode != as_shot`, relative WB matrix
     `M_wb(layer) * inv(M_wb(global))` (snapped to identity within `1e-6`), scaled by
     `2^exposure`. `wb_mode: "as_shot"` inherits the global WB without changing it.
   - **Dehaze (`dehaze`):** shares the base cache's post-global display-linear transmission grid
     with `airlight` scaled by the layer's exposure gain and guided by pre-layer `ref_luma`
     (section 23.4).
   - **Tone (`highlights`, `shadows`, `whites`, `blacks`):** global luminance table (`okp__tone_build`)
     on the current underlying Rec.2020 luminance.
   - **Curve (`contrast`, `curve.rgb`):** `okp__curve_build_raw` with `OKP_LOOK_LINEAR` (look stays
     global), or hue-preserving `clamp01` when neutral.
   - **Presence (`texture`, `clarity`):** shares the base cache's post-global texture band-pass
     and clarity guided-filter grids with pre-layer `ref_luma` (zero per-layer grid copies,
     section 23.4).
   - **Channel curves (`curve.r/g/b`):** in sRGB primaries, matching global stage 10.
   - **Colour (`hsl`, `vibrance`, `saturation`):** in Oklab, matching global stage 11.
3. Blend strictly where `mask > 0`: `cur + mask * (adj - cur)` (exact copy when `mask >= 1`).

`okp_histogram` and `okp_export` (both its axis-aligned `okp__render_rows` fast path and its
affine `okp_render` path) share the same `okp__plan` and `okp__layers_apply_row`, so unsharpened
16-bit exports match `okp_render` sample for sample. Metal/CUDA GPU export acceleration only
offloads stage 5 (base lens warp) and stays independent and compatible with brush layers.

**Known trade-offs:** because layers run after global stage 10 (`curve`/`clamp01`) so that
overlapping layers compose strictly in stack order over the global look, scene headroom above 1.0
is already rolled off/clamped before local exposure, dehaze or highlights run; local `highlights` /
`shadows` use `okp__tone_build`'s luminance curve rather than the pre-global `tone_grid` guided
filter; and local `texture` / `clarity` / `dehaze` share the base's post-global spatial grids
anchored by pre-layer `ref_luma` rather than rebuilding per-layer pyramids.

## 23. Presence: Texture, Clarity and Dehaze (`core/src/pipeline/presence.c`)

Three distinct, signed spatial controls (`texture`, `clarity`, `dehaze` in `-100..100`, `0` neutral;
wire contract in `core/include/okphoto.h` and `docs/PARAMS.md`; signal and integration tests in
`core/tests/test_presence.c`). Implemented from scratch in C11 without copying code or claiming
to reproduce any proprietary algorithm.

### 23.1 Research notes and references

- **Texture (medium-frequency luminance band-pass):** Adobe ACR's Max Wendt describes Texture as
  boosting or smoothing medium-frequency surface detail while leaving finest pixel-level detail
  and noise, coarse shapes/edges, global tonality and colour untouched
  ([From the ACR Team: Introducing the Texture Control](https://blog.adobe.com/en/publish/2019/05/14/from-the-acr-team-introducing-the-texture-control)).
- **Clarity vs Texture vs Dehaze (behavioural separation):** Clarity targets broader midtone
  local contrast without haloing hard edges, whereas Texture targets finer surface micro-texture
  and Dehaze targets atmospheric veil and depth
  ([Lightroom Classic tone & colour](https://helpx.adobe.com/lightroom-classic/desktop/process-and-develop-photos/image-tone-color.html);
  [Julieanne Kost on Texture, Clarity and Dehaze](https://jkost.com/blog/2024/08/enhancing-texture-clarity-and-dehaze-in-lightroom-classic.html)).
- **Atmospheric scattering & dark channel prior:** physical haze model
  `I(x) = J(x) * t(x) + A * (1 - t(x))` with neighborhood minimum dark channel and neutral
  airlight estimation (K. He, J. Sun, X. Tang, *Single Image Haze Removal Using Dark Channel
  Prior*, IEEE TPAMI 33(12), 2011,
  [pami10dehaze.pdf](https://people.csail.mit.edu/kaiming/publications/pami10dehaze.pdf)).
- **Edge-preserving guided filtering:** linear O(N) edge-aware local linear model `q = A * I + B`
  whose coefficients upsample cleanly without halos (K. He, J. Sun, X. Tang, *Guided Image
  Filtering*, IEEE TPAMI 35(6), 2013,
  [pami12guidedfilter.pdf](https://people.csail.mit.edu/kaiming/publications/pami12guidedfilter.pdf)).

### 23.2 Stage placement, shared uncropped grids and geometry

- **Zero-overhead neutral fast path:** when `dehaze == 0` (including `-0.0f`), `OKP__ST_DEHAZE` is
  not set; when `texture == 0 && clarity == 0`, `OKP__ST_PRESENCE` is not set. When all three
  are zero globally and on every active layer, `okp_base.presence_cache` is never allocated and
  output is bit-identical to the pre-presence pipeline.
- **Stage order:**
  - **Dehaze (`OKP__ST_DEHAZE`)** runs in **scene-linear Rec.2020** immediately after stage 7+8
    (`matrix`, white balance + exposure) and before stage 9 (`tone_local` / `tone`). Physical
    atmospheric scattering is additive in linear scene light after white balance.
  - **Texture & Clarity (`OKP__ST_PRESENCE`)** run in **display-linear Rec.2020** `[0, 1]`
    immediately after stage 10 (`curve` / `clamp01`) and before channel curves and stage 11
    (`colour`). Evaluating on display-referred luminance aligns midtone/highlight protection with
    the active look and tone curve and guarantees flat fields remain exact zero under any
    combination of upstream sliders.
- **Shared uncropped base cache (`okp_base.presence_cache`):** owned by
  `src = okp__base_overview(base)` (the base itself for preview scales, `base->camera_overview`
  for scale-1 camera JPEGs, or the scale-8 overview `tiles->proxy` for scale-1 tiled RAW bases)
  and freed in `okp_base_free`.
  - **Coarse grid (`<= 256` cells along long edge, `OKP__PRESENCE_COARSE`):** area-downsampled
    linear RGB directly from the canonical `src->px` overview (never chained from `fine_rgb`, so
    identical settings produce byte-identical output regardless of control activation order),
    shared by Dehaze and Clarity.
  - **Fine grid (`<= 1024` cells along long edge, `OKP__PRESENCE_FINE`):** area-downsampled from
    `src->px` for Texture's prefilter and medium surround (256 is too coarse for medium surface
    texture). When `src` already has long edge `<= 1024` (including scale-8 overviews of <= 50 MP
    RAW files), the fine grid reads `src->px` directly with zero extra RGB storage.
  - **Cache invalidation keys & cancellation:** global Dehaze caches `(A_t, B_t)` and neutral
    airlight keyed only on `matrix[3][3]`; Clarity, Texture and layer Dehaze transform their grids
    row by row through the exact upstream scalar kernels (`matrix -> dehaze -> tone_local -> tone
    -> curve/clamp01`) and cache keyed on `matrix[3][3]` + `dehaze` + tone/look/contrast/RGB
    curve. Dragging `texture`, `clarity`, `dehaze`, colour/HSL, or geometry sliders never
    reallocates or rebuilds unrelated grids. Grid downsampling, upstream grid transforms,
    dark-channel minimum filtering and guided-filter passes check `okp_cancel` cooperatively (both
    between worker-pool pieces and within loops) and return `OKP_E_CANCELLED` without publishing
    partial or stale cache entries.
- **Geometry, seams and black borders:** all filter radii are fixed fractions of the uncropped
  grid long edge (never output pixels). Per-row kernels sample cached fields via `okp__grid_pos`
  using the sampler's affine base map, matching `tone_local.c`. Previews, zoomed sub-views,
  scale-1 tiles, crops, 90/180/270 rotations, flips and export strips read the exact same
  uncropped spatial field without seams. `okp__row_in_base` clips the affine row span to base
  image bounds `[0, base->width] x [0, base->height]` so pixels outside a straightened frame
  (`crop.angle != 0`) stay strictly `(0, 0, 0)` even under negative Dehaze.

### 23.3 Signal processing

All perceptual lightness transforms use the Rec.2020 luminance weights `OKP__LUMA_R/G/B` and the
sRGB OETF/EOTF lookup tables (`4096` entries), keeping neutral pixels (`R == G == B`) bit-exact
neutral with zero colour tint.

- **Dehaze:**
  1. Per-cell dark channel `min(R, G, B)` on the coarse grid (clamped to `[0, 4]` with NaN/Inf
     sanitization), eroded by an exact O(N) separable monotonic-deque 2D sliding minimum
     (`r_patch ~ 1.2%` of long edge).
  2. Robust neutral scalar airlight `A`: brightest quarter of capped luminance among the top 1%
     dark-channel cells (falling back to the 98th percentile luminance when dark channel is near
     zero), clamped to `[0.15, 1.0]` for positive Dehaze and `[0.78, 0.92]` (`A_veil`) for
     negative Dehaze. Scalar `A` ensures strictly zero chromatic tint.
  3. Estimate local depth from 35% wide minimum and 65% 3×3 minimum. Divide by `A` and
     clamp to get `nd`. Use `nd² / (nd + knee)` with the knee falling smoothly from `0.15`
     to `0.015` over `nd = 0.12…0.32`. Where minima approach zero, retain a fraction of
     the differences between the cell and the two patch scales. A dark branch no longer
     erases the depth of the whole patch. Subtract `0.94` times the bounded estimate from
     unity to get raw transmission.
  4. Guided refinement on perceptual lightness (radius ~3.9%, `eps = 0.002`) produces
     bilinearly sampled coefficients for `t_est = clamp(A_t * P + B_t, 0.10, 1.0)`.
  5. **Positive** uses bounded inverse scattering: `t_eff = max(1 - amount(s) * (1 - t_est),
     0.22)`. Above `A`, limit the inverse boost by the airlight shoulder and remaining display
     headroom. A smooth p=8 minimum limits the subtracted veil to the weakest linear sRGB
     channel times `1 - floor * t_eff`. The floor rises from 10% to 50% near black to guard
     against quantisation. Nonpositive minima bypass removal; black stays black.
  6. **Negative** adds neutral airlight `A_veil` by forward scattering. Optical depth is
     `0.56 * |s| * (0.7 + 0.3 * |s|) * (0.20 + 0.80 * h_norm)`. Use the exponential LUT
     and protect highlights above `A_veil`. This keeps the maximum veil strong while
     easing smaller negative edits.
- **Signed response:** for Texture, Clarity and positive Dehaze, the normalised slider `s`
  maps to `amount(s) = s * (1 + 0.9 * |s| * (1 - |s|))`. This preserves the slope at zero
  and endpoints while lifting half travel to 61.25% of the full amount.
- **Edge and noise protection:** both self-guided filters compare the squared net change across
  a window (mean centred gradient times window width, squared magnitude) with its lightness
  variance plus `0.0001`. Gradients cancel on repeating detail but reinforce across a step.
  As this ratio rises from 2.1 to 3.7, smoothly move the filter toward identity. Also taper
  to identity in nearly flat windows. Apply these weights **once**, before averaging the
  guided coefficients, not again to the filtered residual. All scratch planes are part of
  the grid builder's allocation; no new per-row storage or strength-dependent cache key.
- **Clarity:** coarse self-guided surround (radius 12 at 256 cells, `eps = 0.032`). Fold
  78% grid-evaluated and 22% pixel-guided residual into the same two coefficients before
  interpolation. This favours broad forms over grain. Divide the residual by `1 + 2.8 * |d|`,
  taper with `ss(0.035, 0.29, base_p) * (1 - ss(0.69, 0.96, base_p))`, and use positive
  gain 1.95 or negative magnitude 0.86 times the signed amount.
- **Texture:** prefilter perceptual lightness with `[1 2 1]/4` in both axes to reject
  pixel alternation. Subtract its self-guided surround (radius 8 at 1024 cells, minimum 3
  for small overviews, `eps = 0.028`). Apply `d * d² / (d² + 0.0045²)` and softly limit
  the band toward ±0.13. Use gains 2.45 / 1.02 and the endpoint taper `ss(0.02, 0.12, P) *
  (1 - ss(0.88, 0.99, P))`. With both controls negative, reduce Texture removal by the
  fraction already removed by Clarity to avoid reversing contrast.
- **Luminance-only application:** softly limit the combined lightness delta to the available
  distance to black or white. Convert back with the EOTF and apply one common RGB gain,
  bounded to `[0.1, 4]` and rolled off near the first display channel to clip. The sRGB
  extrema are evaluated as differences from green so neutrals remain neutral.

### 23.4 Brush layers, export, measured behaviour and trade-offs

- **Brush layers:** `layers.c` compiles `OKP__ST_DEHAZE` and `OKP__ST_PRESENCE` into each active
  layer using the exact same `okp_base.presence_cache` (zero per-layer grid copies). Layer Dehaze
  caches one post-global display-linear transmission grid on `presence_cache` and scales its
  airlight by the layer's exposure gain `2^exposure`. Whenever any active layer uses `clarity` or
  `dehaze`, `okp__layers_apply_row` records the pre-layer display-linear luminance `ref_luma`
  once per row so stacked layers (e.g. local exposure followed by local clarity) do not create
  flat-field drift or brush-edge halos.
- **Export & SIMD:** `okp_export` (axis-aligned streaming strips and affine `okp_render` path)
  shares the same plan and kernels; Metal/CUDA GPU acceleration only runs on stage 5 (base lens
  warp), so CPU and GPU exports are byte-identical. `okp__k_dehaze` and `okp__k_presence` are
  shared scalar kernels across the scalar, AVX2 and NEON dispatch tables, guaranteeing 0-ULP
  scalar/SIMD agreement and deterministic 1- vs N-thread output.
- **Native checks (`core/tests/test_presence.c`):** Texture RMS ratios at +100 / −100 were
  2.838 / 0.226 on 10-pixel detail, 1.000 / 1.000 on a two-pixel checker and 1.001 / 0.999
  on an 80-pixel wave. Clarity gave 2.654 / 0.262 on a 72-pixel wave. The suite also checks
  quantised mixed-contrast output at −100, −50, +10, +50 and +100, a noisy slanted edge,
  clean 0.5–6 stop steps, split atmospheric depth, layer geometry and export parity.
- **Photograph check:** mean absolute 8-bit RGB change from neutral, equally weighted across
  alpine lake, misty peaks and valley haze (linear look, 1200-pixel Fit / 400×400 native crops).
  These measure visibility, not a quality score. The subjects are landscapes, not portraits.

  | Control and view | −100 | −50 | +10 | +50 | +100 |
  |---|---:|---:|---:|---:|---:|
  | Texture Fit | 2.35 | 1.44 | 0.61 | 3.33 | 5.23 |
  | Texture 1:1 | 3.50 | 2.15 | 0.91 | 5.03 | 7.90 |
  | Clarity Fit | 2.86 | 1.75 | 0.69 | 3.81 | 6.00 |
  | Clarity 1:1 | 5.17 | 3.17 | 1.27 | 6.78 | 10.42 |
  | Dehaze Fit | 28.93 | 15.60 | 1.20 | 8.51 | 16.97 |
  | Dehaze 1:1 | 39.02 | 21.25 | 0.65 | 3.72 | 6.18 |

  At ±50 and ±100, the largest increases over neutral in pixels with **any** channel at
  0 / 255 were 0.326 / 0.0053 percentage points at Fit and 0.043 / 0.0038 points at 1:1.
- **Assumptions and trade-offs:**
  - `tone_local.c`'s luminance grid (`okp_base.tone_grid`) remains keyed solely on `matrix`
    weights rather than being invalidated by `dehaze`; this keeps `tone_local.c` untouched and
    zero-cost when `dehaze == 0`, with the minor trade-off that local highlights/shadows use
    pre-dehaze coarse guide coefficients when combined with heavy Dehaze.
  - Single-image dark-channel airlight estimation works best when at least a small patch of sky
    or dense horizon haze is visible; on sky-less hazy crops, `A` anchors to the brightest
    hazy patch (still selectively clearing haze with less
    absolute mean darkening than when sky is present).
  - Texture's fine grid caps at `1024` long edge (so scale-8 RAW overviews and preview scales
    share the same spatial band without full-res pyramids); very fine sub-pixel/1-px grain at
    47 MP 1:1 is intentionally outside Texture's passband.
  - `okp__k_dehaze` and `okp__k_presence` are currently scalar C across ISAs (chosen for
    exact scalar/SIMD bit-identity and low code complexity); warm 2048 × 1366 renders run at
    about `6–10 ms` per single control on the tested 10-thread Mac and can be SIMD-vectorised later if single-threaded 4K interactive
    budgets tighten.
