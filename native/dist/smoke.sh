#!/bin/sh
# native/dist/smoke.sh TARBALL SCRATCH STATIC VERSION - smoke test of the native package
# (make native-dist-check; README.md here).
#
# In a fresh private run directory below SCRATCH (marked with .okphotos-native-dist-smoke; only
# marked directories are ever removed): verifies TARBALL against TARBALL.sha256 from a copy,
# extracts it, moves the tree to a path with a space (relocation), checks the archive entries,
# SHA256SUMS, notices, profiles and that the binary has no Go runtime, then starts
# bin/okphotos-native-launch with an empty environment from / on a synthetic root below the run
# directory, on 127.0.0.1 port 0 only, checks the UI bytes (STATIC = internal/server/static),
# /api/status, the Host guard and the listening address, starts a second launch (a different
# root), stops both with SIGTERM (exit 0) and removes the run directory. No network beyond
# 127.0.0.1, no real photos, nothing outside SCRATCH is written.
set -eu
[ $# = 4 ] || { echo "usage: smoke.sh TARBALL SCRATCH STATIC VERSION" >&2; exit 2; }
tarball=$1 scratch=$2 static=$3 version=$4
name=okphotos-native-linux-x86_64
mark=.okphotos-native-dist-smoke
n=0
fail() { echo "native-dist-check: FAIL: $*" >&2; exit 1; }
ok() { n=$((n + 1)); }

case "$scratch" in /*/build/*) ;; *) fail "scratch must be an absolute path below build/: $scratch" ;; esac
mkdir -p "$scratch" && chmod 700 "$scratch"
for d in "$scratch"/run.*; do   # earlier runs (kept after a failure): only marked ones
  [ -d "$d" ] && [ -f "$d/$mark" ] && rm -rf -- "$d"
done
s=$(mktemp -d "$scratch/run.XXXXXX")
: > "$s/$mark"
pids=
cleanup() {
  st=$?
  for p in $pids; do kill -KILL "$p" 2>/dev/null || :; done
  if [ "$st" = 0 ] && [ -f "$s/$mark" ]; then rm -rf -- "$s"; else echo "native-dist-check: run kept in $s" >&2; fi
}
trap cleanup EXIT
trap 'exit 130' INT TERM

# 1. Checksum, from a copy in another directory.
mkdir "$s/dl"
cp "$tarball" "$tarball.sha256" "$s/dl/"
(cd "$s/dl" && sha256sum -c --quiet "$name.tar.gz.sha256") || fail "tarball checksum"
ok

# 2. Archive entries: one top directory, plain files and directories only, owner 0, no .. paths.
LC_ALL=C tar -tzvf "$s/dl/$name.tar.gz" > "$s/list"
bad=$(awk -v n="$name" '{ t = substr($1, 1, 1); p = $NF }
  (t != "-" && t != "d") || $2 != "0/0" || (p != n "/" && index(p, n "/") != 1) || p ~ /(^|\/)\.\.(\/|$)/ { print }' "$s/list")
[ -z "$bad" ] || fail "bad archive entries: $bad"
ok

# 3. Fresh extraction, then relocation to a path with a space.
mkdir "$s/x" "$s/moved dir"
tar -xzf "$s/dl/$name.tar.gz" -C "$s/x"
mv "$s/x/$name" "$s/moved dir/pkg"
rmdir "$s/x"
pkg="$s/moved dir/pkg"
for f in bin/okphotos-native bin/okphotos-native-launch README LICENSE.md NOTICES VERSION SHA256SUMS \
  share/doc/okphotos-native/OKCORE-LICENSE share/doc/okphotos-native/jetbrains-mono-OFL.txt \
  share/okphotos-native/profiles/README.md; do
  [ -f "$pkg/$f" ] || fail "missing $f"
done
[ -x "$pkg/bin/okphotos-native" ] && [ -x "$pkg/bin/okphotos-native-launch" ] || fail "bin/ not executable"
ls "$pkg"/share/okphotos-native/profiles/*.json >/dev/null 2>&1 || fail "no profiles"
(cd "$pkg" && sha256sum -c --quiet SHA256SUMS) || fail "SHA256SUMS"
listed=$(cut -c67- "$pkg/SHA256SUMS" | LC_ALL=C sort)
present=$(cd "$pkg" && find . -type f ! -name SHA256SUMS | sed 's|^\./||' | LC_ALL=C sort)
[ "$listed" = "$present" ] || fail "SHA256SUMS does not list exactly the package's files"
ok

# 4. The binary: version, system libraries only, no Go runtime, no debug info (no build paths).
[ "$(cat "$pkg/VERSION")" = "$version" ] || fail "VERSION is '$(cat "$pkg/VERSION")', expected '$version'"
v=$("$pkg/bin/okphotos-native" --version)
case "$v" in "okphotos-native $version "*) ;; *) fail "--version: $v" ;; esac
for l in $(LC_ALL=C readelf -d "$pkg/bin/okphotos-native" | sed -n 's/.*(NEEDED).*\[\(.*\)\]/\1/p'); do
  case "$l" in libc.so.6|libm.so.6|libpthread.so.0|libdl.so.2|libsqlite3.so.0|libz.so.1|libcurl.so.4) ;; *) fail "needs $l" ;; esac
  grep -qF "  $l" "$pkg/NOTICES" || fail "NOTICES does not list $l"
done
! LC_ALL=C readelf -n "$pkg/bin/okphotos-native" | grep -q 'Go BuildID' || fail "Go build id in the binary"
! LC_ALL=C grep -aq 'runtime.goexit' "$pkg/bin/okphotos-native" || fail "Go runtime in the binary"
! LC_ALL=C readelf -S "$pkg/bin/okphotos-native" | grep -q '\.debug_' || fail "binary not stripped"
grep -q 'MIT' "$pkg/share/doc/okphotos-native/OKCORE-LICENSE" || fail "OkCore licence"
ok

# 5. Launcher usage errors (status 2) and a symlinked base (refused), before anything is created.
st=0; "$pkg/bin/okphotos-native-launch" --base "$s/roots" --port 70000 2>/dev/null || st=$?
[ "$st" = 2 ] || fail "--port 70000 gave $st"
st=0; "$pkg/bin/okphotos-native-launch" --base "$s/roots" --port 0x1 2>/dev/null || st=$?
[ "$st" = 2 ] || fail "--port 0x1 gave $st"
st=0; "$pkg/bin/okphotos-native-launch" --bogus 2>/dev/null || st=$?
[ "$st" = 2 ] || fail "--bogus gave $st"
mkdir "$s/elsewhere" && ln -s "$s/elsewhere" "$s/link"
st=0; "$pkg/bin/okphotos-native-launch" --base "$s/link" --port 0 2>/dev/null || st=$?
[ "$st" = 1 ] || fail "symlinked base gave $st"
[ ! -e "$s/roots" ] && [ -z "$(ls -A "$s/elsewhere")" ] || fail "a refused launch created files"
ok

# start K: launch from / with an empty environment; sets pid_K, url_K, port_K.
start() {
  env -i PATH=/usr/bin:/bin HOME="$s/home" LC_ALL=C sh -c 'cd / && exec "$0" --base "$1" --port 0' \
    "$pkg/bin/okphotos-native-launch" "$s/roots" > "$s/out.$1" 2> "$s/err.$1" &
  _p=$!; pids="$pids $_p"; eval "pid_$1=$_p"
  _i=0
  while [ ! -s "$s/out.$1" ]; do
    case "$(ps -o stat= -p "$_p" 2>/dev/null)" in ''|Z*) cat "$s/err.$1" >&2; fail "launch $1 exited early" ;; esac
    _i=$((_i + 1)); [ "$_i" -le 300 ] || fail "launch $1: no URL after 30 s"
    sleep 0.1
  done
  _u=$(head -n 1 "$s/out.$1")
  printf '%s\n' "$_u" | grep -Eq '^http://127\.0\.0\.1:[1-9][0-9]{0,4}/$' || fail "launch $1 URL: $_u"
  _port=${_u##*:}; _port=${_port%/}
  eval "url_$1=\$_u; port_$1=\$_port"
  [ "$(readlink "/proc/$_p/exe")" = "$pkg/bin/okphotos-native" ] || fail "launch $1 did not exec the binary"
}
get() { curl -s --noproxy '*' --max-time 10 -o "$s/body" -w '%{http_code}' "$@" || :; }

# 6. One launch: a new private marked root, served from the package on 127.0.0.1 only.
start 1
roots=$(ls "$s/roots")
[ "$(printf '%s\n' "$roots" | wc -l)" = 1 ] || fail "roots: $roots"
r="$s/roots/$roots"
case "$roots" in root-*) ;; *) fail "root name $roots" ;; esac
[ "$(stat -c %a "$s/roots")" = 700 ] && [ "$(stat -c %a "$r")" = 700 ] || fail "roots not private"
head -n 1 "$r/OKPHOTOS-NATIVE-v1" | grep -qx 'okphotos-native-root v1' || fail "root marker"
[ -f "$r/state/catalog/okphotos.db" ] || fail "no catalog in the root"
grep -qF "root $r" "$s/err.1" || fail "launcher did not report the root"
ok

[ "$(get "$url_1")" = 200 ] && cmp -s "$s/body" "$static/index.html" || fail "GET / is not index.html"
for f in app.js api.js components.css jetbrains-mono.woff2; do
  [ "$(get "${url_1}static/$f")" = 200 ] && cmp -s "$s/body" "$static/$f" || fail "GET /static/$f"
done
[ "$(get "${url_1}api/status")" = 200 ] && grep -qF "\"$version\"" "$s/body" || fail "GET /api/status: $(cat "$s/body")"
c=$(get -H "Host: okphotos.example:$port_1" "${url_1}api/status")
case "$c" in 403|421) ;; *) fail "foreign Host gave $c" ;; esac
hex=$(printf '%04X' "$port_1")
grep -q " 0100007F:$hex 00000000:0000 0A " /proc/net/tcp || fail "not listening on 127.0.0.1:$port_1"
! grep -Eq " [0-9A-F]{8}:$hex 00000000:0000 0A " /proc/net/tcp6 2>/dev/null || fail "listening on IPv6"
[ "$(grep -Ec "^ *[0-9]+: [0-9A-F]{8}:$hex 00000000:0000 0A " /proc/net/tcp)" = 1 ] || fail "listening beyond 127.0.0.1"
ok

# 7. A second launch at the same time gets its own root and port.
sleep 1
start 2
[ "$(ls "$s/roots" | wc -l)" = 2 ] || fail "second launch did not create a second root"
[ "$url_2" != "$url_1" ] || fail "same URL twice"
[ "$(get "${url_2}api/status")" = 200 ] || fail "second daemon status"
ok

# 8. SIGTERM: both exit 0 within 15 s and stop listening.
for k in 1 2; do
  eval "p=\$pid_$k"
  kill -TERM "$p"
  i=0
  while :; do
    case "$(ps -o stat= -p "$p" 2>/dev/null)" in ''|Z*) break ;; esac
    i=$((i + 1)); [ "$i" -le 150 ] || fail "daemon $k still running 15 s after SIGTERM"
    sleep 0.1
  done
  st=0; wait "$p" || st=$?
  [ "$st" = 0 ] || { cat "$s/err.$k" >&2; fail "daemon $k exit status $st after SIGTERM"; }
done
pids=
[ "$(get "${url_1}api/status")" = 000 ] || fail "still answering after stop"
ok

echo "native-dist-check: $n groups passed ($name.tar.gz, relocated to a fresh extraction)"
