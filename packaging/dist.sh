#!/bin/sh
# packaging/dist.sh OUTPUT_DIR - build the Linux release tarball (`make dist`, native C daemon).
#
#   OUTPUT_DIR/okphotos-VERSION-linux-ARCH.tar.gz       (and .sha256 beside it)
#
# Contents, under okphotos-VERSION-linux-ARCH/:
#   bin/okphotos-native bin/okphotoctl bin/okphotos-open
#   share/systemd/user/okphotos.service  share/applications/okphotos.desktop
#   share/icons/hicolor/scalable/apps/okphotos.svg
#   install.sh uninstall.sh README LICENSE.md LIBS.txt
#
# A clean build every time, in DIST_BUILD (default build/dist/work, removed first). Reproducible:
# the same commit gives the same bytes, whatever the build directory and checkout path. C builds
# with -ffile-prefix-map and staged binaries are stripped of debug paths; the version comes from
# git (packaging/version.sh, or VERSION=...); the archive has sorted names, every mtime set to
# the commit time (SOURCE_DATE_EPOCH overrides), owner and group 0, normalised modes and a gzip
# header without name or time.
# The binaries must pass packaging/check-libs.sh (glibc and system SQLite/zlib/libcurl only).
set -eu
[ $# = 1 ] || { echo "usage: dist.sh OUTPUT_DIR" >&2; exit 2; }
[ "$(uname -s)" = Linux ] || { echo "dist.sh: the tarball is built on Linux (on macOS: make macos-app)" >&2; exit 2; }
root=$(cd "$(dirname "$0")/.." && pwd)
out=$1
mkdir -p "$out"
out=$(cd "$out" && pwd)
MAKE=${MAKE:-make}
version=${VERSION:-$(sh "$root/packaging/version.sh")}
case "$(uname -m)" in
  x86_64|amd64) arch=amd64 ;;
  aarch64|arm64) arch=arm64 ;;
  *) arch=$(uname -m) ;;
esac
epoch=${SOURCE_DATE_EPOCH:-$(git -C "$root" log -1 --format=%ct 2>/dev/null || echo 0)}
name="okphotos-$version-linux-$arch"
build=${DIST_BUILD:-$root/build/dist/work}
case "$build" in /*) ;; *) build="$root/$build" ;; esac

rm -rf "$build"
mkdir -p "$build"
prefix_flags="-ffile-prefix-map=$root=. -ffile-prefix-map=$build=."
"$MAKE" -C "$root" --no-print-directory core native \
  BUILD="$build" VERSION="$version" \
  EXTRA_CFLAGS="$prefix_flags" \
  NATIVE_CFLAGS="-O2 -g $prefix_flags" >"$build/make.log" 2>&1 || {
  tail -n 40 "$build/make.log" >&2
  echo "dist.sh: build failed (full log: $build/make.log)" >&2
  exit 1
}
sh "$root/packaging/check-libs.sh" "$build/okphotos-native" "$build/okphotoctl"
got=$("$build/okphotos-native" --version | sed -n '1s/^okphotos-native \([^ ]*\).*/\1/p')
[ "$got" = "$version" ] || { echo "dist.sh: okphotos-native --version says '$got', expected '$version'" >&2; exit 1; }

stage="$build/stage"
pkg="$stage/$name"
lin="$root/packaging/linux"
mkdir -p "$pkg/bin" "$pkg/share/systemd/user" "$pkg/share/applications" \
  "$pkg/share/icons/hicolor/scalable/apps"
strip --strip-all -o "$pkg/bin/okphotos-native" "$build/okphotos-native"
strip --strip-all -o "$pkg/bin/okphotoctl" "$build/okphotoctl"
cp "$lin/okphotos-open" "$pkg/bin/"
cp "$lin/okphotos.service" "$pkg/share/systemd/user/"
cp "$lin/okphotos.desktop" "$pkg/share/applications/"
cp "$lin/okphotos.svg" "$pkg/share/icons/hicolor/scalable/apps/"
cp "$lin/install.sh" "$lin/uninstall.sh" "$root/LICENSE.md" "$pkg/"
sed -e "s/@VERSION@/$version/g" -e "s/@ARCH@/$arch/g" "$lin/README" > "$pkg/README"
{
  echo "Shared libraries the binaries ask for (ELF NEEDED entries; checked by packaging/check-libs.sh):"
  for b in okphotos-native okphotoctl; do
    echo
    echo "bin/$b:"
    LC_ALL=C readelf -d "$pkg/bin/$b" | sed -n 's/.*(NEEDED).*\[\(.*\)\]/  \1/p'
  done
} > "$pkg/LIBS.txt"
chmod 755 "$pkg/bin/"* "$pkg/install.sh" "$pkg/uninstall.sh"
chmod 644 "$pkg/README" "$pkg/LICENSE.md" "$pkg/LIBS.txt" "$pkg/share/systemd/user/okphotos.service" \
  "$pkg/share/applications/okphotos.desktop" "$pkg/share/icons/hicolor/scalable/apps/okphotos.svg"

tarball="$out/$name.tar.gz"
tmp="$out/.$name.tar.gz.$$"
trap 'rm -f "$tmp"' EXIT
LC_ALL=C tar --sort=name --format=gnu --mtime="@$epoch" --owner=0 --group=0 --numeric-owner \
  --mode='u+rwX,go+rX,go-w' -C "$stage" -cf - "$name" | gzip -n -9 > "$tmp"
mv -f "$tmp" "$tarball"
(cd "$out" && sha256sum "$name.tar.gz" > "$name.tar.gz.sha256")
echo "dist: $tarball"
echo "dist: $(cut -d' ' -f1 < "$tarball.sha256")  ($(wc -c < "$tarball") bytes)"
