# JPEG exports: CUDA results and Metal handoff

## Linux

The default build is CPU-only. On x86-64 Linux, `make CUDA=1 build` builds the daemon
and CLI with an optional CUDA backend. Build with Clang (NVPTX enabled, `clang++`
or set `CUDA_CLANG`) and `xxd`. The build embeds PTX targeting sm_80. No CUDA
Toolkit, nvcc or third-party JPEG library is used. The driver (`libcuda.so.1`)
is loaded on demand, using the first visible CUDA device. Keep `CUDA=1` on later
make invocations for that build. Set `OKPHOTOS_EXPORT_GPU=0` before starting the
process to force CPU even in a CUDA build. Restart the daemon only when changing the environment override or build.

For an A/B comparison use **Export → JPEG → Use GPU acceleration**. The choice applies
per job and is remembered. If the backend is unavailable the control is disabled.
Compare the same RAW edits and output settings, with lens correction active and
**Keep both** selected. Embedded JPEG copies do not test the renderer. The result
shows elapsed job time and actual GPU-assisted, CPU-only and copied counts.
Opening the dialog probes the backend, so startup cost may precede the timed job.

```sh
make -j8 CUDA=1 build build/core-tests/test_lens build/core-tests/bench_export
OKPHOTOS_TEST_REQUIRE_GPU=1 build/core-tests/test_lens
build/core-tests/bench_export --check-gpu
# Optional: replace the synthetic example with local warped RAW samples.
build/core-tests/bench_export --check-gpu "$DNG1" "$DNG2"
```

`--check-gpu` runs one CPU and five GPU exports per image. It fails on silent
fallback to CPU-only or any JPEG byte mismatch. The first GPU run in a process
includes driver startup; compare subsequent runs separately. The default benchmark
still measures best-of-three. `test_lens` checks exact float bytes before JPEG
encoding on 30 small windows when the backend is available. The require flag
makes a missing backend an error; normally a CPU-only test run needs no GPU.

## Scope and measurements

Only stage 5 of a JPEG export's private scale-1 base is accelerated. The backend
is selected for at least 4 MP before output resizing, radial per-plane RGB warps,
no tangential terms and no stage-5 radial gain. CPU still computes the exact
source window, demosaics, applies the colour pipeline and encodes JPEG. TIFF
exports and slider rendering do not invoke CUDA. All builds reduce the window's
coordinate extrema before flooring and skip per-tap clamps for interior pixels.

On this machine (RTX 5060 Laptop GPU, 24 CPU threads), three real 8368 x 5584
DNG exports, default edits, JPEG q90 4:2:0. Four calls per file per build, in a
single process per build, excluding the first call of each process for the warm
median (11 timings). Measured `okp__export_ex` including rendering, transfers,
encoding, teardown and an in-memory output sink; excludes opening the source,
filesystem writes and application queueing. These are not GPU kernel timings.

| Path | First call | Warm median |
|---|---:|---:|
| Original (a0e3c7f) | 990 ms | 987 ms |
| Optimized CPU | 842 ms | 837 ms |
| Optimized CPU + CUDA | 746 ms | 479 ms |

In a separate `--check-gpu` run, all five JPEGs per file matched the optimized
CPU byte-for-byte on all three files and on the synthetic Q2 with warp, with
726 tiles offloaded per export. A hidden device (`CUDA_VISIBLE_DEVICES=''`)
returned the CPU reference checksum. No private images or identifiers are needed
for the synthetic test. Don't extrapolate this result to files without lens warp.

The driver context and JIT module persist in process. Each export owns its lens
LUT, up to 12 nonblocking streams and bounded staging buffers (12 MiB pinned,
24 MiB device plus LUT, excluding driver costs). A missing driver/device or
unsupported warp runs on CPU. Oversize or padded output tiles stay on CPU.
A failed dispatch discards the staged output, retries the tile on CPU and stops
issuing new GPU work for that export.

## Metal plan (not implemented or measured on macOS)

1. Use a clean native arm64 checkout. Run `make test`, `make test-macos`,
   `make macos-app`, then `make build/core-tests/bench_export` and run
   `build/core-tests/bench_export` for a NEON baseline. Keep Mac results separate
   from Linux. First confirm the app actually builds and tests on this Mac.
2. Use the internal boundary `core/src/geometry/export_gpu.h`. Add a Darwin-only
   Objective-C adapter and Metal compute shader with a build switch and framework
   linkage for both CLI and cgo. Do not build CUDA or change the public ABI.
   Keep the pipeline state cached and use bounded, reusable shared buffers.
3. Preserve CPU double coordinate math: initially refactor `lens_row_coords`
   to generate float XY pairs on CPU, ideally while finding the source window.
   Pass them to Metal alongside packed RGB floats. Use explicit 4x4 taps,
   edge clamps and overshoot limits, not hardware filtering. Disable contraction
   and fast math; check odd sizes, borders, highlights and signed values.
4. Reuse the tile and JPEG parity tests and CPU override. Validate cancellation,
   simultaneous jobs, teardown and command buffer failure. Measure cold and warm
   complete exports, batch throughput and peak memory with Metal enabled and off.
   If dispatch overhead dominates, batch adjacent tiles per command buffer before
   considering more stages. Keep opt-in until output matches and export time
   improves on the actual Mac.

Apple guidance on Metal compute and avoiding copies: [source](https://developer.apple.com/videos/play/tech-talks/10580/).
