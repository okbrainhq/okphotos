# profiles/

Camera profiles (WP-A3, `PLAN.md` 7.2, `docs/PIPELINE.md` section 2): one JSON file per camera,
compiled into `libokphoto` by a generator.

```
profiles/<id>.json                  the profiles; written by tools/profile-dump, never by hand
profiles/gen/profilegen.c           the generator (plain C11, uses the core's JSON reader)
profiles/profiles.mk                build rules, included by core/core.mk
core/src/profile/profile_table.c    the generated C table (checked in)
core/src/profile/                   lookup and the colour maths (profile.h is the internal API)
tools/profile-dump/                 the LibRaw-based tool that writes a profile from a sample
```

| id | Camera | Model string matched | Matrices | Source sample |
|---|---|---|---|---|
| `leica_q2` | Leica Q2 | `LEICA Q2` | the file's DNG tags; fallback ColorMatrix1/2 for A and D50 | `q2-iso100` |
| `sony_ilce-7cm2` | Sony A7C II | `ILCE-7CM2` | one, D65 | `a7c2-iso100` |
| `sony_ilce-7m4` | Sony A7 IV | `ILCE-7M4` | one, D65 (LibRaw has the same matrix for both A7 bodies) | `a7m4-iso100` |
| `sony_dsc-rx100m7` | Sony RX100 VII | `DSC-RX100M7` | one, D65 | `rx100m7-iso100` |

A file whose model string is in no profile opens, keeps its metadata and embedded preview, and
reports `developable: false`, `reason: "unsupported_camera"`, `profile: null`.

## The rule: no number is typed

Every matrix, level and reference value in a profile comes out of `tools/profile-dump` run on a
file of the local sample set (`OKPHOTOS_SAMPLES`), and is stored next to a **provenance** record
saying which file, which tool, which LibRaw and when. It is enforced three times:

1. `profilegen` refuses a JSON in which any number lies outside an object with a complete
   `provenance` record, so such a profile cannot be built into the library.
2. `core/tests/test_profile.c` (`make test`) checks the same on the checked-in files and
   compares every value of the compiled table with the JSON.
3. `TestSamplesProfileProvenance` (`make test-samples`) finds each profile's source sample by
   its SHA-256 and compares every number with the LibRaw oracle output recorded beside that
   sample by WP-S0, and with every other sample of the same camera. `make profiles-verify`
   (needs LibRaw) additionally dumps each profile again and requires identical bytes.

## Format `okphotos-profile/1`

```json
{
  "format": "okphotos-profile/1",
  "id": "sony_ilce-7cm2",
  "name": "Sony A7C II",
  "models": ["ILCE-7CM2"],
  "color": {
    "prefer_file": false,
    "matrices": [
      {
        "illuminant": 21,
        "color_matrix": [0.746, -0.2365, -0.0588, -0.5687, 1.3442, 0.2474, -0.0624, 0.1156, 0.6584],
        "forward_matrix": null,
        "provenance": {"…": "…"}
      }
    ]
  },
  "levels": {
    "black": [512, 512, 512, 512],
    "white": 16383,
    "linear_max": [15360, 15360, 15360, 15360],
    "provenance": {"…": "…"}
  },
  "look": {
    "baseline_exposure": null,
    "tone_curve": "standard"
  },
  "wb_reference": {
    "points": [{"kelvin": 2500, "mul": [1443, 1024, 3290]}, {"kelvin": 3200, "mul": [1818, 1024, 2424]}],
    "provenance": {"…": "…"}
  }
}
```

Every key is required (use `null` where the table says so); unknown keys are errors.

| Key | Type | Meaning |
|---|---|---|
| `format` | `"okphotos-profile/1"` | A change of meaning bumps the number. |
| `id` | 1–31 characters of `a-z 0-9 _ - .`, not `auto` | The value of the `profile` develop parameter and of `profile` in the metadata JSON. The file is named `<id>.json`. Convention: `<maker>_<model>` in lower case. |
| `name` | printable ASCII, up to 63 characters | For people. |
| `models` | 1–4 strings | EXIF Model strings (TIFF tag 0x0110 as the camera writes it, trimmed) this profile is for. Matching is exact and case-sensitive; a model may appear in one profile only. |
| `color.prefer_file` | boolean | `true` for cameras whose files carry their own calibration (DNG): the file's `ColorMatrix1/2`, `ForwardMatrix1/2`, `CameraCalibration1/2`, `AnalogBalance` and `BaselineExposure` are used when present and usable, and the values here are the fallback. `false`: the profile's values are always used. |
| `color.matrices` | 1 or 2 objects | The calibrations, in the order of the DNG tags (1, then 2). |
| `…illuminant` | integer | EXIF LightSource code of the calibration illuminant (DNG `CalibrationIlluminant`). Interpolation needs codes the core has a chromaticity for: 17 (A), 20 (D55), 21 (D65), 22 (D75), 23 (D50). |
| `…color_matrix` | 9 numbers, row-major | DNG `ColorMatrix`: XYZ → camera RGB for that illuminant. Must be invertible. |
| `…forward_matrix` | 9 numbers or `null` | DNG `ForwardMatrix`: white-balanced camera RGB → XYZ (D50). Used only when every matrix has one. None of the four v1 cameras has one. |
| `levels.black` | 4 numbers | Fallback black level per position of the 2 × 2 CFA at the active area's origin, row-major (the order of `raw.black` in the metadata JSON). Used when the file has no black-level tag. |
| `levels.white` | number | Fallback white (saturation) level. Used when the file has no `WhiteLevel` tag. |
| `levels.linear_max` | 4 numbers (R, G, B, G2) or `null` | LibRaw's `linear_max`: where the sensor response stops being linear. On the Sony bodies it is 15360, below the nominal white level 16383 (16380 on the RX100 VII), and it is in no plain tag of the file, so the profile is its only source. The core hands the pipeline the lowest of the four, capped at the white level. |
| `look.baseline_exposure` | `{"ev": number, "provenance": …}` or `null` | Exposure offset of the base look, in EV (DNG `BaselineExposure`), added to the exposure of stage 8. With `prefer_file` the file's tag wins and this is the fallback. `null`: none (0 EV). |
| `look.tone_curve` | `"standard"`, `"neutral"` or `"linear"` | Which **built-in base curve of the renderer** the look `standard` means for this camera. It is a reference by name to a curve of stage 10 (`docs/PIPELINE.md`, "look curve"), not a curve of its own: there is one curve format in the project, the control points of `docs/PARAMS.md`, and a later `tools/fit-look` step that fits a curve per camera will use that format here. All four profiles say `"standard"`. |
| `wb_reference` | object or `null` | White balances the camera itself recorded: for each colour temperature the camera lists, its multipliers R, G, B (as recorded, not normalised). **Never applied to pictures.** They are test references: `test_profile.c` and the sample tests check that the core's temperature scale puts them near the temperatures the camera names. The Sony bodies list 2500, 3200, 4500, 6000 and 8500 K; the Q2 lists none. These values belong to one camera unit (the source sample's). |
| `provenance` | object, wherever numbers are | See below. Every number of the file must lie inside an object that has one. |

**Provenance record**

| Key | Meaning |
|---|---|
| `sample_sha256` | SHA-256 of the sample file the numbers were read from (64 lower-case hex digits). The sample itself is private and never in git; the hash identifies it in the owner's sample set (`manifest.json`). |
| `sample_id` | Its id in the sample manifest (`q2-iso100`). Optional; ids say why a file was picked and are safe to print. |
| `tool` | `profile-dump/<version>`. |
| `libraw` | `libraw_version()` of the LibRaw the tool was linked with. |
| `source` | The LibRaw field the numbers were read from, in words. |
| `date` | `YYYY-MM-DD` of the dump. |

## Build

`core/core.mk` includes `profiles/profiles.mk`. Every build of the core

1. regenerates `core/src/profile/profile_table.c` when a profile JSON or the generator is newer
   than it (so: edit or add a profile, run `make`, commit the JSON and the table together);
2. checks **by content** that the table is exactly what the generator writes for the JSON
   files, and fails the build with `profile_table.c is STALE` when it is not. Timestamps mean
   nothing after a checkout; this check is what guarantees that the library never carries a
   table that disagrees with `profiles/`.

The generator's output depends only on the contents of the JSON files (profiles sorted by id,
numbers printed with 17 significant digits).

| Target | Does |
|---|---|
| `make profiles` | regenerate the table now |
| `make profiles-check` | the stale check alone |
| `make profile-dump` | build `build/profile-dump` (needs LibRaw; development only) |
| `make profiles-verify` | dump every profile again from its source sample and compare (needs LibRaw and the sample set; run through the root Makefile) |

## Adding or refreshing a profile

```
make profile-dump
build/profile-dump --id sony_ilce-7rm5 --name "Sony A7R V" --sample-id a7r5-iso100 \
    "$OKPHOTOS_SAMPLES/set/a7r5/a7r5-iso100.ARW" > profiles/sony_ilce-7rm5.json
make build test            # regenerates and checks the table, runs test_profile
make test-samples          # after adding the body to profileOfBody in core/tests/profinspect
```

Nothing else is edited: no makefile, no C file. Do not edit a profile by hand; if a value must
change, change the tool or the sample and dump again.

## What the core does with a profile (`core/src/profile/profile.h`)

- **Lookup**: `okp__profile_find_model` (exact model string), `okp__profile_find_id`.
- **Scene white**: the as-shot camera neutral (`AsShotNeutral`, or the Sony WB levels of tag
  0x7313) is translated to a white point with the DNG method; for two calibration illuminants
  the matrix is interpolated linearly in 1 / (correlated colour temperature) of that white.
- **Stage 3** (A4): multipliers `1 / neutral`, green = 1.
- **Stage 6** (A4): white-balanced camera RGB → XYZ (D50) → linear Rec.2020 (D65), through
  the `ForwardMatrix` when the file has one and through the inverted `ColorMatrix` plus a
  Bradford adaptation otherwise. A camera grey at the scene white comes out with R = G = B
  (1e-12 in double, 1e-6 in float32).
- **Temperature and tint**: Robertson's isotherms in CIE 1960 uv, tint in 1 / 3000 uv, positive
  = the light is greener (the picture is rendered more magenta): the scale of DNG-based raw
  converters. The as-shot pair is reported in the metadata JSON (`wb_as_shot`), clamped to the
  ranges of `docs/PARAMS.md` and held as float32, so sending it back as `wb.temp` / `wb.tint`
  with mode `custom` is exactly the identity.
- **Stage 7** (A5, C3): for a user `(temp, tint)` the camera multipliers of that light relative
  to the as-shot ones, as a 3 × 3 matrix in the working space
  (`okp__image_wb_matrix`): the as-shot conversion undone, the multipliers changed, the
  conversion redone with the matrix interpolated for the new light. A grey shot under the
  chosen light renders neutral; green is not scaled, so exposure does not move.
- **Corners of the range**: a few `(temp, tint)` pairs are no light at all (2000 K with tint
  +150 lies outside the spectral locus). There the tint is pulled back along the isotherm to
  the last usable value (`okp__cam_white`), so sliders saturate instead of breaking. This
  affects lights below about 3900 K with a strongly green tint (usable up to +25 at 2000 K,
  +67 at 2760 K, +98 at 3240 K, +140 at 3800 K).

### Connecting stage 7 (for WP-A5)

`core/src/pipeline/wb.c` of WP-A5 routes everything through three functions that it asked WP-A3
to supply. With both packages merged their bodies become:

```c
#include "profile/profile.h"

void okp__wb_as_shot(const okp_image *img, double *temp, double *tint)
{
    okp__image_wb_as_shot(img, NULL, temp, tint);   /* generic 5500 / 0 without a camera */
}

void okp__wb_illuminant_xy(double temp, double tint, double xy[2])
{
    okp__cct_to_xy(temp, tint, xy);
}

/* in okp__wb_matrix, for every mode that names a (temp, tint): */
    return okp__image_wb_matrix(base->img, params->profile, temp, tint, &m[0][0]);
```

`okp__image_wb_matrix` returns 1 with the unit matrix when `(temp, tint)` equals the reported
as-shot pair, handles images without a camera (the synthetic chart: Bradford in the working
space, as-shot 5500 K / 0, as `wb.c` does today), and never fails. `auto` (grey world) stays in
`wb.c`. The chart goldens of the white-balance cases move slightly, because the temperature
scale changes from the analytic black-body fit to Robertson's table.
