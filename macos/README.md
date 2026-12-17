# macos/

The OKPhotos macOS menu bar app (WP-E4), modeled on OKDisk's menu bar companion: a small
Objective-C launcher, menu bar status item, icon renderer, bundle script, and non-GUI test suite
bundling the native C daemon (`okphotos-native`).

## What the app provides

- Menu bar icon (`LSUIElement`, no Dock icon): SF Symbol `camera` (with a drawn template fallback)
  and a live tooltip (`OKPhotos: <status>`).
- Bundles and ad-hoc signs `okphotos-native` (C), using the standard macOS `STATE`, `CACHE`, and
  loopback port (`127.0.0.1:8780`, override with `--port N`).
- Menu actions: live status line (`Starting…`, `Running on port 8780`, `Stopped`, or failure
  detail), **Start**, **Stop**, **Open OKPhotos**, **Show Service Log**, and **Quit OKPhotos**
  (waits for graceful daemon shutdown, up to 45 s, before exiting).
- **Shared state and OkDisk security:**
  - `okphotos-native` receives explicit `--state STATE --cache CACHE --port PORT`, sharing the
    library in place with CLI invocations of `okphotos-native`.
  - When launched by `OKPhotos.app`, `okphotos-native` runs in its Mac-specific launch mode
    (`--okdisk-mac-app`) so existing owner-configured `okdisk://` roots (numeric IPv4/IPv6
    literals and well-validated DNS/mDNS hostnames such as `azero2.local` or `nas.home.arpa`) in
    owner-owned `STATE/config.json` reconnect automatically on launch and restart without blocking
    startup when an endpoint is offline.
  - For normal setup or adding/changing `okdisk://` roots from the macOS UI without restarting,
    `OPLauncher` generates a fresh 256-bit random capability per launch, passes it privately to
    `okphotos-native` over an inherited pipe FD (`--okdisk-roots-cap-fd`, never in argv,
    environment, disk, or logs), and passes it to the local UI only via the **Open OKPhotos** URL
    fragment (`#okphotos-cap=...`), which `app.js` strips immediately via `history.replaceState`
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
| `Launcher.m/.h` | Starts and stops the owned `okphotos-native` daemon: private folder (`0700`, `flock`: one launcher per folder), `service.log` (`0600`), loopback port check, per-launch OkDisk capability pipe (`--okdisk-roots-cap-fd`), ownership + `GET /` readiness check, `SIGTERM` then `SIGKILL` after stop grace, dedicated message for exit status 3 (another daemon holds `STATE`). |
| `MenuApp.m/.h` | `OPMenuController` and `OPMenuApp`: status item, **Start**, **Stop**, **Open OKPhotos**, **Show Service Log**, and **Quit OKPhotos**; 120 s start grace, 45 s stop grace. |
| `MenuStatus.m/.h` | Monochrome menu bar template icon (SF Symbol `camera` with drawn fallback), tooltip and accessibility label. |
| `AppConfig.m/.h` | Launch arguments (`--port N`, `--state-root DIR`) and bundle helper path lookup. |
| `PhotosConfig.m` | Resolves bundled `okphotos-native`, picks default macOS folders or `--state-root` layout, and builds the `--state`/`--cache`/`--port`/`--okdisk-mac-app` launch command. |
| `PhotosApp.m` | `main` entry point. |
| `assets/render-icon.m` | Core Graphics generator for `OKPhotos.icns` (all 10 size/scale variants). |
| `bundle.sh` | Assembles `OKPhotos.app` with `OKPhotos` and `okphotos-native`, enforces system-only dylibs via `otool -L`, signs helper and bundle ad hoc, validates plist and deep signature. |
| `tests/` | AppKit status-button, config, and menu controller checks; static bundle/icon/helper/dylib/signature check; and launcher lifecycle + OkDisk security checks (stand-ins and real relocated bundle). |
| `macos.mk` | Make targets included by the root `Makefile`. |

## Build and run from `main`

Prerequisites on macOS 11+: Xcode Command Line Tools (`clang`, `codesign`, `iconutil`, `otool`,
`plutil`) and the vendored in-tree OkCore SDK under `third_party/okcore/darwin-<arch>/` (no
sibling `../okcore` checkout required).

By default `NATIVE_SDK` / `OKCORE_SDK` resolves to `third_party/okcore/darwin-<arch>/` and checks
its per-platform `SHA256SUMS` digest pinned in `third_party/okcore/sdk.mk` before verifying all
SDK files or executing anything (`third_party/okcore/README.md`). You can also override with an
explicit verified local SDK (`OKCORE_SDK=/path/to/sdk` or `NATIVE_SDK=/path/to/sdk`, plus
`NATIVE_SDK_SHA256=<64-hex>` for a custom local SDK):

```sh
git checkout main
make build                                          # standalone build: C core + okphotos-native + signed build/OKPhotos.app
make macos-app                                      # build just OKPhotos.app using the vendored in-tree SDK
make macos-app OKCORE_SDK=/path/to/okcore-sdk       # build OKPhotos.app with an explicit verified SDK override
open build/OKPhotos.app
```

To install locally after building, copy `build/OKPhotos.app` into `/Applications` (or run it
directly from `build/OKPhotos.app`). The app is built for the host Mac's architecture only
(no universal binary). Every binary in the bundle links system libraries only (`/usr/lib`,
`/System/Library`), enforced by `otool -L` in `bundle.sh`.

```
OKPhotos.app/Contents/
  Info.plist                  org.okphotos.app, LSUIElement (menu bar only), one instance
  MacOS/OKPhotos              the launcher
  Helpers/okphotos-native     the C daemon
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
| launcher lock and `service.log` | `~/Library/Logs/OKPhotos` | `DIR` |

`STATE` and `CACHE` match `okphotos-native`'s macOS defaults, so the app and CLI-started daemons
share the same library (and lock each other out cleanly if started at the same time).

To run an isolated scratch instance without touching your real library, settings, or default port:

```sh
scratch=$(mktemp -d "${TMPDIR:-/tmp}/okphotos-menu.XXXXXXXX")
open -n build/OKPhotos.app --args --state-root "$scratch/app" --port 18780
```

## Non-GUI checks and manual verification

```sh
make test-macos-menu                                  # AppKit status button, config, and menu controller checks
make test-macos-launcher                              # launcher lifecycle with stand-in helper (no core or SDK build)
make test-macos                                       # builds OKPhotos.app (in-tree SDK), checks plist/icons/helpers/dylibs/signatures,
                                                      # menu checks, and relocated bundle lifecycle + OkDisk grants + failure fixtures
```

None of these targets launches the GUI app or touches `~/Library/*` or port 8780. For manual GUI
verification after building, launch the scratch command above and check **Open OKPhotos**,
**Stop**, **Start**, **Show Service Log**, and **Quit OKPhotos** (verifying the port closes after
Quit).
