#!/bin/bash
# Static package checks: never execute the bundle or its helpers (ported from OKDisk, WP-E4).
set -euo pipefail
out=${1:-build}
scratch=$(mktemp -d "${TMPDIR:-/tmp}/okphotos-icons.XXXXXXXX")
trap 'rm -rf "$scratch"' EXIT
fail() { printf '%s\n' "$*" >&2; exit 1; }

check_key() {
    local actual
    actual=$(/usr/libexec/PlistBuddy -c "Print :$1" "$plist")
    [[ $actual == "$2" ]] || fail "$plist: $1 is '$actual', expected '$2'"
}

app="$out/OKPhotos.app"
plist="$app/Contents/Info.plist"
icon="OKPhotos.icns"
/usr/bin/plutil -lint "$plist"
check_key CFBundleIdentifier org.okphotos.app
check_key CFBundleExecutable OKPhotos
check_key CFBundleName OKPhotos
check_key CFBundleDisplayName OKPhotos
check_key CFBundlePackageType APPL
check_key LSUIElement true
check_key LSMultipleInstancesProhibited true
check_key CFBundleIconFile "$icon"
local_net=$(/usr/libexec/PlistBuddy -c "Print :NSLocalNetworkUsageDescription" "$plist")
[[ -n $local_net ]] || fail "$plist: NSLocalNetworkUsageDescription is empty"

helpers=("$app"/Contents/Helpers/*)
[[ ${#helpers[@]} == 1 && ${helpers[0]} == "$app/Contents/Helpers/okphotos-native" ]] ||
    fail "$app: expected only Contents/Helpers/okphotos-native (got: ${helpers[*]})"

for bin in "Contents/MacOS/OKPhotos" "Contents/Helpers/okphotos-native"; do
    [[ -x "$app/$bin" ]] || fail "$app: missing $bin"
    otool -L "$app/$bin" | awk -v bin="$bin" 'NR > 1 && $1 !~ /^\/usr\/lib\// && $1 !~ /^\/System\/Library\// { print "Non-system dylib in " bin ":", $1 > "/dev/stderr"; bad = 1 } END { exit bad }'
    /usr/bin/codesign --verify --strict "$app/$bin"
done
resource="$app/Contents/Resources/$icon"
resources=("$app"/Contents/Resources/*.icns)
[[ ${#resources[@]} == 1 && ${resources[0]} == "$resource" && -s $resource ]] ||
    fail "$app: expected only $icon"
/usr/bin/codesign --verify --deep --strict "$app"
/usr/bin/iconutil -c iconset -o "$scratch/OKPhotos.iconset" "$resource"

for size in 16 32 128 256 512; do
    for scale in 1 2; do
        variant="icon_${size}x${size}"
        [[ $scale == 1 ]] || variant+=@2x
        variant+=.png
        pixels=$((size * scale))
        file="$scratch/OKPhotos.iconset/$variant"
        info=$(/usr/bin/sips -g pixelWidth -g pixelHeight -g hasAlpha "$file")
        [[ $info == *"pixelWidth: $pixels"$'\n'* &&
           $info == *"pixelHeight: $pixels"$'\n'* && $info == *"hasAlpha: yes" ]] ||
            fail "$file: expected ${pixels}x${pixels} with alpha"
    done
done
printf 'Signed OKPhotos bundle: okphotos-native only, system dylibs only, valid icons at all 10 logical size/scale variants.\n'
