# OKPhotos gates

How the checks of PLAN.md section 10 run, what each one proves, and what it needs. WP-E1 wrote
the harness (`tests/harness`, the command `build/okharness`); the tests it runs belong to their
packages. The Makefile header lists every target; this file explains the gates.

| Target | Runs | Needs | Fails when |
|---|---|---|---|
| `make test` | C unit tests, `go vet`, `go test ./...` (quick baseline; samples of the matrices) | nothing | any test fails |
| `make storage-gate` | every `TestGate*` in the module and the invariant tests of `tests/gate/invariants.txt`, with `OKPHOTOS_GATE=1` | nothing | a test fails or is skipped; zero cases ran; an invariant of PLAN 6.12 has no passing test; a crash kind or fault class of PLAN 10 is missing; scratch over its limit |
| `make test-roots` | the root rules and the storage/backup scenario on three real directories (`tests/roots`, `internal/fsx TestRoots*`) | the owner's three directories | a required rule or the scenario fails; it **refuses** (exit 2) when the directories are not given |
| `make bench-gate` | the benchmarks of `tests/bench/budgets.txt` | nothing | an `enforced` budget is over its target after re-measuring, or could not be measured |
| `make test-dist` | the Linux tarball built twice (byte-identical), installed into a scratch prefix, the installed daemon run as its systemd user unit would run it (import through the bundled `okphotoctl`, `SIGTERM` within `TimeoutStopSec`), uninstalled (`packaging/test-dist.sh`, WP-E4) | Linux (SKIPPED on macOS, where `make test-macos` checks the app) | the tarballs differ; a library other than glibc or SQLite is linked; the unit or desktop entry does not validate; the daemon does not start, import, or stop cleanly in time; uninstall leaves the prefix different from before the install |
| `make ci` | build, test, storage-gate, bench-gate, test-ui, test-samples, test-roots, test-dist, then one summary (`tests/ci.sh`) | nothing (steps that need input are SKIPPED) | any step fails |

Every target prints a summary at the end and keeps the raw `go test -json` stream (or the
benchmark log) in `build/gate/`; `make ci` keeps each step's output in `build/ci/<step>.log`.

## Scratch space and interrupts (all three harness targets)

- Scratch goes to a directory of its own, `<GATE_SCRATCH>/<target>-<time>-<pid>-…/`, with
  `GATE_SCRATCH` defaulting to `~/data/okphotos-scratch` where `~/data` exists (here: the SSD;
  `/` and the `/tmp` tmpfs are small) and to `$TMPDIR/okphotos-scratch` elsewhere (macOS).
  `TMPDIR` of every test points into it, so `t.TempDir()`, `os.MkdirTemp("")`, the worker
  processes and `go test`'s own build directory all land there.
- Before the run the free space there is checked (`GATE_MIN_FREE`, default 6G for the storage
  gate, which peaks near 4 GB on 24 CPUs; 2G for test-roots; 4G for bench-gate). During the run
  its size is sampled every 2 s; over `GATE_MAX_SCRATCH` (default 8G) the tests are stopped and
  the gate fails. The peak is printed.
- The directory is removed on success, on failure, and on SIGINT/SIGTERM/SIGHUP: `go test` runs
  in a process group of its own and the whole group (test binaries and the worker processes
  they started) is SIGKILLed first. A run that was itself SIGKILLed cannot clean up; the next
  run removes every scratch directory whose owner process is gone (it prints what it removed).

## `make storage-gate`

Variables: `GATE_SEED` (replay a run; printed at the start and the end), `GATE_RUN` (a `-run`
pattern to narrow the run while debugging; the coverage check then fails on purpose),
`GATE_TIMEOUT` (default 60m), `GATE_BUDGET` (default 15m; over it the report says so, and
`GATE_BUDGET_STRICT=1` makes that a failure), `GATE_E2E_CASES` (default 64), `GATE_SCRATCH`,
`GATE_MIN_FREE`, `GATE_MAX_SCRATCH`.

The seed is passed to `go test -shuffle` (test order) and to the tests as `OKPHOTOS_GATE_SEED`
(the seeded kill points of `tests/gate TestGateEndToEnd`).

What runs, and the invariants each test covers, is `tests/gate/invariants.txt`:

| | Invariant (PLAN 6.12) | Tests |
|---|---|---|
| I1 | every asset has a hash-verified copy | storage `TestGateCrashMatrix`, `…Concurrent`, `…EmptyTrash`, `TestGateFaultMatrix`; `tests/gate TestGateEndToEnd` |
| I2 | a source is deleted only after verify and a durable commit | the same |
| I3 | kill at any step + restart converges to the planned state | the same |
| I4 | originals never modified in place; no append/update/mmap | the matrices (inode and hash checks); fsx `TestOpenFlags`, `TestPutNeverVisibleBeforeComplete`, `TestLintRootPathsStayInFsx`; `TestGateEndToEnd` |
| I5 | eviction never removes inbox files or pinned entries | cache `TestConcurrentLoadCapsAndPins`, `TestPinsBlockEviction`, `TestAdoptNoRoom` |
| I6 | a manifest never names a missing or partial snapshot | backup `TestGateI6Kill`, `TestGateI6Faults`; `TestGateEndToEnd` |
| I7 | `want_tier = picked` exactly when picked and not damaged | catalog `TestI7Property` |
| I8 | nothing is written under a root without its marker | `TestGateCrashMatrix` (offline restart), `TestGateFaultMatrix` (marker faults); fsx `TestMarkerMissingOrForeignBlocksEverything`, `TestMarkerVanishesMidPut` |
| SRC | an import source is never written | ingest `TestImportEndToEnd`, `TestResumeAfterSIGKILL`; `TestGateEndToEnd` |
| BR | backup/restore round trip (PLAN 10) | backup `TestGateRestoreKill`, `TestRoundTripRestoresIdenticalCatalogUnderWrites`; `TestGateEndToEnd` |

The summary also checks the PLAN 10 lists: kill points in every operation kind (store,
promote, demote, move, sidecar_put, trash) and fault-matrix cases of every fault (EIO, ENOSPC,
short write, hang, marker vanishes, write lost after a clean close, rename refused).

Cases: a matrix test counts the cases its report names ("crash matrix: 896 kill points", "fault
matrix: 558 cases"), a test with subtests counts the passed subtests, a test may declare
`GATE-CASES: <n>` in its log, any other passing test counts 1. A gate test that passed with zero
cases fails the gate, and so does a run where nothing ran at all.

Adding a gate test: name it `TestGate*`, skip unless `OKPHOTOS_GATE=1`, and either add a
`cover` line to `tests/gate/invariants.txt` or log `GATE-COVERS: I1 I3` from the test. It runs
without either; the summary lists it as unmapped until it says what it covers.

`tests/gate TestGateEndToEnd` (WP-E1) is the one cross-package scenario: the real import
(`internal/ingest`), engine (`internal/storage`) and backup (`internal/backup`) in one worker
process, which imports 12 files (a duplicate and an empty one among them), picks, stars, labels
and edits, applies, backs up, unpicks (demotion), trashes and moves, applies and backs up
again. A clean traced run lists every executor step and every root step of all three roots; the
seed picks 64 kill points among them (an fsx step before or after, an executor step, or the
Nth imported file), half of the cases are killed a second time in the restarted life. After
each kill I1, I2, I4, I6 and the source are checked; after the last restart I1, I2, I3 (and
the planned end state), I6 with a manifest of the final catalog, a restore of it on a new
install compared asset by asset, and the source unchanged.

## `make test-roots`

The owner gives three existing, writable, non-overlapping directories (PLAN 13: scratch
folders on the real mounts are enough), as
`OKPHOTOS_TEST_ROOTS=/path/working,/path/picked,/path/backup`, or as
`OKPHOTOS_TEST_ROOT_WORKING`, `…_PICKED`, `…_BACKUP`, or in a file named by
`OKPHOTOS_TEST_ROOTS_FILE` with lines `working = /path`. Without them the target refuses with
exit 2 and prints these lines.

The harness creates `okphotos-test-<random>/` in each directory, runs the tests only below it
(one package at a time), removes it at the end (and on interrupt), and checks that every other
entry of the three directories has the name, type, size and mtime it had before. STATE and
CACHE stay in the local scratch directory.

It prints one table per root with the rules of PLAN 2.2 and 6.4. PASS/FAIL rules are the ones
OKPhotos depends on: a missing marker blocks writes (I8); a write is invisible under its final
name until complete; write, fsync, close, rename, read back gives the whole file at once; `fsync`
and `close` report errors; exclusive create; rename never replaces and works inside the root;
names that differ only by case collide; a failed write leaves nothing; remove; the longest time
without progress (one 1 MiB block) stays well under the 30 s watchdog. INFO lines record what
the design does not depend on: throughput, directory fsync, case sensitivity, how precisely
mtime is kept, the free-space figure, and whether a rename across roots is refused (EXDEV) or
allowed. Then the fsx probe (`TestRootsProbe`, 64 MiB), the fsx flows, the storage scenario
(store, promote, demote, move, sidecar_put, trash, Empty trash, two backups, a restore on a new
install compared asset by asset) and six SIGKILL + restart cases run on those roots.

## `make bench-gate` and the budgets

`tests/bench/budgets.txt` is the one place the performance budgets are written: PLAN 7.7 and
the work packages' "done when" lines. Each line has a target, a unit and a status: `enforced`
(fails the gate when over), `expected-fail:<WP>` (the PLAN target, which the code cannot meet
until that package lands; reported, never failed; when it starts to meet the target the gate
says so and the line should become `enforced`), or `report` (no PLAN target; recorded for
trends). Targets are never loosened to make a line pass.

Probes: `core` (the C benches `core/tests/bench_*.c`), `thumb` (`tests/bench
BenchmarkThumbFromCache`), `import` (`internal/ingest BenchmarkRenditionsQ2`), `develop`
(`internal/develop TestLatency2048`), `catalog` (`internal/catalog TestCatalogPerf100k`),
`api` (`internal/server/libraryapi BenchmarkLatency100k`), `backup` (`internal/backup
TestBackupPerf100k`, opt-in elsewhere through `OKPHOTOS_BACKUP_PERF=1`). `BENCH_ONLY=catalog,core`
runs a subset, `BENCH_REPS` sets the repetitions (default 3), `BENCH_RETRY` the re-measurements
of an enforced budget that is over (default 2).

### Timing noise

This machine is shared; other work loads it. Three things keep that from failing gates while
real regressions still fail them:

1. **Best of repetitions.** Each probe runs `BENCH_REPS` times; each repetition is itself a
   median (the catalog: 7 runs per query; the API: 20 to 50 requests) or a best-of (the C
   benches). The gate compares the best repetition with the target. Load only ever adds time,
   so the best repetition is the one least disturbed by it; a real regression slows every
   repetition, the best one included, and still fails. The table shows the spread
   (worst / best) so a noisy run is visible.
2. **Confirmation.** An enforced budget that is over is measured `BENCH_RETRY` more times
   before it counts; the load average is logged with every repetition.
3. **Coarse bounds in `make test`.** `TestCatalogPerf100k` asserts three times its budgets in
   `make test` (30 ms a page, 150 ms the facets; `OKPHOTOS_PERF_SLACK` overrides). Its worst
   query takes about 9 ms against the 10 ms budget, so asserting 1x inside `go test ./...`,
   beside every other package and other people's work, failed by 1-20 % whenever the machine
   was busy. The PLAN budgets are enforced by the bench gate instead; `make test` still
   catches a 3x regression (a lost index costs far more), and `TestQueryPlans` checks every
   query plan without timing anything.

## `make ci`

`tests/ci.sh`, plain `sh`. Runs the steps in order; a failed build stops it, any other failure
is recorded and the rest still run. The summary has one line per step: ok, FAILED (with the
log), or SKIPPED (the step needs something that is not there: Node and Chromium for test-ui,
the sample set for test-samples, the owner's directories for test-roots, Linux for test-dist). `STRICT=1` turns
SKIPPED into failures; `CI_STEPS="test storage-gate"` runs a subset.

Not verified yet: macOS (the harness uses only portable system calls, `statfs` and process
groups, and the scripts are POSIX sh), and real network mounts for `make test-roots` (the
owner has not given the directories yet; it was run on three local folders).
