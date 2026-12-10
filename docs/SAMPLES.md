# OKPhotos sample set and golden files (contract)

Status: **contract**, written by WP-00 after WP-S0 landed. Change it only in a commit whose
subject starts with `contract:`.

Readers: every work package that tests against real camera files (A1, A2, A3, A4, A7, A8b, B5).

Real RAW files are never committed (PLAN.md 10 and 10.1). Tests that need them read a **local
sample set** outside the repository, described by a manifest. This page says where the set is,
what the manifest looks like, how a test uses it, where golden files go and how they are compared.

## 1. Where the set is

`OKPHOTOS_SAMPLES` names the directory; the Makefile's default is `~/data/okphotos-samples`.

```
$OKPHOTOS_SAMPLES/
  manifest.json                     the sample list (section 2)
  extra/                            optional: RAW files checked against LibRaw only (section 4)
  set/<group>/<id>.<EXT>            samples picked by tools/corpus
  probe/<body>/<name>               twelve files from the first inventory
  <sample>.libraw.json              LibRaw oracle output beside every non-empty RAW
  golden/<sample id>/<name>         golden images written by tests (section 5)
  census/                           header census of the drive (private; tools/corpus only)
```

The set is built and checked by `tools/corpus` (WP-S0; `tools/corpus/README.md`): `make
corpus-pick` copies it from the read-only drive, `make corpus-verify` checks it. After WP-S0 it
holds 63 files, 2.7 GB: 58 RAW (16 intact Q2, 13 A7C II, 15 RX100 VII, 5 A7 IV, 7 truncated Q2
files, 2 zero-length files), 3 JPEG halves of RAW+JPEG pairs and 2 TIFF scans.

**Privacy.** The samples are the owner's photos. Nothing derived from them goes into git, into a
fixture under `testdata/`, into a log that is committed, or to an outside service: no pixels, no
thumbnails, no original file or folder names, no GPS data, no manifest. Sample **ids** describe why
a file was picked (`q2-iso3200`, `rx100m7-f72mm`, `a7c2-over`, `q2-truncated-3`, `pair-q2`) and
may appear in test names and output. The manifest field `source` (the path on the drive) must
never be printed.

## 2. Manifest: `okphotos-samples/1`

There is one manifest format. WP-S0 defined it and `tools/corpus/manifest` implements it; WP-00
adopts it unchanged instead of defining a second one. `tools/corpus/README.md` ("Manifest
format") is the field-by-field reference. In short:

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
      "header": {"…": "census record of the local copy"}
    }
  ]
}
```

| Field | Values |
|---|---|
| `id` | the file stem. Unique among files of one `kind`; the two halves of a RAW+JPEG pair share it (`pair-q2.DNG` and `pair-q2.JPG`) |
| `file` | path relative to the manifest, `/`-separated; always unique |
| `size`, `sha256` | of the file bytes |
| `kind` | `raw`, `jpeg`, `tiff` |
| `body` | `q2`, `a7c2`, `rx100m7`, `a7m4` (RAW only) |
| `roles` | `iso-spread`, `focal-spread`, `overexposed`, `crop-mode`, `sony-lens-params`, `truncated`, `zero-length`, `raw+jpeg`, `tiff-scan`, `probe` |
| `damaged` | `""`, `empty` or `truncated` |
| `pair` | the `file` of the other half of a RAW+JPEG pair |
| `oracle` | the LibRaw oracle JSON beside the file; present for every non-empty RAW |
| `cfa_sha256`, `cfa_active_sha256` | copied from the oracle file; empty when LibRaw cannot unpack the file |
| `libraw_decodes` | LibRaw opened and unpacked the file |

Readers ignore unknown fields. A change of meaning bumps the format to `okphotos-samples/2` in
`tools/corpus/manifest` and here, in one `contract:` commit.

**The oracle** (`okcorpus-oracle/1`, beside each RAW) records what LibRaw 0.22 reports for the
file: sizes and margins, CFA layout, black and white levels, as-shot white balance, colour
matrices, DNG colour data and opcode-list sizes, and the SHA-256 of the unpacked CFA. The exact
bytes that are hashed (`sha256_full`: uint16 little-endian, row-major, the whole stored raw image)
are specified in `tools/corpus/README.md`, "Oracle output and the CFA hash contract". That hash is
the acceptance test of WP-A2: the in-tree decoder's CFA must hash to the same value. LibRaw is a
development-time oracle only; nothing in OKPhotos links it.

## 3. Using the set in a test

Tests that need samples are **Go tests named `TestSamples*`**, in any package of the module. They
drive the C core through `okphotoctl` (`OKPHOTOS_CTL`) or through `internal/imaging`, and they
start with `samples.Open`:

```go
func TestSamplesDecodeMatchesOracle(t *testing.T) {
    set := samples.Open(t) // skips without a set; fails in strict mode
    for _, s := range set.Select(samples.Kind("raw"), samples.Decodable()) {
        t.Run(s.ID, func(t *testing.T) {
            // run: okphotoctl … s.Path …; compare with s.CFASHA256
        })
    }
}
```

`internal/samples` provides:

| Call | Result |
|---|---|
| `samples.Open(t)` | the set named by `OKPHOTOS_SAMPLES`; `t.Skip` when the variable is unset or the directory has no `manifest.json`; `t.Fatal` instead when `OKPHOTOS_SAMPLES_STRICT=1`, and always for a manifest that exists but cannot be read |
| `set.Select(filters…)` | samples in manifest order that pass every filter: `Kind`, `Body`, `Role`, `Intact`, `Damaged`, `Decodable` |
| `Sample.Path` | absolute path of the file; the embedded manifest fields (`ID`, `SHA256`, `CFASHA256`, `Damaged`, …) |
| `set.OracleJSON(s)` | the oracle JSON of a RAW sample |
| `set.GoldenPath(id, name)` | where a golden file for a sample lives (section 5) |

How the targets treat these tests:

| Command | `OKPHOTOS_SAMPLES` | Effect |
|---|---|---|
| `make test` | not set | every `TestSamples*` test skips; the quick baseline never needs the set |
| `make test-samples` | the default or the caller's value | runs `go test -run '^TestSamples' ./...`. With no `manifest.json` there, prints `SKIPPED` and succeeds |
| `make test-samples STRICT=1` | same | a missing set is a failure; `samples.Open` fails instead of skipping |

`internal/samples.TestSamplesManifest` is the first sample test: every file of the manifest
exists with the recorded size and SHA-256, every intact RAW has its oracle output, files are
listed once, and each of the four bodies has at least one decodable RAW. It reads the whole set
once (a few seconds).

A sample test must not need the drive. Gates read the local set only (PLAN 10.1 rule 4); the one
exception is `make test-import-drive`.

## 4. Expected values that are not images

- **CFA bit-exactness (A2)**: compare with `cfa_sha256` from the manifest (or the oracle file).
- **Files outside the manifest (A2b)**: RAW files put into `$OKPHOTOS_SAMPLES/extra/`, or named
  in `OKPHOTOS_CFA_FILES` (a path list), are decoded by the core and by LibRaw at test time
  (`core/tests/cfacheck`, `TestSamplesCFAFiles`; the oracle binary comes from
  `make corpus-tools` or `OKPHOTOS_ORACLE`) and the two CFAs must be identical. This is how a
  file in a format the drive does not have (lossless JPEG DNG, Sony lossless or uncompressed
  ARW) is checked when the owner has one. The test names files by position only.
- **Metadata (A1)**: compare `okphotoctl meta` with the oracle JSON field by field (sizes, CFA
  pattern, levels, ISO, shutter, aperture, focal length, model). Where the two disagree on
  purpose, the test says why. There are no separate "expected metadata" files to maintain.
- **Truncated and empty files (A1, B5)**: `damaged` in the manifest is the expectation; none of
  them may crash the parser.
- **Profiles (A3)**: matrices and levels in the oracle JSON are the provenance for the profile
  files.

## 5. Golden images

A golden image is a reference render of one sample for one test case.

- **Location**: `$OKPHOTOS_SAMPLES/golden/<sample id>/<name>`, obtained with
  `set.GoldenPath(id, name)`. (Only RAW samples are rendered, so the id shared by the two halves
  of a pair is not ambiguous here.) Golden files of real photos are private and stay there. Golden
  files of the **synthetic chart** contain nothing private and may be committed under
  `testdata/golden/`.
- **Format**: PNG for 8-bit output, 16-bit PNG or PPM for 16-bit output, raw buffers for CFA
  dumps. `<name>` names the case and the settings: `default-s4.png`, `exposure+1-s4.png`.
- **Comparing**: `internal/golden` in Go tests (`golden.CompareRGBA8`, `golden.CompareFiles`), or
  `build/goldendiff` (`OKPHOTOS_GOLDENDIFF`) from scripts. Both report exact equality, the largest
  and mean channel difference, PSNR and CIEDE2000 statistics, and check them against a tolerance.
  Formats, flags and exit codes are in `tools/goldendiff/README.md`.
- **Tolerances** are chosen per test and written in the test, not in a side file. Guidance:

  | Comparison | Tolerance |
  |---|---|
  | decoder output, CFA dumps, anything integer | exact |
  | scalar reference against itself on the same build | exact |
  | SIMD against scalar, 8-bit output | `MaxAbs: 1` |
  | the same render across compilers or CPUs | `MaxAbs: 2`, `MeanDE: 0.2` |
  | render against the camera's embedded JPEG (colour sanity, WP-A3/A4) | `MeanDE` in the single digits; state the number and why |
  | JPEG encoder round trip (A8a) | `MinPSNR` per quality level |

  One 8-bit step in one channel of a dark grey is already about ΔE 1, so ΔE limits below 1 are
  only meaningful for means.
- **Updating**: run the test with `OKPHOTOS_UPDATE_GOLDEN=1`; `internal/golden` then writes the
  golden file instead of comparing. Review the new image before trusting it. A missing golden file
  fails the test (it does not silently create one) unless that variable is set.
- **Golden images in use.** `core/tests/basecheck` (WP-A4) keeps two per intact RAW sample:
  `default-s8.png`, the whole picture developed with default params from the scale-8 base, and
  `default-s1-centre.png`, a 512 × 512 window of the scale-1 base at the centre. Create or
  refresh them with `OKPHOTOS_UPDATE_GOLDEN=1 make test-samples`, then look at them
  (`$OKPHOTOS_SAMPLES/golden/*/default-s8.png` in an image viewer; `build/goldendiff --diff-out FILE.png`
  against a copy made before the change shows what moved) before trusting them.

## 6. Decisions

1. **One manifest format.** WP-00 was asked to define a sample manifest; WP-S0 had already
   shipped `okphotos-samples/1` with a reader and a verifier, so that format is the contract and
   `internal/samples` is a thin test helper over `tools/corpus/manifest`.
2. **Sample tests are Go tests selected by name** (`TestSamples*`), so new ones need no Makefile
   change, and they are skipped by `make test` because that target leaves `OKPHOTOS_SAMPLES` unset.
3. **Golden files of real photos live beside the samples**, not in git.
4. **Expected metadata is the oracle JSON**, not a second set of hand-written files.
