# macos/

The OKPhotos macOS menu bar app (WP-E4), modeled on OKDisk's menu bar companion: a small
Objective-C launcher, menu bar status item, icon renderer, bundle script, and non-GUI test suite
wrapping `okphotosd` and `okphotoctl`.

## What the app provides

- Menu bar icon (`LSUIElement`, no Dock icon): SF Symbol `camera` (with a drawn template fallback)
  and a live tooltip (`OKPhotos: <status>`).
- Auto-starts the bundled `okphotosd` on `127.0.0.1:8780` (override with `--port N`) with
  `OKPHOTOS_CTL` pointing at the bundled `okphotoctl`.
- Menu actions: live status line (`Starting…`, `Running on port 8780`, `Stopping…`, `Stopped`, or
  failure detail), **Start**, **Stop**, **Open OKPhotos**, **Show Service Log**, and **Quit
  OKPhotos** (waits for graceful daemon shutdown, up to 45 s, before exiting).

| File | What it is |
|---|---|
| `Launcher.m/.h` | Starts and stops `okphotosd`: private folder (`0700`, `flock`: one launcher per folder), `service.log` (`0600`), loopback port check, ownership + `GET /` readiness check, `SIGTERM` then `SIGKILL` after stop grace, dedicated message for exit status 3 (another daemon holds `STATE`). |
| `MenuApp.m/.h` | Status item and menu (**Start**, **Stop**, **Open OKPhotos**, **Show Service Log**, **Quit OKPhotos**); 120 s start grace, 45 s stop grace (matching the daemon's 30 s shutdown plus catalog close). |
| `MenuStatus.m/.h` | Monochrome menu bar template icon (SF Symbol `camera` with drawn fallback), tooltip and accessibility label. |
| `AppConfig.m/.h` | Launch arguments `--port N` and `--state-root DIR`. |
| `PhotosConfig.m` | Resolves bundled `okphotosd`/`okphotoctl`, sets `OKPHOTOS_CTL`, and picks default macOS folders or `--state-root` layout. |
| `PhotosApp.m` | `main` entry point. |
| `assets/render-icon.m` | Core Graphics generator for `OKPhotos.icns` (all 10 size/scale variants). |
| `bundle.sh` | Assembles `OKPhotos.app`, enforces system-only dylibs via `otool -L`, signs ad hoc, validates plist and signature. |
| `tests/` | AppKit status-button check, static bundle/icon/dylib/signature check, and launcher lifecycle checks (stand-ins and real relocated bundle). |
| `macos.mk` | Make targets included by the root `Makefile`. |

## Build and run from `main`

Prerequisites on macOS 11+: Xcode Command Line Tools (`clang`, `codesign`, `iconutil`, `otool`,
`plutil`) and Go 1.22+.

```sh
git checkout main
make macos-app          # builds build/macos/OKPhotos.app (core + okphotosd + launcher + icon)
open build/macos/OKPhotos.app
```

To install locally after building, copy `build/macos/OKPhotos.app` into `/Applications` (or run it
directly from `build/macos/OKPhotos.app`). The app is built for the host Mac's architecture only
(no universal binary). Every binary in the bundle links system libraries only (`/usr/lib`,
`/System/Library`), enforced by `otool -L` in `bundle.sh` and the root `Makefile`.

```
OKPhotos.app/Contents/
  Info.plist                 org.okphotos.app, LSUIElement (menu bar only), one instance
  MacOS/OKPhotos             the launcher
  Helpers/okphotosd          the daemon
  Helpers/okphotoctl         its decoder helper (passed as OKPHOTOS_CTL)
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

`STATE` and `CACHE` match `okphotosd`'s own macOS defaults, so the app and a CLI-started
`okphotosd` share the same library (and lock each other out cleanly if started at the same time).
To run an isolated scratch instance without touching your real library, settings, or default port:

```sh
scratch=$(mktemp -d "${TMPDIR:-/tmp}/okphotos-menu.XXXXXXXX")
open -n build/macos/OKPhotos.app --args --state-root "$scratch/app" --port 18780
```

## Non-GUI checks and manual verification

```sh
make test-macos-menu       # AppKit status button check (no app launched)
make test-macos-launcher   # launcher lifecycle with stand-in helpers (no Go or core build)
make test-macos            # builds OKPhotos.app, checks plist/icons/dylibs/signature, menu button,
                           # and relocated bundle lifecycle with the real okphotosd + okphotoctl
```

None of these targets launches the GUI app or touches `~/Library/*` or port 8780. For manual GUI
verification after building, launch the scratch command above and check **Open OKPhotos**, **Stop**,
**Start**, **Show Service Log**, and **Quit OKPhotos** (verifying the port closes after Quit).
