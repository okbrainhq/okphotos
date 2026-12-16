#!/bin/sh
# native/dist/dist.sh WORK OUT.tar.gz - package the native daemon (make native-dist; README.md here).
#
# Environment (set by native/dist.mk): NATIVE_DIST_ROOT (repo), NATIVE_DIST_BIN (built
# okphotos-native), NATIVE_DIST_SDK (verified OkCore SDK), NATIVE_DIST_VERSION, NATIVE_DIST_EPOCH,
# NATIVE_DIST_STATIC (internal/server/static, for its font licence).
#
# WORK is removed and rebuilt (it must be a directory named by the make rule, below build/).
# Writes OUT (+ OUT.sha256 beside it) atomically. Reproducible: sorted names, mtime = epoch,
# owner 0, normalised modes, gzip without name or time, the binary stripped of debug paths.
# No Go, no network.
set -eu
[ $# = 2 ] || { echo "usage: dist.sh WORK OUT.tar.gz" >&2; exit 2; }
work=$1 out=$2
root=${NATIVE_DIST_ROOT:?} bin=${NATIVE_DIST_BIN:?} sdk=${NATIVE_DIST_SDK:?}
version=${NATIVE_DIST_VERSION:?} epoch=${NATIVE_DIST_EPOCH:-0} static=${NATIVE_DIST_STATIC:?}
name=okphotos-native-linux-x86_64
here=$root/native/dist
die() { echo "native-dist: $*" >&2; exit 1; }

[ "$(uname -s) $(uname -m)" = "Linux x86_64" ] || die "the package is built on Linux x86_64 (this is $(uname -s) $(uname -m))"
case "$work" in */build/*) ;; *) die "refusing work directory outside build/: $work" ;; esac
case "$epoch" in ''|*[!0-9]*) die "bad epoch '$epoch'" ;; esac
[ -x "$bin" ] || die "no binary at $bin"
[ "$(cat "$sdk/HOST" 2>/dev/null)" = "Linux x86_64" ] || die "the SDK at $sdk is not for Linux x86_64"

got=$("$bin" --version | sed -n '1s/^okphotos-native \([^ ]*\) .*/\1/p')
[ "$got" = "$version" ] || die "okphotos-native --version says '$got', expected '$version'"

# The binary: glibc, SQLite and zlib from the system, nothing else (no Go runtime, no libgo).
needed=$(LC_ALL=C readelf -d "$bin" | sed -n 's/.*(NEEDED).*\[\(.*\)\]/\1/p' | sort)
for l in $needed; do
  case "$l" in libc.so.6|libm.so.6|libpthread.so.0|libdl.so.2|libsqlite3.so.0|libz.so.1|libcurl.so.4) ;;
    *) die "unexpected shared library $l" ;; esac
done
if LC_ALL=C readelf -n "$bin" | grep -q 'Go BuildID' || LC_ALL=C grep -aq 'runtime.goexit' "$bin"; then
  die "$bin contains a Go runtime"
fi

# Camera profiles are compiled into libokphoto; each one's model strings must be in the binary.
nprof=0
for p in "$root"/profiles/*.json; do
  models=$(tr '\n' ' ' < "$p" | grep -o '"models": *\[[^]]*\]' | sed 's/^"models": *\[//; s/\]$//')
  [ -n "$models" ] || die "no models in $p"
  echo "$models" | tr ',' '\n' | sed 's/^ *"//; s/" *$//' | while IFS= read -r m; do
    [ -n "$m" ] || continue
    LC_ALL=C grep -aqF "$m" "$bin" || die "profile $(basename "$p"): model '$m' is not in the binary"
  done
  nprof=$((nprof + 1))
done
[ "$nprof" -gt 0 ] || die "no profiles/*.json"

rm -rf "$work"
pkg=$work/stage/$name
mkdir -p "$pkg/bin" "$pkg/share/okphotos-native/profiles" "$pkg/share/doc/okphotos-native"
strip --strip-all -o "$pkg/bin/okphotos-native" "$bin"
cp "$here/okphotos-native-launch" "$pkg/bin/"
cp "$root"/profiles/*.json "$root/profiles/README.md" "$pkg/share/okphotos-native/profiles/"
cp "$here/README" "$pkg/README"
cp "$root/LICENSE.md" "$pkg/LICENSE.md"
printf '%s\n' "$version" > "$pkg/VERSION"
doc=$pkg/share/doc/okphotos-native
cp "$sdk/LICENSE" "$doc/OKCORE-LICENSE"
cp "$static/jetbrains-mono-OFL.txt" "$doc/jetbrains-mono-OFL.txt"
{
  echo "okphotos-native $version, Linux x86_64"
  echo
  echo "OkPhotos: LICENSE.md (MIT)."
  echo "OkCore SDK $(cat "$sdk/VERSION") (libokcore.a, statically linked): share/doc/okphotos-native/OKCORE-LICENSE (MIT)."
  echo "  libokcore.a sha256 $(sha256sum < "$sdk/lib/libokcore.a" | cut -c1-64)"
  echo "  SDK manifest (SHA256SUMS) sha256 $(sha256sum < "$sdk/SHA256SUMS" | cut -c1-64)"
  echo "JetBrains Mono (web UI font, embedded): share/doc/okphotos-native/jetbrains-mono-OFL.txt (SIL OFL 1.1)."
  echo "Camera profiles (compiled in; the JSON sources with provenance): share/okphotos-native/profiles/."
  echo
  echo "Shared libraries taken from the system, not shipped (ELF NEEDED of bin/okphotos-native):"
  for l in $needed; do echo "  $l"; done
  echo "  (glibc: LGPL-2.1+; SQLite: public domain; zlib: zlib licence)"
} > "$pkg/NOTICES"
(cd "$pkg" && find . -type f ! -name SHA256SUMS | sed 's|^\./||' | LC_ALL=C sort | xargs sha256sum > SHA256SUMS)

find "$pkg" -type d -exec chmod 755 {} +
find "$pkg" -type f -exec chmod 644 {} +
chmod 755 "$pkg/bin/okphotos-native" "$pkg/bin/okphotos-native-launch"

mkdir -p "$(dirname "$out")"
tmp=$out.tmp.$$
trap 'rm -f "$tmp" "$tmp.sha256"' EXIT
LC_ALL=C tar --sort=name --format=gnu --mtime="@$epoch" --owner=0 --group=0 --numeric-owner \
  -C "$work/stage" -cf - "$name" | gzip -n -9 > "$tmp"
sum=$(sha256sum < "$tmp" | cut -c1-64)
printf '%s  %s\n' "$sum" "$name.tar.gz" > "$tmp.sha256"
mv -f "$tmp" "$out"
mv -f "$tmp.sha256" "$out.sha256"
echo "native-dist: $out"
echo "native-dist: $sum  ($(wc -c < "$out") bytes)"
