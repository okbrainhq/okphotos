#!/bin/bash
# Assemble the locally signed OKPhotos.app bundle (WP-E4; ported from OKDisk's macos/bundle.sh).
#
#   bundle.sh OUTPUT_DIR LAUNCHER OKPHOTOCTL OKPHOTOSD VERSION
#
# OUTPUT_DIR/OKPhotos.app:
#   Contents/MacOS/OKPhotos          the menu bar launcher (macos/*.m)
#   Contents/Helpers/okphotosd       the daemon
#   Contents/Helpers/okphotoctl      its decoder helper (the launcher sets OKPHOTOS_CTL to it)
#   Contents/Resources/OKPhotos.icns rendered here by assets/render-icon.m
#   Contents/Info.plist
# Every binary must link only system libraries (/usr/lib, /System/Library): the otool gate of
# the root Makefile, applied here to all three. Signed ad hoc (no identity), helpers first.
# The binaries are built for the host architecture only, as OKDisk does (no universal binary).
set -euo pipefail
if [[ $# != 5 ]]; then
    echo 'usage: bundle.sh OUTPUT_DIR LAUNCHER OKPHOTOCTL OKPHOTOSD VERSION' >&2
    exit 2
fi
if [[ $(uname -s) != Darwin ]]; then
    echo 'bundle.sh: OKPhotos.app is built on macOS' >&2
    exit 2
fi
out=$1
launcher=$2
helper=$3
daemon_bin=$4
version=$5
name=OKPhotos
executable=OKPhotos
icon="$executable.icns"
# CFBundleShortVersionString must be one to three integers: 0.1.0-dev-g1234 -> 0.1.0.
short=$(printf '%s\n' "$version" | sed -E 's/^([0-9]+(\.[0-9]+){0,2}).*/\1/')
[[ $short =~ ^[0-9]+(\.[0-9]+){0,2}$ ]] || short=0.0.0
assets="$(cd "$(dirname "$0")/assets" && pwd)"
mkdir -p "$out"
app="$out/$name.app"
staging=$(mktemp -d "$out/.okphotos-app.XXXXXXXX")
trap 'rm -rf "$staging"' EXIT
tmp="$staging/$name.app"
contents="$tmp/Contents"
mkdir -p "$contents"/{MacOS,Helpers,Resources}
# Generate the icon, including every AppKit scale, before signing.
iconset="$staging/$executable.iconset"
mkdir "$iconset"
xcrun clang -fobjc-arc -O2 -Wall -Wextra -Werror -mmacosx-version-min=11.0 \
    -framework Foundation -framework CoreGraphics -framework ImageIO \
    "$assets/render-icon.m" -o "$staging/render-icon"
"$staging/render-icon" OKPhotos "$iconset"
/usr/bin/iconutil -c icns -o "$contents/Resources/$icon" "$iconset"
install -m 755 "$launcher" "$contents/MacOS/$executable"
install -m 755 "$helper" "$contents/Helpers/okphotoctl"
install -m 755 "$daemon_bin" "$contents/Helpers/okphotosd"
# System dylibs only, on every binary in the bundle (PLAN 2.1 and 4).
for bin in "$contents/MacOS/$executable" "$contents/Helpers/okphotoctl" "$contents/Helpers/okphotosd"; do
    otool -L "$bin" | awk -v bin="$bin" 'NR > 1 && $1 !~ /^\/usr\/lib\// && $1 !~ /^\/System\/Library\// { print "Non-system dylib in " bin ": " $1 > "/dev/stderr"; bad = 1 } END { exit bad }'
    /usr/bin/file "$bin"
done
bundle_id=org.okphotos.app
cat > "$contents/Info.plist" <<PLIST
<?xml version="1.0" encoding="UTF-8"?>
<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">
<plist version="1.0"><dict>
    <key>CFBundleExecutable</key><string>$executable</string>
    <key>CFBundleIdentifier</key><string>$bundle_id</string>
    <key>CFBundleName</key><string>$name</string>
    <key>CFBundleDisplayName</key><string>$name</string>
    <key>CFBundleIconFile</key><string>$icon</string>
    <key>CFBundlePackageType</key><string>APPL</string>
    <key>CFBundleShortVersionString</key><string>$short</string>
    <key>CFBundleVersion</key><string>$short</string>
    <key>OKPhotosVersion</key><string>$version</string>
    <key>LSMinimumSystemVersion</key><string>11.0</string>
    <key>LSUIElement</key><true/>
    <key>LSMultipleInstancesProhibited</key><true/>
</dict></plist>
PLIST
/usr/bin/codesign --force --sign - --timestamp=none "$contents/Helpers/okphotoctl"
/usr/bin/codesign --force --sign - --timestamp=none "$contents/Helpers/okphotosd"
/usr/bin/codesign --force --sign - --timestamp=none "$tmp"
/usr/bin/plutil -lint "$contents/Info.plist"
/usr/bin/codesign --verify --deep --strict "$tmp"
# Don't discard the previous build until its replacement passes signing/verification.
rm -rf "$app"
mv "$tmp" "$app"
printf 'Built %s (%s)\n' "$app" "$version"
