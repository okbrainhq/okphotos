# OKPhotos

Build, test and run entry points are in the root `Makefile` (its header lists every target);
the plan is `PLAN.md`, the gates `docs/GATES.md`.

## Backends: `make build BACKEND=go|c` (Linux and macOS)

OKPhotos keeps two daemons, both supported on Linux and macOS:

| `BACKEND` | Builds | Own output | Needs |
|---|---|---|---|
| unset (default) | Linux: C core, Go daemon, tools. macOS: also builds the dual-backend `build/OKPhotos.app` (bundling both Go `okphotosd` and C `okphotos-native`) | `build/okphotosd` (+ `build/okphotos-native` and `build/OKPhotos.app` on macOS) | Go 1.22+ (macOS default app uses the vendored in-tree OkCore 0.4.2 SDK under `third_party/okcore/<os>-<arch>/`) |
| `go` (explicit) | C core, Go daemon, tools (single-backend Go build; skips dual-backend macOS app) | `build/okphotosd` | Go 1.22+, no SDK |
| `c` (explicit) | C core + the existing `make native` target; never runs Go | `build/okphotos-native` | Vendored in-tree OkCore 0.4.2 SDK (`third_party/okcore/<os>-<arch>/`, pinned in `third_party/okcore/sdk.mk`) |

```
make build                                              # Linux: Go CLI; macOS: Go CLI + dual-backend OKPhotos.app (uses in-tree third_party/okcore/<os>-<arch>/)
make build BACKEND=go                                   # explicit single-backend Go build (no SDK needed)
make build BACKEND=c                                    # explicit single-backend C build (uses in-tree third_party/okcore/<os>-<arch>/, no Go needed)
# Explicit SDK override (for a verified local SDK copy or unshipped platform):
make build BACKEND=c OKCORE_SDK=/path/to/okcore-sdk
# Other locally built SDKs whose SHA256SUMS differs from third_party/okcore/sdk.mk:
SHA=$( (sha256sum < /path/to/okcore-sdk/SHA256SUMS 2>/dev/null || shasum -a 256 < /path/to/okcore-sdk/SHA256SUMS) | cut -c1-64 )
make build BACKEND=c OKCORE_SDK=/path/to/okcore-sdk NATIVE_SDK_SHA256="$SHA"
```

- Every successful build also points **`build/selected/okphotosd`** at the backend
  it just built (relative symlink, replaced atomically; plain `make build` still selects Go for
  the CLI). Each backend's own output stays where it was; switching needs no `make clean`.
- A failed build exits non-zero and leaves `build/selected/okphotosd` unchanged; nothing falls
  back to an older binary of the requested backend. If `build/selected` is a symlink or
  `build/selected/okphotosd` is a real file, the build refuses and changes neither.
- Empty or unknown `BACKEND` (only `go` and `c`, case-sensitive) is an error before anything
  builds. `BACKEND=c` is for `make build` and `make run` only. On macOS, plain `make build` and
  `make macos-app` bundle and ad-hoc sign both Go (`okphotosd`) and C (`okphotos-native`) in
  `build/OKPhotos.app` with a **Backend** menu bar submenu (default Go, persisted per app; see
  `macos/README.md`). Explicit `make build BACKEND=go` and `make build BACKEND=c` build only
  their single backend (no SDK needed for `BACKEND=go`; no Go needed for `BACKEND=c`).
- No build runs a daemon or touches `var/` or a native root. The C SDK defaults to the vendored
  in-tree copy under `third_party/okcore/<os>-<arch>/` and is verified against its pinned
  `SHA256SUMS` digest in `third_party/okcore/sdk.mk` before checking all files or executing
  anything (`third_party/okcore/README.md`, `native/README.md`; Linux packaging targets `make dist`
  and `make native-dist` remain Linux-only).

`make test-backend` (alias `make test-backend-switch`; opt-in, not in `make test`/`ci`) runs `tests/backend/switch.sh`:
go -> c -> go -> plain `make` in `build/backend-switch` without cleaning, with a trapped `go`
shim for the C builds, a failed C build, invalid values, `make -j4`, and the two refusals.
`make test-sdk` (opt-in) runs `tests/sdk/verify.sh` in an isolated temp clone to verify standalone
in-tree builds, overrides, unknown-platform errors, Go-only independence, and negative tamper checks.

## Running either backend (Linux and macOS): one command

```
make run                                             # okphotosd (Go, the default), var/state, var/cache, port 8780
make run BACKEND=c                                   # the Go-free C daemon (uses in-tree third_party/okcore/<os>-<arch>/), same STATE/CACHE/PORT
make run BACKEND=c STATE=$HOME/okp/state CACHE=$HOME/okp/cache PORT=8781 OKDISK=config
```

`make run` builds the selected backend (as `make build BACKEND=...`) and starts
`build/selected/okphotosd` with the same command line for both:
`--state STATE --cache CACHE --port PORT` (defaults unchanged: `var/state`, `var/cache`, `8780`).
The C daemon (`build/okphotos-native`) accepts okphotosd's flags and spellings (`--state=DIR`,
`-port N`, `--log-requests`), and its build and run never need Go.

- **Same library, either daemon, in turn.** Both use okphotosd's own layout in STATE/CACHE:
  `config.json`, `lock` (flock: never both at once; the second exits 3), `catalog/okphotos.db`,
  `jobs/`, `inbox/`, the CACHE directories. Stop one, start the other; nothing is converted.
- **First start.** A new or empty STATE gets okphotosd's first start from either daemon
  (`config.json` defaults, no library). Settings -> storage folders creates the library ("Create
  the library") or saves the folders only ("Save storage folders only"). The C daemon needs
  explicit STATE and CACHE for this and refuses a non-empty STATE that okphotosd did not make.
- **Upgrades.** Either daemon upgrades a catalog an older release left: okphotosd when it
  opens it, the C daemon at its start, under the same lock, after it checked the catalog
  read-only with zero copy on current-schema WALs (a clean, idle catalog whose migrations are a
  prefix of this release's; the upgrade is made on a private copy, preserves an independent
  pre-upgrade rollback copy `STATE/catalog/okphotos.db.replaced-v*`, and installs in one
  rename). A catalog of a NEWER release, a damaged one, or one with work in progress is refused
  untouched. The C daemon never adopts files it does not know.
- **okdisk:// roots.** okphotosd uses the okdisk roots of `config.json` as before. The C daemon
  opens no network connection unless granted: `OKDISK='okdisk://IP:PORT/Share ...'` (numeric hosts)
  and/or `OKDISK=config` (the okdisk roots `config.json` already holds at start). A folder a
  request names later is never contacted unless a grant covers it. With `BACKEND=go`, OKDISK only
  prints a note. Without a grant the C daemon shows an okdisk folder as offline: its photos keep
  their thumbnails and previews from CACHE, but originals, storage moves and backups to it wait.
- **What C does on that library.** Library, marks and duplicates; thumbnails and previews from
  CACHE, a missing one rendered from the original (inbox, the SSD copy, or a tier folder, checked
  against the catalog's hash before use); import, also "add in place" (on a granted okdisk folder
  too); develop, saved edits, presets and export; storage plans, apply and verify; backups; and
  the schedules you set (apply `scheduled`/`idle`, backup `daily`/`interval`/after apply), which
  run in whichever daemon is started.
- **Restore with C is live.** Backup -> Restore (or a restore on a new STATE, naming the backup
  folder) is installed by the running C daemon: same process, same address, no restart; the job
  ends *done* only when the restored catalog is being served (after verifying the WAL checkpoint
  completed and no `-wal`/`-shm` files remain). The previous catalog is kept as
  `STATE/catalog/okphotos.db.replaced-*`. A snapshot an older release wrote is upgraded on its
  private staged copy first (after its hash, integrity and library were checked, without leaving
  stray rollback copies in `STATE/snapshots/`). A snapshot of
  another library, of a newer release, damaged, or with work in progress is refused and the
  catalog you had keeps being served; if the restore fails after settings were taken from the
  snapshot, the previous catalog AND the previous settings come back. Local and granted
  okdisk:// backup folders.
- **Rebuilding a catalog with C is live too.** Storage -> rebuild reads the working and picked
  folders (local or granted okdisk://) and builds a candidate; installing it is always a second,
  explicit step. With no catalog (lost) it becomes the catalog at once; over an existing catalog
  it needs `"replace": true` and is swapped in by the running daemon (same process, no restart),
  the previous catalog kept as `okphotos.db.replaced-*`. A scan that could not read every file
  never replaces a catalog, and is installed where there is none only with
  `"accept_partial": true`. Nothing in the folders is written.
- **If the C daemon is killed during an install** the next start of C completes or undoes it
  (okphotosd does the same for a restore; an interrupted *rebuild* install is finished only by C,
  and refused if okphotosd changed the catalog in between).
- **Still Go only.** Adopting unknown files as new photos into a served catalog, the
  `rebuild-catalog` command line, and restoring a snapshot written by a newer release. C refuses
  these (503/501) and changes nothing.

`make test-backend-launch` (opt-in, needs Go and the SDK) proves it with `make run` itself:
C first -> Go -> C, Go first -> C -> Go and Go `config_only` -> C creates -> Go, on numeric
127.0.0.1 with a private HOME. The packaged C daemon has the same flags:
`bin/okphotos-native-launch --state DIR --cache DIR [--port N] [--okdisk URI]... [--okdisk-from-config]`
(`native/dist/README`). Details and limits: `native/EXISTING.md` (restore, upgrades),
`native/RECONCILE.md` (rebuild).

The C daemon's own tests (no Go, no network beyond numeric 127.0.0.1, all data generated under
`build/`), and the opt-in ones that run the real okphotosd against the same library:

```
make native-check                                         # native/tests/*.sh, both binaries (uses in-tree third_party/okcore/<os>-<arch>/)
B=$PWD/build/okphotos-native H=$PWD/build/native/okphotos-native-hooks
GOPROXY=off GOTOOLCHAIN=local make daemon                 # build/okphotosd, for the two below
BIN=$B HOOKS_BIN=$H bash native/compat/state/restore.sh   # live restore; also a snapshot an older okphotosd wrote
BIN=$B HOOKS_BIN=$H bash native/compat/state/rebuild.sh   # live rebuild install; okphotosd's rebuild as the oracle
```
