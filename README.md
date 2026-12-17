# OKPhotos

Build, test and run entry points are in the root `Makefile` (its header lists every target);
the architecture plan is `PLAN.md`, and the verification gates are in `docs/GATES.md`.

OKPhotos uses the native C backend (`build/okphotos-native` on the vendored OkCore 0.4.2 SDK,
linked with `libokphoto`, system SQLite, zlib, libcurl, and POSIX threads — plus Metal/Foundation
on macOS). No Go toolchain is required for building, running, testing, or packaging OKPhotos.

## Building

| Command | Builds | Outputs |
|---|---|---|
| `make build` | C core + native C daemon (+ signed macOS menu bar app on macOS) | `build/libokphoto.a`, `build/okphotoctl`, `build/okphotos-native` (+ `build/OKPhotos.app` on macOS) |
| `make native` | C core library + native C daemon | `build/okphotos-native` |
| `make core` | C imaging core library + standalone CLI | `build/libokphoto.a`, `build/okphotoctl` |
| `make macos-app` | macOS menu bar app (macOS only; also included in `make build`) | `build/OKPhotos.app` |
| `make dist` | Linux release tarball with systemd user unit and desktop entry (Linux only) | `build/dist/okphotos-<version>-linux-<arch>.tar.gz` |
| `make native-dist` | Standalone offline Linux x86_64 tarball (`native/dist/README`) | `build/okphotos-native-linux-x86_64.tar.gz` |

```sh
make build                                              # Linux: core + okphotos-native; macOS: core + okphotos-native + OKPhotos.app
make native                                             # build/okphotos-native only (uses vendored third_party/okcore/<os>-<arch>/)
# Explicit SDK override (for a verified local SDK copy or unshipped platform):
make native OKCORE_SDK=/path/to/okcore-sdk
# Locally built SDK whose SHA256SUMS differs from third_party/okcore/sdk.mk:
SHA=$( (sha256sum < /path/to/okcore-sdk/SHA256SUMS 2>/dev/null || shasum -a 256 < /path/to/okcore-sdk/SHA256SUMS) | cut -c1-64 )
make native OKCORE_SDK=/path/to/okcore-sdk NATIVE_SDK_SHA256="$SHA"
```

- The OkCore 0.4.2 SDK defaults to the vendored in-tree tree under
  `third_party/okcore/<os>-<arch>/` and is verified against its pinned `SHA256SUMS` digest in
  `third_party/okcore/sdk.mk` before checking every file or executing anything from the SDK
  (`third_party/okcore/README.md`, `native/README.md`).
- No build runs a daemon or touches `var/` or a native root.

## Running

```sh
make run                                             # build/okphotos-native on http://127.0.0.1:8780/, STATE=var/state, CACHE=var/cache
make run STATE=$HOME/okp/state CACHE=$HOME/okp/cache PORT=8781 OKDISK=config
```

`make run` builds the C core and `build/okphotos-native` and launches it with:
`--state STATE --cache CACHE --port PORT` (defaults: `var/state`, `var/cache`, `8780`).
Legacy flag spellings (`-state DIR`, `--state=DIR`, `--log-requests`) remain accepted.

- **Library format and compatibility.** `okphotos-native` serves the standard OKPhotos
  `STATE`/`CACHE` layout in place (`config.json`, `lock`, `catalog/okphotos.db`, `jobs/`,
  `inbox/`, `snapshots/`, and `CACHE/{thumbs,previews,originals,proxies,embedded,tmp}`),
  preserving full compatibility with existing user libraries and data formats.
- **First start.** A new or empty `STATE` (with explicit `--cache`) creates `config.json` with
  defaults and starts with `"library": null`. Use Settings -> Storage folders to create the
  library ("Create the library") or save the folders only ("Save storage folders only"). A
  non-empty unknown directory is refused untouched.
- **Schema upgrades.** Older catalog schemas (contiguous prefix of `internal/catalog/migrations/*.sql`)
  are validated read-only under `STATE/lock`, upgraded transactionally on a private scratch copy,
  preserve a durable `STATE/catalog/okphotos.db.replaced-v*` rollback copy, and install atomically.
  Newer, damaged, or mid-work catalogs are refused untouched.
- **`okdisk://` roots.** Standalone CLI runs open no network connections unless explicitly granted:
  `OKDISK='okdisk://IP:PORT/Share ...'` (numeric hosts) and/or `OKDISK=config` (numeric-IP
  `okdisk://` roots already saved in `STATE/config.json`). On macOS, `OKPhotos.app` uses
  `--okdisk-mac-app` with a per-launch capability pipe so saved roots and Settings saves work
  seamlessly (`macos/README.md`, `native/EXISTING.md`).
- **Live restore & rebuild.** Both `Backup -> Restore` (including older-schema snapshots) and
  `Storage -> Rebuild` install live in the running daemon (same process and endpoint, no restart),
  keeping the previous catalog as `STATE/catalog/okphotos.db.replaced-*` with crash-safe recovery
  at next start (`native/EXISTING.md`, `native/RECONCILE.md`).
- **Isolated native roots.** `make native-init ROOT=DIR` and `make native-run` create and serve
  self-contained `--root DIR` trees for isolated testing (`native/README.md`).

## Testing and verification

```sh
make test                 # C core unit tests (core-test) + native daemon suite (native-check)
make test-sdk             # isolated clone, override, unknown-platform & negative tamper checks
make test-ui              # UI unit tests + headless Chromium passes against build/okphotos-native
make bench-gate           # C core performance budgets (tests/bench/budgets.txt)
make test-macos           # macOS: bundle, icon, menu and launcher checks (macos/)
make test-dist            # Linux: reproducible tarball, install, systemd-style run, uninstall
make ci                   # full suite with summary (tests/ci.sh)
```

Additional C core checks: `make core-asan`, `make core-tsan`, `make core-neon-check`,
`make core-neon-emul`, `make fuzz`, `make bench`, and `sh native/compat/events/run.sh` (wire
layer unit + HTTP/SSE tests).
