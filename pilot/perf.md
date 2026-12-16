# Thumbnail hit path: measurements (2026-12-16, Linux)

What one `/img/thumb/{sha}/{rev}` cache hit costs in `grid.c`, and what was changed. Every
request still runs the catalog lookup (`Q_BY_SHA`, prepared once per connection) and reads the
file; nothing is memoized.

## Changes

- One `openat2(thumbs_fd, "ab/cd/<sha>-<rev>.jpg", O_NOFOLLOW, RESOLVE_BENEATH |
  RESOLVE_NO_SYMLINKS)` + one `fstat` instead of the per-component walk (3 `openat`, 4 `fstat`,
  3 `close`). Same refusals: a symlink anywhere (ELOOP), a non-directory shard (ENOTDIR), a
  non-regular file (EINVAL) are misses. Kernels or seccomp filters without openat2 (ENOSYS/EPERM
  on the first call) fall back to the old walk; `unit` runs every thumbnail through both.
- `conn_put` resets and clears only the statements the request used (was all six).
- Name, tag and `X-OKPhotos-Rev` built with `memcpy` and an integer formatter, not `snprintf`.

Syscalls per hit inside the grid: 11 → 4 (`openat2`, `fstat`, `pread`, `close`).

## In-process (grid_serve only, 294 eligible paths, 100k calls, best of 7)

| | µs/hit |
|---|---|
| before | 2.54–2.71 |
| after | 1.56–1.63 |

## Paired C vs Go (`pilot/compare/run.sh`, 300 assets, 10 rounds × 600 requests)

Three runs each, interleaved (base, after, base, …), load average 1.7–4.6 on 24 CPUs shared
with other workers. Median of the three runs (min–max):

| conc | | C req/s | C p95 ms | C p99 ms | C/Go req/s |
|---|---|---|---|---|---|
| 1 | before | 6896 (5459–8349) | 0.375 (0.273–0.408) | 0.535 (0.456–0.564) | 0.96 (0.92–1.15) |
| 1 | after | 7356 (7260–8048) | 0.331 (0.256–0.333) | 0.467 (0.420–0.495) | 1.04 (1.02–1.16) |
| 4 | before | 17494 (16958–20386) | 0.415 (0.343–0.446) | 0.758 (0.604–0.832) | 1.34 (1.23–1.41) |
| 4 | after | 19792 (18853–20223) | 0.353 (0.320–0.382) | 0.704 (0.641–0.714) | 1.38 (1.34–1.41) |

Caveat: a request takes 80–170 µs end to end, and the grid is now ~1.6 µs of that; the rest is
the OkCore host (accept, worker hand-off, copy of the body, close) and the Node client. The
~1 µs saved cannot explain the differences in the table, which sit inside the run-to-run and
per-round spread (per-round req/s varies about 2×). C-vs-C paired runs of `ok-compare` (new
binary against the old one on the same fixture, 7 pairs, both orders) favoured the new build at
concurrency 4 in 6 of 7 pairs by 0.5–4% (the 7th: −7%), and were mixed at concurrency 1.
Further gains need host changes (main.c, OkCore), outside the grid.
