# WP-S0 report: sample drive census and sample set

Date 2026-12-10. Aggregate facts only (PLAN.md 10.1, rule 3): no file or folder
names, no dates, no GPS. Produced with `okcorpus scan` (header census of every
file on the read-only drive, `Lightroom/` skipped), `okcorpus summary`, and
`okcorpus-oracle` (LibRaw 0.22.3) on the local sample set. The drive was mounted
`ro` before, during and after every run.

## Answers to the open points of 7.1 and 7.2

| Question | Answer |
|---|---|
| Do the Q2 DNGs carry opcode lists? | **Yes, every one of the 8,777 readable Q2 DNGs.** OpcodeList1 = `FixBadPixelsConstant` (constant 0, Bayer phase 2; one parameter set across the drive). OpcodeList3 = `WarpRectilinear` with **3 planes** (one per colour, so it corrects lateral CA as well as distortion), radial terms only (tangential terms 0) and centre (0.5, 0.5) in the files inspected; 2,057 distinct parameter sets across the drive, so it varies per shot. No OpcodeList2, no `GainMap`, no `FixVignetteRadial`: the files carry **no vignetting correction**. Flags 0 (not optional). |
| Do the Sony ARWs carry usable lens parameters? | **RX100 VII: yes, all 746** — VignettingCorrParams (16 values), ChromaticAberrationCorrParams (22), DistortionCorrParams (11), status tags 257 / 1 / 17; the parameters change with focal length (79 distinct distortion sets, 103 CA, 249 vignetting). **A7C II: 6 of 2,855** (the files shot with an FE 35mm F2.8 ZA; 16 / 32 / 16 values, status 272 / 1 / 0). The other 2,849 have an adapted manual lens: status 511 / 255 / 255 and all-zero parameters. **A7 IV: none of 230** (same "no parameters" pattern; film-scan rig with a manual lens). |
| Does the Q2 record crop modes? | **Yes, as DNG `DefaultUserCrop`** (tag 0xC7B5), plus Exif `DigitalZoomRatio` and `FocalLengthIn35mmFormat`. Only **1 of 8,777** files uses one (35 mm mode: zoom 1.25, focal35 35, user crop ≈ 0.0996 / 0.0997 / 0.9003 / 0.9003 top/left/bottom/right of the default crop). Every other file has `DefaultUserCrop` 0,0,1,1, zoom 1, focal35 28. LibRaw exposes it as `raw_inset_crops[1]` (6700 × 4471 at 846, 580). The embedded JPEG stays uncropped (8368 × 5584), so the crop must come from the tag. The sample set holds that file (`q2-usercrop`). |
| Is the 7.1 table right? | Yes, with the corrections and additions below. |

## Table 7.1, checked against all files

| Camera | Model string | Files | Container, compression | Bits | Stored raw | Embedded JPEG |
|---|---|---|---|---|---|---|
| Leica Q2 | `LEICA Q2` | 8,777 (7 truncated) | DNG 1.4.0.0, compression 1 (packed) | 14 | 8424 × 5632 | 8368 × 5584 (8,774; the 3 most cut files only reach 720 × 480) |
| Sony A7C II | `ILCE-7CM2` | 2,855 | ARW, compression 32767, SonyRawFileType 2 (lossy ARW2) | 14 | 7040 × 4688 | 7008 × 4672 |
| Sony RX100 VII | `DSC-RX100M7` | 746 | ARW, compression 32767, SonyRawFileType 2 | 12 in the tag, see below | 5504 × 3672 | 1616 × 1080 |
| Sony A7 IV | `ILCE-7M4` | 230 | ARW, compression 32767, SonyRawFileType 2 | 14 | 7040 × 4688 | 6224 × 4672 (all 230) |

Total RAW: 12,608 with a header (8,777 + 2,855 + 746 + 230) plus 117 zero-length
(116 `.DNG`, 1 `.ARW`, no model) = 12,725. Damaged: 117 empty + 7 truncated, as
in 10.1. No file uses lossless JPEG DNG, uncompressed ARW or Sony lossless:
v1 needs exactly the two decoders of 7.1. LibRaw decodes every intact sample
with `packed_dng_load_raw()` or `sony_arw2_load_raw()`.

Corrections and additions:

- **RX100 VII bit depth.** The BitsPerSample tag says 12, but ARW2 data
  decodes through the Sony tone curve (0x7010 = 8000, 10400, 12900, 14100 on all
  three Sony bodies) to a **14-bit scale**: black 800, white 16380 (LibRaw
  `raw_bps` 14). Values above the white level occur (max 16596 seen). The decoder
  and profile must not assume a 12-bit range.
- **Geometry, Q2.** ActiveArea 0, 0, 5632, 8392: the right 32 of 8424 columns
  are masked. DefaultCrop origin (12, 24), size 8368 × 5584. CFA at the
  raw/active origin is **GBRG**.
- **Geometry, Sony.** CFA **RGGB** on all three bodies; LibRaw's visible width
  is 7028 (A7) / 5496 (RX100), left and top margins 0. The ARW raw IFD reuses the
  DNG tags DefaultCropOrigin/Size (0xC61F/0xC620) and WhiteLevel (0xC61D):
  A7C II and A7 IV crop (12, 8) 7008 × 4672; RX100 VII (12, 12) 5472 × 3648.
- **A7 IV crop.** Every one of the 230 A7 IV files (not only the sampled ones)
  carries the in-camera crop: SonyCropTopLeft (0x74C7) = (404, 8), SonyCropSize
  (0x74C8) = 6224 × 4672, while DefaultCrop still says (12, 8) 7008 × 4672. The
  crop is only in the Sony tags; LibRaw reports it as `raw_inset_crops[0]`. On
  the A7C II and RX100 VII the Sony crop tags equal the default crop.
- **A7C II lens data.** 2,849 files have no lens data (Exif LensModel `----`,
  focal 0, aperture 0). 6 files have an FE 35mm F2.8 ZA with full lens data. Lens
  correction must handle both.
- **Other files** (Lightroom/ excluded): 1,361 JPEG, 147 TIFF, 7 HEIC, 229 video,
  470 other, and 478 macOS AppleDouble files (`._*`: 4 KB metadata companions,
  among them 200 `._*.jpg`, 7 `._*.heic`, 4 `._*.mov`, 1 `._*.arw`). The plan's
  1,561 JPEG / 14 HEIC / 234 video included those companions. **Import must skip
  `._*` files**, or they show up as broken JPEGs and RAWs.
- **RAW+JPEG pairs.** 1,077 pairs (same folder, same base name), all Q2. No Sony
  pairs on this drive.
- **TIFF scans.** All 147 are 8-bit RGB, chunky, stripped, compression 8
  (**Adobe Deflate**) with **Predictor 2** (horizontal differencing), an
  embedded ICC profile, and Model `ILCE-7M4`. None is LZW, uncompressed or
  16-bit. WP-A8b's baseline TIFF reader needs Deflate + predictor 2 to preview
  them; LZW and 16-bit are not exercised by this drive.

## Table 7.2, checked

| Field | Leica Q2 | Sony bodies |
|---|---|---|
| Colour matrices | ColorMatrix1/2 in every file, illuminants 17 (A) and 23 (D50). **No ForwardMatrix**, no CameraCalibration. | None in the file (as planned: per-model matrix in the profile). |
| White balance | AsShotNeutral in every file. | **Plain tag 0x7313 WB_RGGBLevels in the raw IFD** (e.g. 2576, 1024, 1024, 1588), on all 3,831 Sony files; LibRaw's `cam_mul` equals it. The encrypted SR2 block is present too but is **not needed for white balance**. |
| Black / white levels, active area | BlackLevel 512 × 4 (repeat 2 × 2), WhiteLevel 16383, ActiveArea as above. No LinearizationTable. | BlackLevel tag 0x7310 (512 on A7C II / A7 IV, 800 on RX100 VII), WhiteLevel 0xC61D (16383; 16380 on RX100 VII), crops as above. Plain tags, no maker-note decryption. |
| Base look | BaselineExposure present, 0 in all files. | as planned |
| Lens corrections | OpcodeList3 WarpRectilinear (distortion + lateral CA). No vignetting opcode. | 0x7032 / 0x7035 / 0x7037 where present (see above). |

So the SR2 decryption listed in 7.2 is not required for v1 on these bodies:
everything the decoder and profile need sits in plain raw-IFD tags. LibRaw
reports `linear_max` 15360 for the Sony bodies (not a file tag).

## Other observations

- **Truncated files.** All 7 truncated Q2 DNGs keep an intact header (IFDs at
  the start of the file); the strip runs past the end (cut at round sizes from
  0.5 MiB to 75.5 MiB). LibRaw opens them, then `libraw_unpack` fails with an I/O
  error. The three cut below 1.5 MiB lose even the full-size preview.
- **Overexposure.** Thumbnail clipping (≥ 5 % of pixels at 250+) is common: 1,503
  Q2, 1,296 A7C II, 218 RX100 VII files. In the raw data the selected frames clip
  up to 92 % (Q2), 10 % (A7C II), 28 % (RX100 VII) of photosites. The A7 IV film
  scans never clip in the raw data.
- **ISO ranges on the drive.** Q2 100–3200 (3200 is the most common value, 4,582
  files), A7C II 100–12800, RX100 VII 100–6400, A7 IV 100, 125, 1000.
- **RX100 VII focal range** 9–72 mm (24–200 mm equivalent), 61% of files at 9 mm.

## The local sample set

`~/data/okphotos-samples` (outside git): **63 files, 2.66 GB**, listed in
`manifest.json` with SHA-256, header census and LibRaw oracle output.

| | Q2 | A7C II | RX100 VII | A7 IV | other |
|---|---|---|---|---|---|
| RAW files | 23 | 13 | 15 | 5 | 2 zero-length |
| ISO spread | 7 (100–3200) | 6 (100–12800) | 5 (100–6400) | 3 (100, 125, 1000) | |
| Focal spread | | | 5 (9–72 mm) | | |
| Overexposed | 2 (+1 in the ISO spread) | 2 | 2 | 1 (raw not clipped) | |
| Special | 1 crop mode, 7 truncated, 3 RAW+JPEG pairs | 2 with lens parameters | | all 5 carry the in-camera crop | 2 TIFF scans |
| Earlier `probe/` files included | 4 | 3 | 3 | 2 | |

Every intact RAW decodes in LibRaw and has `cfa.sha256_full` and
`cfa.sha256_active`; re-running the oracle reproduces all of them
(`make corpus-verify CORPUS_VERIFY_ORACLE=1`).
