# tools/profile-dump

Writes a camera profile (`profiles/<id>.json`, format `okphotos-profile/1`, described in
`profiles/README.md`) from one sample RAW file, reading it with LibRaw. WP-A3, `PLAN.md` 7.2.

This is the only way a number gets into a profile. The tool stamps every group of numbers with
its provenance: the SHA-256 of the sample, `profile-dump/1`, LibRaw's version, the LibRaw field
it read, and the date.

**Development-time only.** It links LibRaw (`pkg-config libraw`), so it is not part of
`make build`, `make test` or any gate, and LibRaw is never linked into `libokphoto` or the
daemon. It calls LibRaw's public C API only; no LibRaw code is copied.

```
make profile-dump                                  # -> build/profile-dump
build/profile-dump --id ID --name NAME [--sample-id SID] [--date YYYY-MM-DD] FILE > profiles/ID.json
make profiles-verify                               # dump every profile again, compare bytes
```

| Option | Meaning |
|---|---|
| `--id` | profile id (`leica_q2`, `sony_ilce-7cm2`): lower case `a-z 0-9 _ - .` |
| `--name` | name for people (`Leica Q2`) |
| `--sample-id` | the sample's id in the manifest (`q2-iso100`); recorded in the provenance |
| `--date` | date to record; today when omitted. `profiles-verify` passes the recorded date so the output is reproducible |

The output is deterministic for a given file, LibRaw version and date. The file's name is never
printed.

## What is read from where

| Profile field | Source |
|---|---|
| `models` | TIFF tag 0x0110 (Model) of IFD0, read by the tool itself: LibRaw normalises model names (`LEICA Q2` → `Q2`) and profiles match the string as the camera wrote it |
| `color`, DNG files (Leica Q2) | `color.dng_color[0..1]`: the file's own `ColorMatrix1/2`, `ForwardMatrix1/2` (absent on the Q2), `CalibrationIlluminant1/2`. `prefer_file` is `true` |
| `color`, other files (Sony ARW) | `color.cam_xyz`: LibRaw's built-in matrix for the model. Those tables are the D65 calibration, hence `illuminant: 21`. `prefer_file` is `false` |
| `levels` | `color.black` + `color.cblack` (per CFA position at the visible origin), `color.maximum`, `color.linear_max`, after `libraw_unpack` with LibRaw's default options (the state the WP-S0 oracle records) |
| `look.baseline_exposure` | DNG files: `color.dng_levels.baseline_exposure`. Others: `null` |
| `look.tone_curve` | always `"standard"` (a reference to the renderer's built-in base curve) |
| `wb_reference` | `color.WBCT_Coeffs`: the camera's multipliers per colour temperature, from the file's maker data (Sony). `null` when the camera lists none |

Numbers that LibRaw holds as float32 are printed as the shortest decimal that reads back as the
same float (`1.2587`, not `1.25870001`).

A `CameraCalibration` that is not the identity belongs to one camera unit and is not recorded;
the tool says so on stderr. None of the four v1 cameras writes one.
