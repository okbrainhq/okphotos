#!/bin/bash
# Launcher lifecycle against a relocated copy of the bundle (ported from OKDisk, WP-E4).
#   scratch.sh integrated BUILD_MACOS_DIR   the real bundle (real okphotosd and okphotoctl)
#   scratch.sh stand-ins  BUILD_MACOS_DIR   a bundle whose helpers are tests/standin.c
set -euo pipefail
mode=${1:?Select integrated or stand-ins}
repo=$PWD
build=${2:-$repo/build/macos}
scratch=$(mktemp -d "${TMPDIR:-/tmp}/okphotos-apps.XXXXXXXX")
trap 'rm -rf "$scratch"' EXIT
case "$mode" in
    stand-ins)
        xcrun clang -Wall -Wextra -Werror macos/tests/standin.c -o "$scratch/standin"
        /bin/bash macos/bundle.sh "$scratch/out" "$build/OKPhotos" "$scratch/standin" "$scratch/standin" 0.0.0-test
        source="$scratch/out"
        ;;
    integrated)
        source="$build"
        daemon="$source/OKPhotos.app/Contents/Helpers/okphotosd"
        [[ -x "$daemon" ]] || { echo "Missing daemon helper: $daemon" >&2; exit 1; }
        ;;
    *) exit 2 ;;
esac
# Move the working location away from the checkout: no cwd-based resources can pass.
mkdir "$scratch/Relocated Apps"
/usr/bin/ditto "$source/OKPhotos.app" "$scratch/Relocated Apps/OKPhotos.app"
/usr/bin/codesign --verify --deep --strict "$scratch/Relocated Apps/OKPhotos.app"
xcrun clang -Wall -Wextra -Werror macos/tests/fixture.c -o "$scratch/fixture"
(cd "$scratch" && "$build/lifecycle" "$scratch" "$scratch/fixture" "$mode")
