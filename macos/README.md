# macos/

The OKPhotos macOS menu bar app (WP-E4), modeled on OKDisk's menu bar companion: a small
Objective-C launcher, menu bar status item, icon renderer, bundle script, and non-GUI test suite
bundling both the Go daemon (`okphotosd` + `okphotoctl`) and the C daemon (`okphotos-native`).

## What the app provides

- Menu bar icon (`LSUIElement`, no Dock icon): SF Symbol `camera` (with a drawn template fallback)
  and a live tooltip (`OKPhotos: <status> (<Go|C>)`).
- Bundles and ad-hoc signs both `okphotosd` (Go, default) and `okphotos-native` (C), plus
  `okphotoctl` (for Go), sharing the same `STATE`, `CACHE`, and loopback port (`127.0.0.1:8780`,
  override with `--port N`).
- Menu actions: live status line (`Starting… (Go)`, `Running on port 8780 (Go)`, `Switching to C…`,
  `Stopped (C)`, or failure detail), **Start**, **Stop**, **Open OKPhotos**, **Backend** submenu
  with checkmarked **Go** and **C** items, **Show Service Log**, and **Quit OKPhotos** (waits for
  graceful daemon shutdown, up to 45 s, before exiting).
- **Backend switching:**
  - Defaults to **Go** and persists the chosen backend per app instance in the launcher's private
    folder (`backend`, mode `0600` inside the `0700` launcher directory — never inside daemon
    `STATE` or `config.json`).
  - When the daemon is running (or starting), switching backends asks for confirmation, gracefully
    stops only the app's own daemon (`SIGTERM` + reap + lock/port release) before persisting and
    starting the selected backend, disables overlapping controls to prevent races or duplicate
    daemons, and surfaces stop/persistence/startup failures visibly.
  - When stopped, switching updates the persisted choice and checkmark while keeping the service
    stopped.
- **Shared state and OkDisk security:**
  - Both backends receive explicit `--state STATE --cache CACHE --port PORT`, sharing the library
    in place without destructive migration.
  - When launched by `OKPhotos.app`, `okphotos-native` runs in its Mac-specific launch mode
    (`--okdisk-mac-app`) so existing owner-configured `okdisk://` roots (numeric IPv4/IPv6
    literals and well-validated DNS/mDNS hostnames such as `azero2.local` or `nas.home.arpa`) in
    owner-owned `STATE/config.json` reconnect automatically on launch, restart, and Go↔C backend
    switch without blocking startup when an endpoint is offline.
  - For normal setup or adding/changing `okdisk://` roots from the macOS UI without switching to Go
    or restarting, `OPLauncher` generates a fresh 256-bit random capability per C launch, passes it
    privately to `okphotos-native` over an inherited pipe FD (`--okdisk-roots-cap-fd`, never in
    argv, environment, disk, or logs), and passes it to the local UI only via the **Open OKPhotos**
    URL fragment (`#okphotos-cap=...`), which `app.js` strips immediately via `history.replaceState`
    and `api.js` attaches exclusively to same-origin `PUT /api/storage/roots` saves. Only the
    requested roots from a successful save become authorized (failed saves leave grants unchanged;
    removed roots are revoked immediately).
  - Plain HTTP `PUT /api/storage/roots` requests without the per-launch capability are still
    refused (`400 root_invalid` `not_authorized`) with zero outbound connections.
  - Standalone CLI invocations of `okphotos-native` keep existing CLI policies: default-deny with
    zero outbound connections unless explicitly opted in, and numeric IP literals only for
    `--okdisk` and `--okdisk-from-config`.
  - **macOS Local Network privacy:** `OKPhotos.app` declares `NSLocalNetworkUsageDescription` in
    `Info.plist`. On macOS Sequoia (15+) and newer, if Local Network access is denied for
    `OKPhotos.app` (or when running unsigned/headless CLI binaries outside a permitted app
    session), connections to LAN IP or `.local` OKDisk hosts fail with `No route to host`
    (`EHOSTUNREACH`) / `EPERM` and report an offline root with a pointer to
    **System Settings → Privacy & Security → Local Network**.

| File | What it is |
|---|---|
| `Launcher.m/.h` | Starts and stops the owned daemon: private folder (`0700`, `flock`: one launcher per folder), `service.log` (`0600`), loopback port check, ownership + `GET /` readiness check, `SIGTERM` then `SIGKILL` after stop grace, dedicated message for exit status 3 (another daemon holds `STATE`). |
| `MenuApp.m/.h` | `OPMenuController` and `OPMenuApp`: status item, **Start**, **Stop**, **Open OKPhotos**, **Backend** (`Go`/`C`) submenu with restart confirmation, race/duplicate guards, visible error reporting, **Show Service Log**, and **Quit OKPhotos**; 120 s start grace, 45 s stop grace. |
| `MenuStatus.m/.h` | Monochrome menu bar template icon (SF Symbol `camera` with drawn fallback), tooltip and accessibility label. |
| `AppConfig.m/.h` | Launch arguments (`--port N`, `--state-root DIR`), `OPBackend` helpers, and atomic private `backend` preference persistence (`0600`, `O_NOFOLLOW`). |
| `PhotosConfig.m` | Resolves bundled `okphotosd`, `okphotos-native`, and `okphotoctl`, sets `OKPHOTOS_CTL`, picks default macOS folders or `--state-root` layout, and builds backend-specific commands. |
| `PhotosApp.m` | `main` entry point. |
| `assets/render-icon.m` | Core Graphics generator for `OKPhotos.icns` (all 10 size/scale variants). |
| `bundle.sh` | Assembles `OKPhotos.app` with all four binaries, enforces system-only dylibs via `otool -L`, signs helpers and bundle ad hoc, validates plist and deep signature. |
| `tests/` | AppKit status-button, Backend submenu and persistence checks, static bundle/icon/dylib/signature check, and launcher/switching lifecycle checks (stand-ins and real relocated dual-backend bundle). |
| `macos.mk` | Make targets included by the root `Makefile`. |

## Build and run from `main`

Prerequisites on macOS 11+: Xcode Command Line Tools (`clang`, `codesign`, `iconutil`, `otool`,
`plutil`), Go 1.22+, and the vendored in-tree OkCore 0.4.2 SDK under
`third_party/okcore/darwin-<arch>/` (no sibling `../okcore` checkout required).

By default `NATIVE_SDK` / `OKCORE_SDK` resolves to `third_party/okcore/darwin-<arch>/` and checks
its per-platform `SHA256SUMS` digest pinned in `third_party/okcore/sdk.mk` before verifying all
SDK files or executing anything (`third_party/okcore/README.md`). You can also override with an
explicit verified local SDK (`OKCORE_SDK=/path/to/sdk` or `NATIVE_SDK=/path/to/sdk`, plus
`NATIVE_SDK_SHA256=<64-hex>` for a custom local SDK):

```sh
git checkout main
make build                                          # standalone build: core + okphotosd + okphotos-native + tools + dual-backend build/OKPhotos.app
make macos-app                                      # build just OKPhotos.app using the vendored in-tree SDK
make macos-app OKCORE_SDK=/path/to/okcore-sdk       # build OKPhotos.app with an explicit verified SDK override
make build BACKEND=go                               # explicit single-backend Go build (no SDK needed, skips OKPhotos.app)
make build BACKEND=c                                # explicit single-backend C build (uses vendored SDK, no Go needed, skips OKPhotos.app)
open build/OKPhotos.app
```

To install locally after building, copy `build/OKPhotos.app` into `/Applications` (or run it
directly from `build/OKPhotos.app`). The app is built for the host Mac's architecture only
(no universal binary). Every binary in the bundle links system libraries only (`/usr/lib`,
`/System/Library`), enforced by `otool -L` in `bundle.sh` and the root `Makefile`.

```
OKPhotos.app/Contents/
  Info.plist                  org.okphotos.app, LSUIElement (menu bar only), one instance
  MacOS/OKPhotos              the launcher
  Helpers/okphotosd           the Go daemon (default backend)
  Helpers/okphotos-native     the C daemon (switchable via Backend -> C)
  Helpers/okphotoctl          Go's decoder helper (passed as OKPHOTOS_CTL)
  Resources/OKPhotos.icns
```

Signed ad hoc (`codesign --sign -`): a copy downloaded or transferred from another Mac will require
right-click → Open (or clearing quarantine) under Gatekeeper. There is no notarization and no
built-in launch-at-login toggle (add the app in System Settings → General → Login Items if desired).

## Folders

| | default | with `--state-root DIR` |
|---|---|---|
| STATE | `~/Library/Application Support/OKPhotos` | `DIR/state` |
| CACHE | `~/Library/Caches/OKPhotos` | `DIR/cache` |
| launcher lock, `service.log`, and `backend` pref | `~/Library/Logs/OKPhotos` | `DIR` |

`STATE` and `CACHE` match both `okphotosd`'s and `okphotos-native`'s macOS defaults, so the app
and CLI-started daemons share the same library (and lock each other out cleanly if started at the
same time). Keeping `backend` in the launcher folder keeps daemon `STATE` clean for first-start
validation. Clearing `~/Library/Logs/OKPhotos` resets the saved backend preference back to Go.

To run an isolated scratch instance without touching your real library, settings, or default port:

```sh
scratch=$(mktemp -d "${TMPDIR:-/tmp}/okphotos-menu.XXXXXXXX")
open -n build/OKPhotos.app --args --state-root "$scratch/app" --port 18780
```

## Non-GUI checks and manual verification

```sh
make test-macos-menu                                  # AppKit status button, Backend submenu, checkmarks, persistence, and error checks
make test-macos-launcher                              # launcher & Go->C->Go switching lifecycle with stand-in helpers (no Go, core, or SDK build)
make test-macos                                       # builds OKPhotos.app (in-tree SDK), checks plist/icons/dylibs/signatures, menu checks,
                                                      # and relocated bundle Go->C->Go lifecycle with both real daemons + failure fixtures
```

None of these targets launches the GUI app or touches `~/Library/*` or port 8780. For manual GUI
verification after building, launch the scratch command above and check **Open OKPhotos**,
**Backend → C** (confirm restart), **Backend → Go**, **Stop**, **Backend → C** (stays stopped),
**Start**, **Show Service Log**, and **Quit OKPhotos** (verifying the port closes after Quit).
