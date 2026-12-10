# macos/

The OKPhotos menu bar app (WP-E4), ported from OKDisk's `macos/` (`~/data/projects/okdisk`,
the OKDisk Server app): the same Objective-C launcher, menu, status glyph, icon renderer, bundle
script and tests, renamed (`OD` → `OP`) and adapted to `okphotosd`.

**Status: written on Linux, never built or run.** See "Checking it on a Mac" below.

| File | What it is | Changed from OKDisk |
|---|---|---|
| `Launcher.m/.h` | starts and stops the daemon: private folder (0700, flock: one launcher per folder), `service.log` (0600), port check, readiness (the app's own child listening on 127.0.0.1:PORT, `GET /` answering 200), `SIGTERM` then `SIGKILL` after the stop grace | log banner; exit status 3 (another daemon holds STATE) gets its own message |
| `MenuApp.m/.h` | the status item and menu: Start, Stop, Open OKPhotos, Show Service Log, Quit (graceful: waits for the daemon) | start grace 120 s, stop grace 45 s (the daemon's 30 s shutdown plus catalog close; same as the systemd unit) |
| `MenuStatus.m/.h` | template icon: SF Symbol `camera`, drawn fallback | camera instead of a drive |
| `AppConfig.m/.h` | launch arguments `--port N`, `--state-root DIR` | no `--python`; the root is left to the factory |
| `PhotosConfig.m` | the OKPhotos command line and folders (OKDisk's `ServerConfig.m`) | new layout, below |
| `PhotosApp.m` | `main` (OKDisk's `ServerApp.m`) | names |
| `assets/render-icon.m` | the app icon, drawn with Core Graphics at every size | camera glyph |
| `bundle.sh` | assembles and signs `OKPhotos.app` | names, version, otool gate on every binary, `LSMultipleInstancesProhibited` |
| `tests/` | status button check, static bundle checks, launcher lifecycle with the real bundle or with stand-ins | names and flags |
| `macos.mk` | the make targets (included by the root `Makefile`) | OKDisk's targets, renamed |

## Build

```sh
make macos-app          # build/macos/OKPhotos.app
open build/macos/OKPhotos.app
```

Needs the Xcode Command Line Tools (clang, codesign, iconutil, otool) and Go 1.22+. The app is
built for the Mac's own architecture only, as OKDisk does (no universal binary). Every binary in
the bundle links system libraries only (`/usr/lib`, `/System/Library`): `bundle.sh` fails
otherwise, as does the root Makefile's own `otool` check on `okphotosd`.

```
OKPhotos.app/Contents/
  Info.plist                 org.okphotos.app, LSUIElement (menu bar only), one instance
  MacOS/OKPhotos             the launcher
  Helpers/okphotosd          the daemon
  Helpers/okphotoctl         its decoder helper (passed as OKPHOTOS_CTL)
  Resources/OKPhotos.icns
```

Signed ad hoc (`codesign --sign -`), like OKDisk: Gatekeeper will not open a copy downloaded from
elsewhere without a right-click → Open. There is no notarisation and no launch-at-login (OKDisk
has neither; add the app to System Settings → General → Login Items by hand).

## Folders

| | default | with `--state-root DIR` |
|---|---|---|
| STATE | `~/Library/Application Support/OKPhotos` | `DIR/state` |
| CACHE | `~/Library/Caches/OKPhotos` | `DIR/cache` |
| launcher lock and `service.log` | `~/Library/Logs/OKPhotos` | `DIR` |

STATE and CACHE are the daemon's own defaults, so the app and a hand-started `okphotosd` use the
same library. A scratch run that touches none of them:

```sh
scratch=$(mktemp -d "${TMPDIR:-/tmp}/okphotos-menu.XXXXXXXX")
open -n build/macos/OKPhotos.app --args --state-root "$scratch/app" --port 18780
```

## Checking it on a Mac

```sh
make test-macos-menu       # the status button (AppKit, no app launched)
make test-macos-launcher   # launcher lifecycle with stand-in helpers (no Go or core build)
make test-macos            # the real bundle: plist, icons, dylibs, signature, then the launcher
                           # lifecycle against a relocated copy with the real daemon
```

None of these opens the app. Then by hand: open the scratch copy above, choose Open OKPhotos,
Stop, Start, Quit while running; the port must be closed after Quit.
