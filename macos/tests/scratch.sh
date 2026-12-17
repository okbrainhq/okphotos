#!/bin/bash
# Launcher lifecycle against a relocated copy of the bundle (ported from OKDisk, WP-E4).
#   scratch.sh integrated [BUILD_DIR [MACOS_DIR]]   the real bundle (real okphotosd and okphotoctl)
#   scratch.sh stand-ins  [BUILD_DIR [MACOS_DIR]]   a bundle whose helpers are tests/standin.c
set -euo pipefail
mode=${1:?Select integrated or stand-ins}
repo=$PWD
build=${2:-$repo/build}
case "$build" in /*) ;; *) build="$repo/$build" ;; esac
macos_dir=${3:-$build/macos}
case "$macos_dir" in /*) ;; *) macos_dir="$repo/$macos_dir" ;; esac
scratch=$(mktemp -d "${TMPDIR:-/tmp}/okphotos-apps.XXXXXXXX")
trap 'rm -rf "$scratch"' EXIT
case "$mode" in
    stand-ins)
        xcrun clang -Wall -Wextra -Werror macos/tests/standin.c -o "$scratch/standin"
        /bin/bash macos/bundle.sh "$scratch/out" "$macos_dir/OKPhotos" "$scratch/standin" "$scratch/standin" "$scratch/standin" 0.0.0-test
        source="$scratch/out"
        ;;
    integrated)
        source="$build"
        for helper in okphotosd okphotos-native okphotoctl; do
            bin="$source/OKPhotos.app/Contents/Helpers/$helper"
            [[ -x "$bin" ]] || { echo "Missing helper: $bin" >&2; exit 1; }
        done
        ;;
    *) exit 2 ;;
esac
# Move the working location away from the checkout: no cwd-based resources can pass.
mkdir "$scratch/Relocated Apps"
/usr/bin/ditto "$source/OKPhotos.app" "$scratch/Relocated Apps/OKPhotos.app"
/usr/bin/codesign --verify --deep --strict "$scratch/Relocated Apps/OKPhotos.app"
xcrun clang -Wall -Wextra -Werror macos/tests/fixture.c -o "$scratch/fixture"
mkdir -p "$scratch/home"
(cd "$scratch" && HOME="$scratch/home" "$macos_dir/lifecycle" "$scratch" "$scratch/fixture" "$mode")
