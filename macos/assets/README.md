# OKPhotos macOS app icon

`render-icon.m` is the editable vector source of the Finder icon of `OKPhotos.app` (ported from
OKDisk's `macos/assets/render-icon.m`, WP-E4). It draws OKDisk's charcoal/amber tile with the
UI's own camera mark (`internal/server/static/lib/icons.js`, `brand`) using Core Graphics, and
simplifies the lens at 16 and 32 pixels. The monochrome menu bar template is separate and lives
in `macos/MenuStatus.m`; the Linux icon is `packaging/linux/okphotos.svg` (same mark).

`make build` (or `make macos-app`) regenerates it: `bundle.sh` renders PNGs at 1x and 2x for 16, 32, 128, 256 and
512 points with Image I/O and assembles them with `iconutil` before signing. No generated art is
checked in and nothing beyond the macOS build tools is needed. `bash macos/tests/bundle-icons.sh
build` checks the built bundle without launching it.
