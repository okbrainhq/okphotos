# JPEG exports: Metal on macOS and CUDA on Linux

## macOS

Run `make run` with the Apple command line tools and Go installed. Open
<http://127.0.0.1:8780/> in a browser. No desktop launcher or separate shader
bundle is needed. `make build` and `make run` include Metal by default on Darwin;
`make METAL=0 run` builds the CPU-only variant. To force CPU without rebuilding,
use `OKPHOTOS_EXPORT_GPU=0 make run` or disable acceleration in Export.

The daemon and CLI share the same core. The Metal adapter embeds `warp.metal`
and creates the compute pipeline and command queue once on demand. Each export
uses up to 12 shared buffers (3.25 MiB per active slot); buffers do not grow
with image size. The CPU computes XY with the same double-precision radial LUT
interpolation as the reference. Metal samples the 4×4 neighbourhood per channel
with explicit cubic weights, clamped edges and the highlight limiter. Fast math
and contraction are off. Only successful commands publish pixels or count as GPU
tiles. If a slot is busy or a tile exceeds its bounds it is handled on CPU.
A missing device, shader compile failure or failed command also falls back to CPU.

## Linux

The default build is CPU-only. On x86-64 Linux, `make CUDA=1 build` builds the daemon
and CLI with an optional CUDA backend. Build with Clang (NVPTX enabled, `clang++`
or set `CUDA_CLANG`) and `xxd`. The build embeds PTX targeting sm_80. No CUDA
Toolkit, nvcc or third-party JPEG library is used. The driver (`libcuda.so.1`)
is loaded on demand, using the first visible CUDA device. Keep `CUDA=1` on later
make invocations for that build. Set `OKPHOTOS_EXPORT_GPU=0` before starting the
process to force CPU even in a CUDA build. Restart the daemon only when changing the environment override or build.

## Checking the backend (either platform)

For an A/B comparison use **Export → JPEG → Use GPU acceleration**. The choice applies
per job and is remembered. If the backend is unavailable the control is disabled.
Compare the same RAW edits and output settings, with lens correction active and
**Keep both** selected. Embedded JPEG copies do not test the renderer. The result
shows elapsed job time and actual GPU-assisted, CPU-only and copied counts.
Opening the dialog probes the backend, so startup cost may precede the timed job.

```sh
# On Linux add CUDA=1 to the make command.
make -j8 build build/core-tests/test_lens build/core-tests/bench_export
OKPHOTOS_TEST_REQUIRE_GPU=1 build/core-tests/test_lens
build/core-tests/bench_export --check-gpu
# Optional: replace the synthetic example with local warped RAW samples.
build/core-tests/bench_export --check-gpu "$DNG1" "$DNG2"
```

`--check-gpu` runs one CPU and five GPU exports per image. It fails on silent
fallback to CPU-only or any JPEG byte mismatch. The first GPU run in a process
includes driver startup; compare subsequent runs separately. The default benchmark
still measures best-of-three. `test_lens` checks exact float bytes before JPEG
encoding on 34 small windows when the backend is available. The require flag
makes a missing backend an error; normally a CPU-only test run needs no GPU.

## Batch exports (`POST /api/export`)

The job keeps the current original and **one** lookahead on machines with at
least 8 GiB RAM and two Go execution slots. Both opens can be in flight, but
only the ordered consumer renders, encodes and writes. This keeps the LAN busy
without multiplying the core's threaded CPU work, full-resolution bases or
Metal submissions per job. The usual Develop render pool still applies. Smaller
or unknown memory budgets use serial opens. On an originals-cache capacity
failure the job releases the lookahead and retries serially. Cancellation stops
job-owned opens, not shared Develop opens, and drains pins and temporary files.
Progress and results follow request order, not acquisition completion order.
The camera JPEG eligibility rules, privacy filters, render options and CPU
fallback are unchanged.

Overlapping jobs share a case-folded directory index, including through aliases.
Names are consumed only on successful publication. `suffix` tries `-2`, `-3`, …;
`skip` leaves an occupied name alone. `replace` can replace a unique existing
name from the initial scan, retaining its spelling. Further collisions with
batch outputs, ambiguous spellings or newly arrived files get a suffix instead
of overwriting another photo. New names use exclusive rename on macOS or an
atomic hard link; unsupported destinations fail rather than risk a clobber.

**Local M4 check (10 cores, 16 GiB):** `BenchmarkExportBatch` exports eight
1800×1200 synthetic JPEGs per job to the internal SSD, with 40 ms injected per
original. Median of three runs of three jobs each: **544 ms serial → 283 ms
pipelined** per job (1.92×). This measures overlap, not OkDisk throughput or
Metal acceleration. With the same Go/CGO environment as `make test-go`:

```sh
go test ./internal/develop -run '^$' -bench '^BenchmarkExportBatch$' -benchtime=3x -count=3
go test -race ./internal/develop
```

## Scope and measurements

Only stage 5 of a JPEG export's private scale-1 base is accelerated. The backend
is selected for at least 4 MP before output resizing, radial per-plane RGB warps,
no tangential terms and no stage-5 radial gain. CPU still computes the exact
source window, demosaics, applies the colour pipeline and encodes JPEG. TIFF
exports and slider rendering do not invoke either GPU backend. All builds reduce the window's
coordinate extrema before flooring and skip per-tap clamps for interior pixels.

### Apple M4 (arm64)

`bench_export --check-gpu`, synthetic 47 MP Q2 DNG with warp, JPEG q90 4:2:0,
10 CPU threads. One run measured 539 ms CPU, 406 ms first Metal export, and
386–400 ms on the next four. Each of the five exports used 726 GPU tiles and
matched the CPU JPEG byte for byte. An isolated import through `okphotosd` and
`POST /api/export` also produced identical JPEGs with acceleration off and on,
reporting 0 and 1 GPU-assisted outputs respectively. This is a synthetic image,
not a measurement of files from an SD card. Use the command above with local
DNGs to test camera originals; no output file is written by the benchmark.

### Linux CUDA

On the Linux test machine (RTX 5060 Laptop GPU, 24 CPU threads), three real 8368 x 5584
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
