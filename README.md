# OKPhotos

Build, test and run entry points are in the root `Makefile` (its header lists every target);
the plan is `PLAN.md`, the gates `docs/GATES.md`.

## Backends: `make build BACKEND=go|c` (Linux)

OKPhotos keeps two daemons, both supported:

| `BACKEND` | Builds | Own output | Needs |
|---|---|---|---|
| `go` (default, also when unset) | C core, Go daemon, tools - exactly as plain `make build` | `build/okphotosd` | Go 1.22+, no SDK |
| `c` | C core + the existing `make native` target; never runs Go | `build/okphotos-native` | OkCore 0.4.1 SDK |

```
make build                                  # = BACKEND=go
make build BACKEND=c OKCORE_SDK=$PWD/build/okcore-0.4.1
make -C /path/to/okcore/build/sdk fetch DEST=$PWD/build/okcore-0.4.1   # SDK, offline copy
```

- On Linux every successful build also points **`build/selected/okphotosd`** at the backend
  it just built (relative symlink, replaced atomically). Each backend's own output stays where
  it was; switching needs no `make clean`.
- A failed build exits non-zero and leaves `build/selected/okphotosd` unchanged; nothing falls
  back to an older binary of the requested backend. If `build/selected` is a symlink or
  `build/selected/okphotosd` is a real file, the build refuses and changes neither.
- Empty or unknown `BACKEND` (only `go` and `c`, case-sensitive) is an error before anything
  builds. `BACKEND=c` is for `make build` only and Linux only; macOS is unchanged.
- No build runs a daemon or touches `var/` or a native root. The C SDK is pinned and checked
  as described in `native/README.md`.

`make test-backend` (alias `make test-backend-switch`; opt-in, not in `make test`/`ci`) runs `tests/backend/switch.sh`:
go -> c -> go -> plain `make` in `build/backend-switch` without cleaning, with a trapped `go`
shim for the C builds, a failed C build, invalid values, `make -j4`, and the two refusals.

## Running either backend (Linux): one command

```
make run                                             # okphotosd (Go, the default), var/state, var/cache, port 8780
make run BACKEND=c OKCORE_SDK=$PWD/build/okcore-0.4.1   # the Go-free C daemon, the same STATE/CACHE/PORT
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
- **No migration by C.** The C daemon opens only a catalog with exactly its migrations; an older
  catalog is refused untouched (open it once with its okphotosd release). It never adopts files
  it does not know.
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
- **Restore with C needs one more start of C.** The C daemon checks and stages the snapshot but
  never swaps the catalog it is serving: the restore job ends as *not done* ("restart OkPhotos on
  the C backend to install it"), changes are refused (503) and nothing scheduled runs until you
  stop it and run the same `make run BACKEND=c ...` again. That start installs the snapshot and
  keeps the previous catalog as `STATE/catalog/okphotos.db.replaced-*`. Starting Go instead drops
  the staged restore and keeps the current catalog (nothing is lost; restore again).
- **Still Go only.** Rebuilding the catalog from the folders, adopting unknown files as new
  photos, restoring from an okdisk:// backup folder or from a snapshot of another version, and
  upgrades (migrations). C refuses these (503/501) and changes nothing.

`make test-backend-launch` (opt-in, needs Go and the SDK) proves it with `make run` itself:
C first -> Go -> C, Go first -> C -> Go and Go `config_only` -> C creates -> Go, on numeric
127.0.0.1 with a private HOME. The packaged C daemon has the same flags:
`bin/okphotos-native-launch --state DIR --cache DIR [--port N] [--okdisk URI]... [--okdisk-from-config]`
(`native/dist/README`). Details and limits: `native/EXISTING.md`.
