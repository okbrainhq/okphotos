# OKPhotos status (2026-12-11)

Where the work of PLAN.md stands after every work package of waves 0–5 merged into `main`. It
claims only what a test or gate in this tree checks; "met on synthetic data" means the check
runs on generated files, not on files a camera wrote. Sample tests (`TestSamples*`, `make
test-samples`) run on the real local sample set (Leica Q2 DNG; Sony A7C II, A7 IV, RX100 VII
ARW; docs/SAMPLES.md), which is outside git.

## Run it from a clean checkout

OKPhotos uses the native C daemon (`build/okphotos-native`) backed by the vendored OkCore SDK
in `third_party/okcore/<os>-<arch>/` — no Go toolchain is required. On macOS, use the Apple
command line tools; the regular build includes [Metal JPEG export](EXPORT_GPU.md) and builds
`build/OKPhotos.app`. Set the three storage folders in Settings. New configurations reserve a
quarter of free STATE space (1 GiB to 20 GB) for imports. Existing configurations keep their
saved value; on a small disk check **Inbox: keep free on the STATE disk** before importing.

```sh
make build                        # C core, okphotoctl, okphotos-native, and on macOS build/OKPhotos.app (needs a C compiler, SQLite, zlib, libcurl)
make run                          # daemon on http://127.0.0.1:8780/, STATE/CACHE in ./var (override STATE= CACHE= PORT=)
# From another terminal, open the browser UI:
open http://127.0.0.1:8780/       # macOS
xdg-open http://127.0.0.1:8780/   # Linux
```

Installed/desktop use: `make dist` (Linux tarball with a systemd user unit,
`packaging/linux/README`) or on macOS `make build` / `make macos-app` and `open build/OKPhotos.app`
(menu bar app, `macos/README.md`).

*(The milestone and gate tables below are the historical 2026-12-11 wave 0–5 completion record
from before the Go backend was retired.)*

## Milestones

| Milestone | State | What proves it / what does not |
|---|---|---|
| **M1 "Library and storage"** (wave 3) | merged; met on scratch directories and synthetic imports | storage gate (crash and fault matrices, I1–I8, end-to-end import → apply → backup → restore), C4 `TestEndToEnd` over HTTP, UI journey on the daemon. Not verified: the owner's real roots (`make test-roots` has run only on local folders), a real import into a real library |
| **M2 "Develop"** (wave 4) | merged; met | sample tests on real files (lens geometry, export of every sample, proxies), bench gate (every 7.7 budget enforced and met, below), UI Develop passes on the daemon (synthetic DNGs) |
| **M3 "Polish"** (wave 5) | merged; partly verified | Linux packaging: `make test-dist`. macOS menu bar app build + non-GUI checks: `make test-macos` (interactive GUI walkthrough not automated). RCD and stage 9: synthetic tests plus sample comparisons. Not verified: A2b decoders on camera-written files |

## Work packages (PLAN 11, plus the wave 5 upgrades)

| Package | Done when | Verdict | Evidence |
|---|---|---|---|
| WP-00 | build/test/run on Linux and macOS; shell; chart through cgo | Linux and macOS arm64 met | `internal/server` TestStaticShell, TestChartEndpoint; `tests/ui/smoke.mjs` |
| WP-S0 | `make test-samples` finds the set; 7.1/7.2 answered; drive stays `ro` | met | `internal/samples` TestSamplesManifest; `tools/corpus/REPORT.md`; drive mounted `ro` on 2026-12-11 |
| A1 | metadata of all samples; 7 truncated files reported; fuzz 10 min clean | met; fuzz 10 min clean on all 10 targets (2026-12-11, gate table) | `core/tests/ctinspect` TestSamplesContainerMeta; `make fuzz FUZZ_SECONDS=600` |
| A2 | CFA bit-identical to LibRaw, all four bodies | met | `core/tests/cfacheck` TestSamplesDecodeCFA, TestSamplesDecodeDamaged |
| A2b | lossless JPEG DNG, uncompressed ARW, Sony lossless bit-exact | met on synthetic data only | `core/tests/test_lj92.c`, `cfacheck` TestOracleA2bSynthetic; `TestSamplesCFAFiles` has no input (no `$OKPHOTOS_SAMPLES/extra/`) |
| A3 | neutral patch neutral; matrix provenance | met | `test_profile.c`; `profinspect` TestSamplesProfileColour, TestSamplesProfileProvenance |
| A4 | golden bases; no magenta highlights | met | `basecheck` TestSamplesBaseRender, TestSamplesBaseHighlights |
| A5 | golden renders; each slider monotonic, range-checked | met (sliders on synthetic linear input, as planned) | `test_sliders.c`, `test_stages.c`, `core/tests/golden` |
| A6 | SIMD = scalar; 7.7 targets | AVX2 met; NEON verified on Apple M4; every 7.7 row enforced (the import renditions since the core's JPEG decoder, PIPELINE 13.1) | `test_simd.c`, TestSamplesSIMDvsScalar, `make core-neon-check`/`core-neon-emul`; budgets below |
| A7 | straight lines straight; geometry within 0.5 % of the embedded preview | straight lines met on synthetic data; 0.5 % met on samples | `test_lens.c` test_warp_straightens; `lenscheck` TestSamplesLensGeometry |
| A8a | decodes in Go and browsers; PSNR budget | met (browser: Chromium only) | `jpegcheck` TestDecodeAndPSNR; UI passes |
| A8b | full-res export of every sample; ICC + EXIF; TIFF scans get previews | met | `exportcheck` TestSamplesExport, TestSamplesExportScans |
| Stage 9 (PIPELINE 16.3) | halo/contrast/monotonic; 16 ms | quality met on synthetic data; speed met | `test_tone_local.c`; budgets `render.c.preview_tone_local`, `render.c.tone_grid_build` |
| RCD (PIPELINE 21) | quality of 21.5; speed budgets | met, with the CA residual below | `test_demosaic.c`; `basecheck` TestSamplesDemosaicCompare; scale-1 sample goldens |
| B1 | 100k fixture: page < 10 ms, facets < 50 ms; 6.13 table; I7 | met (fixture is generated, as planned) | `catalog` TestCatalogPerf100k (bench gate), TestMarksTable613, TestI7Property |
| B2 | rules of 2.2; invisible until complete; marker; hang → offline | met on local directories; real mounts not verified | `fsx` TestPutNeverVisibleBeforeComplete, TestMarkerMissingOrForeignBlocksEverything, TestWatchdogStall |
| B3 | caps and pins under concurrent load; I5 | met | `cache` TestConcurrentLoadCapsAndPins, TestPinsBlockEviction |
| B4 | storage gate; I1–I4, I8; plan rules; lost write caught | met (scratch directories) | `make storage-gate`; `storage` TestStarPromotesUnstarKeepsUnpickDemotesHeld, TestLostWriteIsCaughtBeforeTheSourceIsRemoved |
| B5 | 1,000-file SIGKILL resume; re-import adds nothing; drive: 121 flagged / 119 twins; 65 GB with 30 GB free; source unchanged | resume, re-import, source met on synthetic files; drive case met on the real drive (121 flagged, 119 intact twins, source listing unchanged, 2026-12-11); 65 GB only scaled down (MB units) | `ingest` TestResumeAfterSIGKILL, TestImportEndToEnd, TestBackPressureHoldsInboxUnderMark, TestImportDriveSlice |
| B6 | identical round trip; I6 | met | `backup` TestRoundTripRestoresIdenticalCatalogUnderWrites, TestGateI6Kill |
| B7 | rebuild with marks and edits; add in place | met | `reconcile` TestRebuildCatalog, TestAddInPlace |
| C1 | foreign Host/Origin/missing header refused | met | `server` TestGuards |
| C2 | every 8.1 parameter; bad value → 400 naming it | met | `libraryapi` TestFilterParams, TestFacets |
| C3 | frames; cancel; no leaks under ASan | met | `develop` TestRenderFrames, TestLatestWinsCancel; `make core-asan-go` |
| C4 | import → star → plan → apply → unstar → backup over HTTP | met | `storageapi` TestEndToEnd |
| D1 | OKDisk look; every module by keyboard | keyboard met; look checked by hand and contrast assertions | `smoke.mjs`, `visual.smoke.mjs` |
| D2 | 100k grid; keys; pick flag in one frame; filter < 100 ms | met (generated 100k catalog on the daemon) | `perf.smoke.mjs`, `library.smoke.mjs`; `api.*` budgets |
| D3 | slider drag within 33 ms | met | `develop.smoke.mjs`, `perf.smoke.mjs`; `develop.slider_http` |
| D4 | any directory to grid by keyboard | met (daemon, synthetic DNGs) | `import.smoke.mjs`, `journey.smoke.mjs` |
| D5 | plan review/apply; restore; offline root shown, nothing attempted | met | `storage.smoke.mjs`, `backup.smoke.mjs`, `states.smoke.mjs` |
| D6 | JPEG and TIFF with size, quality, colour space | met | `export.smoke.mjs`; `test_export.c` |
| E1 | storage gate, test-roots, budgets | met; test-roots only on local folders | `tests/harness`, `tests/gate/invariants.txt`, `tests/bench/budgets.txt` |
| E2 | visual and interaction pass | met (Chromium only, raw DevTools protocol) | `tests/ui/*.smoke.mjs`, `tests/ui/CHECKLIST.md` |
| E3 | proxies for instant and offline Develop | met | `test_proxy.c`; TestSamplesProxyRoundTrip, TestSamplesDevelopProxy; `proxy.smoke.mjs` (badge) |
| E4 | macOS app; Linux tarball, unit, desktop entry | Linux met; macOS build + non-GUI checks met (GUI walkthrough manual) | `make test-dist`; `make test-macos`, `make test-macos-launcher` (`macos/README.md`) |

## Gates on the final commit

Run one after another on 2026-12-11 (shared machine, load 2–26). The C-only gates ran on a
checkout of `main` (ba3e561); this branch changes no C file. Every other gate ran on this
branch's code (the final commit adds only this file). After the JPEG decoder merged, the rows
that say "re-run" and the 10-minute `fuzz_jpegdec` run were repeated on `main` b3435f4; the other
rows predate it.

| Gate | Result | Duration | Notes |
|---|---|---|---|
| `make build test` | pass | 95 s | re-run on `main` b3435f4 (with the JPEG decoder), fresh worktree build included; 64 s on the code before it |
| `make core-asan` | pass | 100 s | on `main`'s C core |
| `make core-asan-go` | pass | 71 s | after the fix; the first run failed in `TestProxyDamagedOrStaleIsReplaced` (test race, fixed on this branch; see below) |
| `make core-tsan` | pass | 187 s | on `main`'s C core |
| `make core-neon-check`, `make core-neon-emul` | pass | 1 s, 3 s | aarch64 compile and the C model of the intrinsics; no arm64 CPU |
| `make fuzz FUZZ_SECONDS=10` | pass | 199 s | re-run on `main` b3435f4: 10 targets (with `fuzz_jpegdec`), 10 s each |
| fuzz 10 min per target (A1, PLAN 7.6) | pass | 30 min | 2026-12-11 on `main` 7e6bb1a: the 9 `make fuzz` binaries (ASan + UBSan) run directly, 600 s each, three at a time under `nice`, seeds from `core/tests/corpus/`; no crash, leak, timeout or sanitizer report. Executions / final coverage / corpus: base 469,954 / 2077 / 1083; container 5,977,579 / 1850 / 1137; decode 2,372,959 / 1790 / 1516; lens 37,330 / 2055 / 682; lj92 301,475 / 1500 / 1203; params 69,344,350 / 486 / 516; proxy 347,452 / 1285 / 427; render 3,254,972 / 1316 / 1204; tiffrgb 91,058 / 1503 / 865 |
| fuzz 10 min, `fuzz_jpegdec` (A1, PLAN 7.6) | pass | 600 s | 2026-12-11 on `main` b3435f4: the `make fuzz` binary (ASan + UBSan) run directly, alone, seeds from `core/tests/corpus/fuzz_jpegdec/` (13 files), grown corpus and artifacts in a scratch directory outside the repository; no crash, leak, timeout or sanitizer report. Executions / final coverage / corpus: jpegdec 730,025 / 484 / 563 |
| `make test-ui` | pass | 278 s | 322 checks, including the new `proxy.smoke.mjs` |
| `make test-samples STRICT=1` | pass | 233 s | against the shared goldens, none rewritten |
| `make storage-gate` | pass | 115 s | 2338 cases in 24 tests, every invariant covered (seed 5227332837227842656), scratch peak 3.6 GiB |
| `make bench-gate` | pass | 348 s | re-run alone on `main` b3435f4 (load 2.1 before, 1.8 after): every row enforced or report, none expected-fail; all 26 enforced budgets met; `import.renditions_q2` 160 ms (budget 250 ms; reps 160/172/172) |
| `make test-dist` | pass | 32 s | |
| `make test-import-drive OKPHOTOS_DRIVE=/mnt/Arunoda002` | pass | 8 min 25 s (test 486 s) | 2026-12-11 on `main` 7e6bb1a, run alone: 5 folders, 1,568 files imported, 90.0 GB in 7 min 56 s (189 MB/s). Damaged folder: 848 files, 62.1 GB (the earlier "732 files" was its import count), 732 imported, 121 flagged (116 empty, 5 truncated), 119 intact twins imported, 0 failed, a second scan adds nothing; Q2 74, A7C II 263, RX100 VII 49, A7 IV film scans 450 (+1 damaged) files, 0 failed. Drive `ro` before and after (`findmnt`), its listing unchanged; scratch library under `~/data` removed |
| `make test-roots` | not run | – | needs the owner's three directories (below) |
| `make test-macos`, `make macos-app` | pass | ~20 s | verified on macOS arm64 (bundle, icons, system dylibs, ad-hoc signature, AppKit status button, relocated daemon + helper lifecycle); interactive GUI clicks not run |

## Budgets not enforced (`tests/bench/budgets.txt`)

- No row is `expected-fail` any more. `import.renditions_q2` (250 ms: thumbnail + 2048 px
  preview from a 47 MP embedded JPEG) is **enforced** and measures 161–174 ms on one thread (640–670 ms
  through `image/jpeg`, the only path before): the core's JPEG decoder (`okp_jpeg_decode`,
  docs/PIPELINE.md 13.1) decodes the frame at 1/4 size in the DCT domain. Real previews of the
  sample set take 66 ms (Q2), 75 ms (A7C II), 107 ms (A7 IV) and 29 ms (RX100 VII) on a quiet
  machine. Progressive, arithmetic-coded, 12-bit, CMYK and RGB JPEGs still go through Go's
  `image/jpeg` at the old speed (no file of the sample set is one).
- 23 rows are `report` (no PLAN target; recorded for trends): `api.deep_page_p50`,
  `api.ids_p50`, `api.marks_1000_p50`, `api.status_p50`, the one-thread and scalar variants of
  decode/base/export, viewport and all-tile timings, `base.q2_proxy_write_mt`,
  `export.tiff16_47mp`, `jpeg.resize_47mp_preview`, `jpeg.encode_preview`, `backup.run_100k`,
  `backup.restore_100k`.
- The `decode.*` and `develop.open_first_frame` rows time synthetic Q2 / A7C II files; the
  comment "synthetic preview base until WP-A4" on `develop.open_first_frame` is out of date.

## Open items and known limits

- **A2b on real files**: no camera-written lossless JPEG DNG, uncompressed ARW or Sony lossless
  file exists; put them in `$OKPHOTOS_SAMPLES/extra/` and run `make test-samples` (SAMPLES.md).
- **Sony M/S reduced-size raws** are not decoded (`OKP_E_UNSUPPORTED`, core/src/decode/arw_lossless.c).
- **macOS**: the browser-based daemon, CLI, NEON kernels, Metal export, and menu bar app build/non-GUI checks (`make macos-app`, `make test-macos`, `make test-macos-launcher`) have been verified on Apple Silicon. Interactive GUI clicks on the live status bar menu remain manual (`macos/README.md`).
- **UI tests** run in headless Chromium only (no Safari, Firefox, HiDPI, touch); some rows of
  tests/ui/CHECKLIST.md are checked by hand.
- **RCD lateral CA**: 0.156 px of lateral CA remains at scale 1 (0.045 px with MHC), bounded by
  `RCD_CA_TOL`; the cure is moving CA correction before the demosaic (PIPELINE.md 21). RCD also
  loses 2.6 dB above 0.8 Nyquist and 2–5 % acutance on real samples (bounded).
- **Sony vignetting** table is read but not applied (PIPELINE.md, `TestSamplesLensVignette`
  reports only).
- **Stage 9** sample-set measurements are not in the repository; its in-tree tests are synthetic.
- **Import 65 GB with 30 GB free** is tested scaled down to megabytes, not with real sizes.
- **Fuzzing**: each of the 10 targets ran 10 minutes clean on 2026-12-11 (A1; gate table; the
  tenth, `fuzz_jpegdec`, on `main` b3435f4); `make fuzz` runs them one after another (100 min at
  `FUZZ_SECONDS=600`). `make ci` has no fuzz,
  sanitizer or NEON step.
- **Drive import** (B5): the slice import passed on 2026-12-11 (121 flagged, 119 twins). It
  covers one folder per body, not the whole drive, and imports into a stand-in store, not the
  daemon's storage roots.
- **Import phase `store`**: the daemon now sends it once every file is copied and handed off
  (`TestImportEventPhases`). The import job does not wait for the store operations, so on the
  daemon the phase lasts only until the import is marked done.
- `TestProxyDamagedOrStaleIsReplaced` (internal/develop), long noted as a load flake, was a test
  race: a render answers before its handler drops its base reference, so the test helper's single
  eviction after close missed the base and the reopen reused it without reading the original
  (5 of 40 runs on a quiet machine). The helper now waits for the bases to go; 60 of 60 pass.

## Needed from the owner (PLAN 13)

1. **Three directory paths**: working, picked and backup. Then run
   `make test-roots OKPHOTOS_TEST_ROOTS=/path/working,/path/picked,/path/backup` (scratch
   folders on the same mounts are enough; it works only inside an `okphotos-test-<id>/` folder
   it creates and removes, and refuses without the paths).
2. **Where STATE and CACHE go.** The daemon's defaults are `~/.local/share/okphotos` and
   `~/.cache/okphotos` (on `/`, 31 GB free); the plan assumes `~/data/okphotos/state` and
   `~/data/okphotos/cache`. Start with
   `make run STATE=~/data/okphotos/state CACHE=~/data/okphotos/cache` (or set `OKPHOTOS_STATE` /
   `OKPHOTOS_CACHE` in `~/.config/okphotos/okphotos.env` for the installed systemd unit).
3. First real use: in the UI, Settings → the three folders (each gets its marker), then Import
   → a card or folder → Import; then Storage → plan → apply, and Backup → back up now.
4. Not blocking: `Arunoda001` (most A7 IV photos) when those are imported; a look at the damaged
   files in `Q2/2020-bass-bridges-nov-2026` and `Q2/2016-secret-events-aug-2026`;
   `~/data/okphotos-samples/lightroom/` (466 MB) can be deleted.
5. Camera files in the A2b formats, if a camera setting ever produces them (above).
