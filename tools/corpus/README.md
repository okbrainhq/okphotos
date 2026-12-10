# tools/corpus: sample corpus (WP-S0)

Reads the owner's sample drive **read-only**, takes a header census of it, picks
a local sample set, and records LibRaw oracle output for every RAW sample.
The rules of PLAN.md 10.1 apply to everything here:

- The drive is only read. Every command that touches it (`mountcheck`, `scan`,
  `pick`) first checks the mount table and **refuses to run unless the drive's
  mount carries `ro`** (and every mount nested below it is `ro` too). A path that
  is not its own mount (for example an empty mount point on `/`) is refused. The
  check is repeated every 200 files during a scan and before every copy.
- Census data, the manifest and the samples name private files. They live in
  `OKPHOTOS_SAMPLES` (default `~/data/okphotos-samples`), never in git. The tool
  refuses to write its output inside a git work tree or on the drive.
- `Lightroom/` at the top of the drive is skipped, and so are file-system
  metadata folders (`.Spotlight-V100`, `.fseventsd`, …). GPS IFDs are never read.
- Only aggregate counts (`okcorpus summary`, `REPORT.md`) may be quoted.

## Running it

From the repository root (the root Makefile `-include`s this fragment; until
then use `make -f tools/corpus/corpus.mk <target>`):

| Target | Needs the drive | What it does |
|---|---|---|
| `corpus-test` | no | Go unit tests (fake mount tables, synthetic TIFFs, picker, manifest) and the SHA-256 vectors of the oracle |
| `corpus-tools` | no | builds `okcorpus` and `okcorpus-oracle` into `tools/corpus/.build/` |
| `corpus-mountcheck` | yes | prints the drive's mount line; fails unless it is `ro` |
| `corpus-scan` | yes | header census → `$OKPHOTOS_SAMPLES/census/census.jsonl` and `summary.json` (about 30 s for 15,000 files) |
| `corpus-summary` | no | prints the aggregate summary of the census |
| `corpus-pick` | yes | chooses the set, copies it to `$OKPHOTOS_SAMPLES/set/`, runs the oracle, writes `manifest.json` |
| `corpus-oracle` | no | re-runs the oracle for every RAW sample and refreshes the manifest |
| `corpus-verify` | no | checks every sample against the manifest (size, SHA-256, oracle files). `CORPUS_VERIFY_ORACLE=1` also re-runs LibRaw and compares the CFA hashes |

Variables: `OKPHOTOS_SAMPLES`, `OKPHOTOS_DRIVE` (default `/mnt/Arunoda002`),
`CORPUS_GO`, `CORPUS_CC`.

Requirements: Go 1.22+ (standard library only), a C11 compiler, `pkg-config`
and LibRaw 0.22 for the oracle. LibRaw is a development-time oracle only
(PLAN.md 4); nothing in okphotos links it.

The Go packages are `okphotos/tools/corpus/...`. `go.sh` runs the go tool in
module mode once the root `go.mod` exists, and in GOPATH mode through a
throwaway GOPATH before that, so the same import paths work either way.

`okcorpus dump FILE` prints the IFD structure of one TIFF/DNG/ARW (tags, types,
counts, numeric values; dates, serial numbers and other free text are shown by
length only).

## Layout of `OKPHOTOS_SAMPLES`

```
manifest.json                     the sample list (format below)
census/census.jsonl               one census record per file of the drive (private)
census/summary.json               aggregate counts
probe/<body>/<name>               the 12 files copied during the inventory (untouched)
set/<group>/<id>.<EXT>            samples picked by WP-S0
<sample>.libraw.json              LibRaw oracle output beside every non-empty RAW
```

`<group>` is a body key (`q2`, `a7c2`, `rx100m7`, `a7m4`), `damaged`, `pairs` or
`tiff`. Sample ids describe why a file was picked (`q2-iso3200`,
`rx100m7-f72mm`, `a7c2-over`, `q2-truncated-3`, `empty-dng`, `pair-q2`, …), never
the original name. The two halves of a RAW+JPEG pair share a stem
(`pair-q2.DNG` + `pair-q2.JPG`), so the stacking rule of PLAN.md 7.1 applies to
them. File extensions keep the case they had on the drive.

## Manifest format (`okphotos-samples/1`)

```json
{
  "format": "okphotos-samples/1",
  "created": "2026-12-10T12:00:00Z",
  "generator": "okcorpus pick",
  "oracle": {"tool": "okcorpus-oracle/1", "libraw_version": "0.22.3-Release"},
  "samples": [
    {
      "id": "q2-iso3200",
      "file": "set/q2/q2-iso3200.DNG",
      "size": 85000000,
      "sha256": "<hex of the file>",
      "kind": "raw",
      "body": "q2",
      "model": "LEICA Q2",
      "roles": ["iso-spread"],
      "damaged": "",
      "pair": "",
      "oracle": "set/q2/q2-iso3200.DNG.libraw.json",
      "cfa_sha256": "<hex>",
      "cfa_active_sha256": "<hex>",
      "libraw_decodes": true,
      "source": "<path on the drive; private>",
      "header": { "...": "census record of the local copy" }
    }
  ]
}
```

| Field | Meaning |
|---|---|
| `id` | unique sample id; also the file stem |
| `file` | path relative to the manifest, `/`-separated |
| `size`, `sha256` | of the file bytes |
| `kind` | `raw`, `jpeg` or `tiff` |
| `body` | `q2`, `a7c2`, `rx100m7`, `a7m4`; RAW files only |
| `model` | TIFF Model tag (TIFF scans carry the scanning camera's model) |
| `roles` | why it was picked: `iso-spread`, `focal-spread`, `overexposed`, `crop-mode`, `sony-lens-params`, `truncated`, `zero-length`, `raw+jpeg`, `tiff-scan`, `probe` |
| `damaged` | `""`, `empty` (zero length) or `truncated` (strip or tile data past end of file) |
| `pair` | for a RAW+JPEG pair, the `file` of the other half |
| `oracle` | the oracle JSON beside the file (every non-empty RAW, damaged ones included) |
| `cfa_sha256`, `cfa_active_sha256` | copied from the oracle file; empty when LibRaw cannot unpack the file |
| `libraw_decodes` | LibRaw opened and unpacked the file |
| `source` | path on the drive, for tracing; empty for `probe/` files picked before WP-S0 |
| `header` | the census record of the local copy (see `census.Record`) |

Readers should ignore unknown fields. A future WP-00 manifest may replace this
one; the two are reconciled after both merge.

## Oracle output and the CFA hash contract

`okcorpus-oracle FILE` prints one JSON object (`"format": "okcorpus-oracle/1"`):
LibRaw version and options, `open_status`/`unpack_status` (LibRaw error codes,
0 = success), the decoder name, make/model, sizes (`raw_width`, `raw_height`,
`width`, `height`, `top_margin`, `left_margin`, `raw_inset_crops`), CFA layout
(`filters`, `cdesc`, `cfa_active`, `cfa_raw`), levels (`black`, `cblack`,
`maximum`, `linear_max`), as-shot WB (`cam_mul`), `pre_mul`, `cam_xyz`,
`rgb_cam`, DNG colour data (`dng_color_matrix_N`, `dng_forward_matrix_N`,
`dng_calibration_N`, `dng_illuminant_N`, `dng_as_shot_neutral`,
`dng_baseline_exposure`, opcode list sizes), ISO, shutter, aperture, focal
length, lens strings, and `cfa`:

```json
"cfa": {"layout": "uint16le row-major raw_height x raw_width, no padding",
        "width": 8424, "height": 5632, "bytes": 94887936,
        "sha256_full": "<hex>",
        "active": {"top": 0, "left": 0, "width": 8392, "height": 5632},
        "sha256_active": "<hex>",
        "min": <n>, "max": <n>, "sum": <n>,
        "clip_threshold": 16383, "clipped_active": <n>, "clipped_fraction": <f>}
```

**How `sha256_full` is computed**, so an in-tree decoder can reproduce it
bit-exactly (WP-A2 acceptance test):

1. The buffer is LibRaw's `imgdata.rawdata.raw_image` right after
   `libraw_unpack()`, with default options (`rawparams.options` = 2,
   `use_rawspeed` = 0, `use_dngsdk` = 0). Nothing is subtracted, scaled,
   demosaiced, cropped or rotated, and no DNG opcode list is applied.
2. Dimensions: `sizes.raw_width` × `sizes.raw_height` photosites: the whole
   stored raw image, including masked columns (Q2: 8424 × 5632; A7C II and A7 IV:
   7040 × 4688; RX100 VII: 5504 × 3672).
3. One unsigned 16-bit value per photosite, rows top to bottom, columns left to
   right. Row padding (`raw_pitch` beyond `2 × raw_width`) is skipped.
4. Each value is written **little-endian** (low byte first) and the resulting
   `2 × raw_width × raw_height` bytes are hashed with SHA-256.
5. Values are what LibRaw stores: for packed 14-bit DNG the stored samples
   (through the identity linearisation curve; the Q2 has no
   LinearizationTable); for Sony ARW2 the decoded values after the Sony
   tone-curve expansion (tag 0x7010), so they are on a 14-bit scale even on the
   RX100 VII, whose BitsPerSample tag says 12, and can exceed the white level.

`sha256_active` hashes the window rows `top_margin … top_margin+height−1`,
columns `left_margin … left_margin+width−1` with the same serialisation. For
these four bodies both margins are 0, so the window is the left `width` columns.
`clipped_fraction` counts active photosites ≥ `clip_threshold` (the lower of
`maximum` and `linear_max[0]`).

`okcorpus-oracle --dump-cfa OUT FILE` also writes the hashed bytes to `OUT`;
`sha256sum OUT` equals `sha256_full`.

Truncated files: LibRaw opens them but `libraw_unpack` fails
(`unpack_status` −100009, I/O error; `data_errors` ≥ 1) and `cfa` is `null`.
The in-tree decoder is expected to report them as damaged, not to match a hash.
LibRaw's data-error callback is replaced so no file name reaches stderr.

## Sample-picking rules (`pick.DefaultPlan`)

Deterministic for a given census. Per body: an ISO spread (the lowest, highest
and evenly spaced distinct ISO values: Q2 7, A7C II 6, RX100 VII 5, A7 IV 3), a
focal spread for the RX100 VII (5), the most clipped thumbnails as overexposed
frames (Q2 2, A7C II 2, RX100 VII 2, A7 IV 1; one per shoot folder, threshold 5 %
of thumbnail pixels ≥ 250), A7C II files with usable Sony lens parameters (2),
the Q2 file(s) with a recorded crop mode (1). Then every truncated RAW, two
zero-length RAWs (one `.DNG`, one `.ARW`), three RAW+JPEG pairs and the two
smallest TIFF scans from different folders. Candidates for one value prefer a
shoot folder with fewer picks; ties break on a hash of the path. Files with the
same bytes as a `probe/` file are not copied again; the probe entry takes their
roles.
