# OKPhotos develop parameters, version 1 (contract)

Status: **contract**, frozen by WP-00 from `PLAN.md` section 7.4. Change it only in a commit whose
subject starts with `contract:`, together with `core/src/pipeline/params.c` and its tests
(`core/tests/test_params.c`), which implement every rule on this page.

Readers: WP-A5 and A7 (what each parameter must do), WP-C3 (edit storage, render requests,
paste/sync, presets), WP-D3 (the Develop panels), WP-B4 and B7 (sidecars).

One JSON object describes how a photo is developed. The same object is stored in the catalog
(`assets.edit_json`), written to sidecars (`edit`), sent to `POST /api/develop/render` and
`PUT /api/assets/{id}/edit`, saved in presets, and passed to the C core
(`okp_params_parse` → `okp_params`).

## 1. The document

Every key with its **generic default**:

```json
{
  "v": 1,
  "profile": "auto",
  "look": "standard",
  "wb": {"mode": "as_shot", "temp": 5500, "tint": 0},
  "exposure": 0,
  "contrast": 0, "highlights": 0, "shadows": 0, "whites": 0, "blacks": 0,
  "curve": {"rgb": [[0,0],[1,1]], "r": null, "g": null, "b": null},
  "texture": 0, "clarity": 0, "dehaze": 0,
  "vibrance": 0, "saturation": 0,
  "hsl": {"h": [0,0,0,0,0,0,0,0], "s": [0,0,0,0,0,0,0,0], "l": [0,0,0,0,0,0,0,0]},
  "crop": {"x": 0, "y": 0, "w": 1, "h": 1, "angle": 0},
  "rotate": 0, "flip_h": false,
  "lens": {"distortion": true, "vignette": true, "ca": true},
  "sharpen": {"amount": 40, "radius": 1}
}
```

This is exactly what `okp_params_default(NULL, …)` and `okphotoctl params default` print.
The optional top-level `layers` array (section 2.1) sits **last**, after `sharpen`, and is
omitted whenever it is empty — including in the full form and in `okp_params_default`, so
documents without layers are byte-for-byte unchanged.

## 2. Fields

Numbers may be integers or decimals unless the table says "integer". Ranges are inclusive.

| Key | Type and range | Default | Meaning |
|---|---|---|---|
| `v` | integer, must be `1` | 1 | Format version. May be omitted on input; always written. Any other value is rejected. |
| `profile` | string, 1–31 characters of `a-z 0-9 _ - .` | `"auto"` | Camera profile id. `auto` selects the profile that matches the file's model (PLAN 7.2). A named id forces that profile. |
| `look` | `"standard"`, `"neutral"`, `"linear"` | `"standard"` | Base rendering: the profile's tone curve, a flatter curve, or none (scene-linear straight into the output transform). |
| `wb.mode` | `"as_shot"`, `"auto"`, `"custom"`, `"daylight"`, `"cloudy"`, `"shade"`, `"tungsten"`, `"fluorescent"`, `"flash"` | `"as_shot"` | White balance source. Section 3. |
| `wb.temp` | 2000 to 50000 | 5500 | Colour temperature in Kelvin, used only with `mode: "custom"`. A higher value renders the picture warmer (it compensates for bluer light), as in Lightroom. |
| `wb.tint` | −150 to 150 | 0 | Green (−) to magenta (+), used only with `mode: "custom"`. |
| `exposure` | −5 to 5 | 0 | Exposure compensation in EV: a linear gain of 2^exposure on scene-referred data (stage 8). |
| `contrast` | −100 to 100 | 0 | Global contrast around middle grey (stage 10). |
| `highlights` | −100 to 100 | 0 | Negative values recover bright areas, positive values lift them (stage 9). Locally adaptive: an area is moved as a whole and the detail inside it keeps its contrast. |
| `shadows` | −100 to 100 | 0 | Positive values open dark areas, negative values deepen them (stage 9). Locally adaptive, as `highlights`. |
| `whites` | −100 to 100 | 0 | Moves the white point (stage 9). |
| `blacks` | −100 to 100 | 0 | Moves the black point (stage 9). |
| `curve.rgb` | curve (below) | identity | Tone curve on all channels, after the base curve and contrast (stage 10). |
| `curve.r`, `curve.g`, `curve.b` | curve or `null` | `null` | Per-channel curves, applied after `curve.rgb`. |
| `texture` | −100 to 100 | 0 | Fine-detail local contrast enhancement (+) or smoothing (−). |
| `clarity` | −100 to 100 | 0 | Midtone local contrast enhancement (+) or softening (−). |
| `dehaze` | −100 to 100 | 0 | Atmospheric haze removal (+) or addition (−). |
| `vibrance` | −100 to 100 | 0 | Saturation change weighted towards less saturated colours (stage 11). |
| `saturation` | −100 to 100 | 0 | Uniform saturation change; −100 is monochrome (stage 11). |
| `hsl.h`, `hsl.s`, `hsl.l` | arrays of exactly 8 numbers, each −100 to 100 | all 0 | Hue shift, saturation and lightness per colour band (stage 11). Band order in section 4. |
| `crop.x`, `crop.y` | 0 to 1 | 0 | Top-left corner of the crop rectangle, as a fraction of the **upright** image (section 6). |
| `crop.w`, `crop.h` | 0.01 to 1 | 1 | Size of the crop rectangle. `x + w ≤ 1` and `y + h ≤ 1`. |
| `crop.angle` | −45 to 45 | 0 | Straighten angle in degrees. Positive turns the picture clockwise inside the crop. |
| `rotate` | 0, 90, 180 or 270 | 0 | Clockwise quarter turns of the cropped picture, **relative to the camera's orientation**: 0 means "as the camera recorded it". |
| `flip_h` | boolean | false | Mirror left-right, applied after `rotate`. |
| `lens.distortion` | boolean | true | Apply the file's distortion correction. |
| `lens.vignette` | boolean | true | Apply the file's vignetting correction. |
| `lens.ca` | boolean | true | Apply the file's chromatic-aberration correction. |
| `sharpen.amount` | 0 to 150 | 40 | Sharpening strength; 0 turns it off. |
| `sharpen.radius` | 0.5 to 3 | 1 | Sharpening radius in output pixels. |
| `layers` | array of 0–8 layer objects (optional, last) | `[]` (omitted) | Non-destructive Develop brush layers, bottom-first (section 2.1). Photo-local (section 8). |

### 2.1 Brush layers (`layers`)

Non-destructive local adjustments masked by painted brush strokes. Layers are stored bottom-first
(at most **8** layers per document, `OKP_MAX_LAYERS`). Global `profile`, `look`, `crop`, `rotate`,
`flip_h`, `lens` and output `sharpen` stay global and never appear inside a layer.

```json
{
  "name": "Layer 1",
  "visible": true,
  "adjustments": {"exposure": 0.5},
  "strokes": [
    {"erase": false, "size": 0.1, "feather": 0.5, "points": [[0.5, 0.4], [0.6, 0.45]]}
  ]
}
```

| Key | Type and range | Default | Meaning |
|---|---|---|---|
| `name` | valid UTF-8 string, 1–63 bytes (no NUL) | `"Layer <i+1>"` | Display name (1-based index when omitted on input). Always written in canonical form. |
| `visible` | boolean | `true` | `false` disables the layer completely (bit-exact no-op). Always written. |
| `adjustments` | sparse object of local keys below | `{}` | Subset of v1 keys (no `v`, `profile`, `look`, `crop`, `rotate`, `flip_h`, `lens`, `sharpen`, `layers`): `wb`, `exposure`, `contrast`, `highlights`, `shadows`, `whites`, `blacks`, `curve`, `texture`, `clarity`, `dehaze`, `vibrance`, `saturation`, `hsl` — same ranges, key order, normalisation and defaults as section 2. Neutral defaults (including `wb.mode: "as_shot"` = inherit) do nothing. Always written (`{}` when empty in canonical form). |
| `strokes` | array of stroke objects | `[]` | Ordered paint and erase strokes defining the layer's mask. Always written. |
| `strokes[].erase` | boolean | `false` | `false` paints (`mask = max(mask, alpha)`); `true` erases (`mask *= 1 - alpha`). Always written. |
| `strokes[].size` | 0.001 to 1 | `0.1` | Brush diameter as a fraction of the **shorter uncropped upright side** (true circles regardless of aspect ratio). Always written. |
| `strokes[].feather` | 0 to 1 | `0.5` | Fractional soft outer band width: `0` is a hard disk (`d <= R`), `1` fades softly from centre to edge, using cubic smoothstep `u^2 (3 - 2u)` across `[R(1 - feather), R]`. Always written. |
| `strokes[].points` | array of ≥ 1 `[x, y]` pairs, each `0..1` | required | Control points in normalised **uncropped upright** image coordinates. 1 point is a circular dab; 2+ points form continuous connected segments combined by `max` within the stroke. |

- **Document-wide limits:** at most **256** strokes (`OKP_MAX_STROKES`) and **8192** points
  (`OKP_MAX_STROKE_POINTS`) summed across all layers. The UI simplifies freehand strokes before
  sending them.
- **Mask alignment and stacking:** strokes stay locked to the upright image across `crop`,
  `crop.angle`, `rotate`, `flip_h`, zoom views, tiles and export. Active layers are evaluated
  bottom-to-top against the current underlying result and blended strictly where `mask > 0`.
  Hidden, empty/erase-only, or all-neutral layers and unpainted pixels are untouched.

**Curves.** A curve is an array of 2 to 16 control points `[x, y]`, both in 0..1, with `x`
strictly increasing. It maps display-referred input to output (0 = black, 1 = white) through a
monotone interpolation of the points; outside the first and last point it continues flat. `null`
means identity. `curve.rgb` also accepts `null`; the identity is written `[[0,0],[1,1]]` for
`rgb` and `null` for the channels.

**Lens switches.** A switch that is `true` for a file with no data for that correction is a no-op
(PLAN 7.1: the sampled A7C II files carry no lens data). The switches stay `true` by default for
every file; which corrections a file actually has is reported by `okp_image_info.flags`
(`OKP_IMG_LENS_*`), the metadata JSON (`lens_data`) and `capabilities.lens` in the API.

**Sharpening** is output sharpening (pipeline stage 14): an unsharp mask on the luma of the
sRGB-encoded output, `amount / 100` of the detail added back, `radius` the sigma of the Gaussian
in pixels of the exported file, after any resize (`docs/PIPELINE.md` 19.3). Only the export
applies it: no Develop view shows it, at any scale (`docs/PIPELINE.md` decision 29).
`OKP_EXPORT_NO_SHARPEN` turns it off for one export; the export's `sharpen` option
(`docs/API.md` 6.6) chooses none, this sharpening, or a stronger one for print.

**What the renderer does with each key** is specified in `docs/PIPELINE.md` section 16 (stages
7–13, WP-A5). Every key above is honoured by `okp_render` except the `lens` switches (they
belong to the base: `okp_base_build` applies them, `docs/PIPELINE.md` section 18) and `sharpen`
(stage 14, export only). Things worth knowing when building
a UI on top:

- `profile: "leica-original"` is reserved for the Q2 camera JPEG base (section 7).
  Other profiles take effect in the render (stage 7), not in the base: switching between them does not
  rebuild the base. An id that names no profile renders as `auto`; the ids that exist are
  listed in `docs/PIPELINE.md` section 2.

- `look` changes contrast, not exposure: black, middle grey (18 %) and white are the same in all
  three looks. `linear` with every other key at its default is the identity up to the output
  transform; the default look `standard` is not.
- `highlights` and `whites` at −100 recover one stop above sensor white each (two together);
  `blacks` +100 lifts black to 2 % linear; every tone slider is monotonic for every pixel.
  `highlights` and `shadows` act on the local brightness of an area (`docs/PIPELINE.md` 16.3):
  a flat area moves exactly as the numbers above say, detail inside it keeps its contrast, and
  the result is the same at every zoom and in the export. At 0 they do nothing at all.
- `contrast` and the curves work on sRGB-encoded values, the axis of the histogram. `contrast`
  pivots on middle grey. `curve.rgb` keeps hue; `curve.r/g/b` act on the red, green and blue the
  histogram shows.
- `saturation: -100` is monochrome, and `hsl.l` still acts on the original colours then, which
  makes it a black-and-white mixer.

## 3. White balance

| `wb.mode` | White balance used |
|---|---|
| `as_shot` | The camera's recorded white balance (DNG `AsShotNeutral`, Sony maker data). |
| `auto` | Estimated from the image by the core. |
| `custom` | `wb.temp` and `wb.tint`. |
| `daylight` | 5500 K, tint +10 |
| `cloudy` | 6500 K, tint +10 |
| `shade` | 7500 K, tint +10 |
| `tungsten` | 2850 K, tint 0 |
| `fluorescent` | 3800 K, tint +21 |
| `flash` | 5500 K, tint 0 |

- `wb.temp` and `wb.tint` are part of an edit **only in `custom` mode**. In every other mode they
  are validated and then dropped: the parser resets them to 5500 and 0, so the canonical form of
  `{"wb": {"mode": "daylight", "temp": 7000}}` is `{"v":1,"wb":{"mode":"daylight","temp":5500,"tint":0}}`
  and `{"wb": {"temp": 7000}}` (mode `as_shot`) is `{"v":1}`.
- The as-shot temperature and tint of a file are **not** in the params. They are reported with the
  image (`wb_as_shot` in the metadata JSON and in `capabilities` of `POST /api/develop/open`). When
  the user first moves a WB slider, the UI switches to `mode: "custom"` starting from those values.
- The temperature and tint scales follow the profile's dual-illuminant maths (WP-A3,
  `docs/PIPELINE.md` section 16.1): `temp` and `tint` describe the light the picture was taken
  in, and a neutral patch shot under that light renders neutral. `custom` with exactly the
  image's `wb_as_shot` values changes nothing. An image without a camera profile behind it (the
  synthetic chart) counts as shot at 5500 K, tint 0.
- White balance is applied at its as-shot value before demosaicing; the user's choice is a
  relative gain at stage 7 (PLAN 7.3), so changing it never re-runs stages 1–6.

## 4. HSL bands

Index 0 to 7: **red, orange, yellow, green, aqua, blue, purple, magenta**. The centre of each band
is the Oklch hue of the sRGB colour below; a band's weight falls off smoothly to zero at the
centres of its two neighbours, and the weights of all bands sum to 1 at every hue. The hue angles
are computed by the core (`docs/PIPELINE.md` section 16.5) and pinned by a test.

| Index | Band | Centre (sRGB) | Oklch hue |
|---|---|---|---|
| 0 | red | `#FF0000` | 29.23° |
| 1 | orange | `#FF8000` | 52.98° |
| 2 | yellow | `#FFFF00` | 109.77° |
| 3 | green | `#00FF00` | 142.50° |
| 4 | aqua | `#00FFFF` | 194.77° |
| 5 | blue | `#0000FF` | 264.05° |
| 6 | purple | `#8000FF` | 293.94° |
| 7 | magenta | `#FF00FF` | 328.36° |

`h` ±100 shifts the hue of a band by ±30° (positive: towards the next band in the list); `s`
±100 scales chroma by 0 to 2; `l` ±100 scales lightness by up to ±40 %, less for muted colours
and not at all for greys. Zero is always the identity.

## 5. Validation and canonical form

**Parsing is strict** (`okp_params_parse`). A document is rejected with status `params` (HTTP
`400 bad_params`) and the dotted path of the offending key in `field` when:

- it is not valid JSON, not an object, has trailing data or a duplicate key (`field` is `""`);
- it has a key that is not on this page, at any level (`field`: `"nope"`, `"wb.kelvin"`);
- a value has the wrong JSON type (numbers are never accepted as strings, booleans never as 0/1);
- a number is outside its range (`"exposure"`, `"hsl.s[3]"`), an array has the wrong length, a
  curve breaks the rules above, `crop` leaves the image (`"crop.w"` when `x + w > 1`, `"crop.h"`
  when `y + h > 1`), `rotate` is not a quarter turn, or `v` is not 1.

Nothing is clamped and nothing is ignored: a client that sends an out-of-range value has a bug.
The first problem found is reported. A missing key takes its generic default; a nested object may
be partial (`{"lens": {"ca": false}}`).

**Normalisation.** Parsing maps equivalent documents to one value:

- an identity curve `[[0,0],[1,1]]` becomes "no curve" (the same as `null`);
- `wb.temp` and `wb.tint` are reset to 5500 and 0 unless `wb.mode` is `custom` (section 3);
- numbers are held as 32-bit floats.

**Canonical form** (`okp_params_json`, `imaging.CanonicalParams`, `okphotoctl params check`):

- keys in the order of section 1 (`layers` last), no whitespace;
- `v` is always written;
- a top-level scalar equal to its generic default is omitted;
- a nested object (`wb`, `curve`, `hsl`, `crop`, `lens`, `sharpen`) is omitted when every member
  equals its generic default, and otherwise written **whole**, with all its members;
- `layers` is omitted whenever it is empty — even in `OKP_PARAMS_JSON_FULL`. When non-empty, each
  layer writes `name`, `visible`, `adjustments`, `strokes` in that order, each stroke writes
  `erase`, `size`, `feather`, `points` in that order, and `adjustments` follows the same key order
  and default-omission rules as the top-level keys (omitting neutral keys in canonical form);
- numbers use the shortest decimal form that reads back as the same 32-bit float (`0.5`, `5500`,
  `-3.25`).

So the canonical form of an edit that changes nothing is `{"v":1}`, and
`parse(canonical(p)) == p`. The **full form** (`OKP_PARAMS_JSON_FULL`) writes every key and is
what `defaults` in the API carries. The server stores and returns the canonical form; two edits
are equal exactly when their canonical forms are equal bytes, which is how the server decides
whether a `PUT` changed anything.

## 6. Geometry: what `crop`, `rotate` and `flip_h` refer to

The order is fixed (PLAN 7.3 stage 12; the mapping is implemented once, in
`core/src/geometry/developed.c`, and specified in `docs/PIPELINE.md`, "Geometry"):

1. **Upright image**: the base image with the file's EXIF orientation applied. A portrait shot is
   already portrait here. `rotate: 0` therefore never needs to know the orientation tag.
2. **Crop**: `crop.x/y/w/h` select a rectangle of the upright image; `crop.angle` turns the
   picture inside that rectangle about its centre. The rectangle is the crop frame the user sees;
   `x, y, w, h` describe it before the turn. Keeping the turned frame inside the image is the
   UI's job: the core renders anything outside the image black and never fails for it.
3. **Rotate**: quarter turns of the cropped result, clockwise.
4. **Flip**: mirror the rotated result left-right.

The result is the **developed image**. Its size at base scale `s` is
`round(crop.w × W) × round(crop.h × H)` (each at least 1), with `W × H` the upright size at that
scale, and with width and height exchanged when `rotate` is 90 or 270 (`okp_render_size`). View
rectangles in render requests are fractions of the developed image.

## 7. Image defaults and stored edits

- **Generic defaults** are the values of section 1. They are what an omitted key means, always.
- **Image defaults** are what a photo with no edit is rendered with: `okp_params_default(img)`,
  `defaults` in `POST /api/develop/open`. Two camera settings can differ from the generic defaults:
  a **crop recorded by the camera** (Leica Q2 crop modes, Sony in-camera aspect or APS-C crop)
  is the initial `crop`, with `angle` 0. It is `default_crop` of the metadata JSON. The base
  covers the whole picture, so setting `crop` back to `{0, 0, 1, 1}` shows all of it; that is
  an ordinary stored edit.
- **Leica Original.** A developable `LEICA Q2` DNG with a full-frame embedded JPEG defaults
  to `profile: "leica-original"`, `look: "linear"`, `sharpen.amount: 0`. Lens corrections are
  already in the JPEG. This source choice is stored explicitly on edit. Switching sources
  replaces profile, look, saturation, master curve and source-default sharpening but retains
  exposure, crop, channel curves and other adjustments. Pasting from Leica Original onto a
  RAW treatment leaves the target profile and look alone to avoid requiring a missing JPEG.
- **Camera B&W** and **RAW colour** use the sensor data instead. The former is also the fallback
  for a Q2 without a full-frame JPEG but with a confirmed monochrome thumbnail. It starts with `saturation: -100` and the editable Standard-look master curve
  `[[0,0],[0.06,0.087],[0.25,0.39],[0.5,0.65],[0.75,0.84],[1,1]]`. The curve approximates
  the camera's midtone lift, not a pixel match or a proprietary film-style decoder. The knots
  approximate median preview greys at the corresponding grey levels in desaturated Standard RAW
  renders of Q2 photos. RAW colour uses the generic Standard treatment.
- **Camera Color** is an opt-in Q2 Standard RAW treatment, not a JPEG source. Its editable
  master curve, saturation and eight-band HSL mix were fitted together against embedded
  colour JPEGs, including mixed and saturated stage lighting. This is one shared starting
  point, not a per-frame match. Switching treatments replaces a neutral or unchanged camera
  mix, but preserves a customised mixer. Saved edits store the values, not the preset name.
- **A photo has a stored edit or it has none.** No edit: `edit_json` is NULL in the catalog,
  `edit` is `null` in the sidecar, `params` is `null` in the API, and the photo renders with its
  image defaults. Reset removes the stored edit.
- **A stored edit is absolute.** It is the complete canonical document relative to the *generic*
  defaults; it does not refer to the image defaults. The UI starts editing from the image
  defaults and sends complete documents, so for a Q2 crop-mode shot the first stored edit carries
  the camera's crop explicitly, and likewise for monochrome saturation and curve. A later change
  to how image defaults are computed can never change the meaning of an existing edit or sidecar.
- `{"v":1}` is a valid stored edit ("generic defaults, on purpose"). It differs from "no edit"
  when the image has a camera crop or camera preview default: it means uncropped and in colour.

## 8. Compatibility

- `v` is 1. A reader refuses any other value; there is no silent upgrade. A future version 2
  ships with a converter for stored version-1 edits.
- Adding a key, widening a range or adding an enum value is a contract change to this file,
  `okphoto.h` (`okp_params`, `OKP_ABI_VERSION`) and `params.c` in one `contract:` commit.
- Paste, sync and presets work on groups of keys (API.md 6.5). Every global top-level key except
  `v` belongs to exactly one group. `layers` is **photo-local** and belongs to no group (not even
  `["all"]`): paste/sync/presets never copy or store `layers` and always preserve a target's own
  `layers`.
