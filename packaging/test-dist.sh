#!/bin/bash
# packaging/test-dist.sh - `make test-dist` (WP-E4): the Linux tarball, end to end, in scratch
# directories only. Never touches ~/.local, ~/.config, the user's systemd manager or autostart,
# and leaves no daemon running.
#
#  1. build the tarball twice from scratch (packaging/dist.sh) in two different build
#     directories: the bytes must be identical; names, owners (0/0) and mtimes are checked
#  2. install.sh --dry-run changes nothing; install.sh into a scratch --prefix (twice: idempotent);
#     the installed unit passes `systemd-analyze verify --user` and the desktop entry
#     `desktop-file-validate` (each when installed); the installed binaries pass check-libs.sh
#  3. the unit's ExecStart, run by hand with the unit's Environment= lines and its EnvironmentFile
#     (a scratch okphotos.env with scratch STATE, CACHE and a free port), in an empty environment
#     with PATH=/usr/bin:/bin (okphotoctl is not on it)
#  4. over HTTP (packaging/disttest): status with the guard header and the stamped version, the
#     guard itself, roots, scan, import of a synthetic DNG; metadata and preview that only the
#     bundled okphotoctl can give
#  5. SIGTERM: exit status 0 within the unit's TimeoutStopSec
#  6. okphotos-open (systemctl replaced by a stub that knows no unit) starts the daemon again,
#     detached; the catalog still has the asset; SIGTERM again
#  7. uninstall.sh --dry-run changes nothing; uninstall.sh leaves the prefix exactly as before the
#     install (an unrelated file in it survives) and keeps STATE and CACHE; after a reinstall,
#     uninstall.sh --purge is refused while STATE is locked, then removes STATE and CACHE (named
#     by the scratch okphotos.env) and leaves the storage roots alone
#
# Scratch: TEST_DIST_SCRATCH (default ~/data, else $TMPDIR or /tmp), removed at the end.
set -euo pipefail
root=$(cd "$(dirname "$0")/.." && pwd)
[[ $(uname -s) == Linux ]] || { echo "test-dist: SKIPPED: Linux only"; exit 0; }
GO=${GO:-$(command -v go || echo "$HOME/.local/go/bin/go")}
export MAKE=${MAKE:-make}
version=${VERSION:-$(sh "$root/packaging/version.sh")}
export VERSION=$version
base=${TEST_DIST_SCRATCH:-$HOME/data}
[[ -d $base ]] || base=${TMPDIR:-/tmp}
scratch=$(mktemp -d "$base/okphotos-test-dist.XXXXXXXX")
pids=()
# alive PID: running, not a zombie (a detached daemon whose exit nobody has collected yet, as
# under a subreaper that does not reap, has exited all the same).
alive() { [[ -r /proc/$1/stat ]] && [[ $(awk '{ print $3 }' "/proc/$1/stat" 2>/dev/null) != Z ]]; }
step() { printf '\ntest-dist: == %s\n' "$*"; }
fail() { echo "test-dist: FAILED: $*" >&2; exit 1; }
cleanup() {
  local p
  for p in "${pids[@]:-}"; do
    [[ -n $p ]] && alive "$p" && { kill -TERM "$p" 2>/dev/null || true; }
  done
  for p in "${pids[@]:-}"; do
    for _ in $(seq 1 100); do [[ -n $p ]] && alive "$p" || break; sleep 0.1; done
    [[ -n $p ]] && alive "$p" && kill -KILL "$p" 2>/dev/null || true
  done
  rm -rf "$scratch"
}
trap cleanup EXIT
trap 'exit 130' INT TERM

# ---- 1. reproducible tarball -----------------------------------------------------------------
step "build the tarball twice (version $version)"
DIST_BUILD="$scratch/build-a" sh "$root/packaging/dist.sh" "$scratch/a"
DIST_BUILD="$scratch/build-b" sh "$root/packaging/dist.sh" "$scratch/b"
tarball=$(ls "$scratch"/a/okphotos-*.tar.gz)
name=$(basename "$tarball" .tar.gz)
cmp "$tarball" "$scratch/b/$name.tar.gz" || fail "two builds of the same commit differ"
echo "test-dist: reproducible: $(sha256sum < "$tarball" | cut -c1-64) (both builds)"
want="$name/
$name/LIBS.txt
$name/LICENSE.md
$name/README
$name/bin/
$name/bin/okphotoctl
$name/bin/okphotos-open
$name/bin/okphotosd
$name/install.sh
$name/share/
$name/share/applications/
$name/share/applications/okphotos.desktop
$name/share/icons/
$name/share/icons/hicolor/
$name/share/icons/hicolor/scalable/
$name/share/icons/hicolor/scalable/apps/
$name/share/icons/hicolor/scalable/apps/okphotos.svg
$name/share/systemd/
$name/share/systemd/user/
$name/share/systemd/user/okphotos.service
$name/uninstall.sh"
got=$(tar -tzf "$tarball")
[[ $got == "$want" ]] || { diff <(echo "$want") <(echo "$got") || true; fail "unexpected tarball contents"; }
epoch=${SOURCE_DATE_EPOCH:-$(git -C "$root" log -1 --format=%ct)}
TZ=UTC tar --numeric-owner --full-time -tvzf "$tarball" | awk -v when="$(date -u -d "@$epoch" '+%Y-%m-%d %H:%M:%S')" '
  { if ($2 != "0/0") { print "owner " $2 ": " $NF; bad = 1 }
    if ($4 " " $5 != when) { print "mtime " $4 " " $5 " (want " when "): " $NF; bad = 1 } }
  END { exit bad }' || fail "owners or mtimes are not normalised"
tar --numeric-owner -tvzf "$tarball" | awk '{ print "  " $1 "  " $NF }'

# ---- 2. install --------------------------------------------------------------------------------
step "install into a scratch prefix"
mkdir -p "$scratch/unpack"
tar -xzf "$tarball" -C "$scratch/unpack"
pkg="$scratch/unpack/$name"
prefix="$scratch/prefix"
mkdir -p "$prefix/bin"
echo "not OKPhotos" > "$prefix/bin/other-tool"
snapshot() { (cd "$prefix" && find . -printf '%y %m %p\n' | LC_ALL=C sort); }
before=$(snapshot)
"$pkg/install.sh" --prefix "$prefix" --dry-run --no-systemd
[[ $(snapshot) == "$before" ]] || fail "install.sh --dry-run changed the prefix"
"$pkg/install.sh" --prefix "$prefix" --no-systemd
first=$(snapshot)
manifest1=$(cat "$prefix/share/okphotos/installed")
"$pkg/install.sh" --prefix "$prefix" --no-systemd >/dev/null
[[ $(snapshot) == "$first" && $(cat "$prefix/share/okphotos/installed") == "$manifest1" ]] ||
  fail "a second install.sh changed the result (not idempotent)"
echo "test-dist: installed (and reinstalled identically):"
{ diff <(echo "$before") <(echo "$first") || true; } | sed -n 's/^> /  + /p'
unit="$prefix/share/systemd/user/okphotos.service"
desktop="$prefix/share/applications/okphotos.desktop"
! grep -n '@[A-Z]*@' "$unit" "$desktop" || fail "placeholders left in the installed files"
grep -q "^ExecStart=$prefix/bin/okphotosd " "$unit" || fail "ExecStart does not name the installed okphotosd"
grep -q "^Exec=$prefix/bin/okphotos-open$" "$desktop" || fail "the desktop entry does not run the installed okphotos-open"
if command -v systemd-analyze >/dev/null 2>&1; then
  out=$(systemd-analyze verify --user "$unit" 2>&1) || fail "systemd-analyze verify: $out"
  [[ -z $out ]] || fail "systemd-analyze verify reported: $out"
  echo "test-dist: systemd-analyze verify --user: clean"
else
  echo "test-dist: systemd-analyze not installed: unit not verified"
fi
if command -v desktop-file-validate >/dev/null 2>&1; then
  out=$(desktop-file-validate "$desktop" 2>&1) || fail "desktop-file-validate: $out"
  [[ -z $out ]] || fail "desktop-file-validate reported: $out"
  echo "test-dist: desktop-file-validate: clean"
else
  echo "test-dist: desktop-file-validate not installed: desktop entry not validated"
fi
if command -v xmllint >/dev/null 2>&1; then
  xmllint --noout "$prefix/share/icons/hicolor/scalable/apps/okphotos.svg" || fail "icon is not well-formed SVG"
fi
sh "$root/packaging/check-libs.sh" "$prefix/bin/okphotosd" "$prefix/bin/okphotoctl"
[[ $("$prefix/bin/okphotosd" --version) == "okphotosd $version "* ]] || fail "okphotosd --version: $("$prefix/bin/okphotosd" --version)"
echo "test-dist: $("$prefix/bin/okphotosd" --version)"

# ---- 3. the unit's ExecStart, by hand ----------------------------------------------------------
step "run the unit's ExecStart by hand"
free_port() {
  local p
  for _ in $(seq 1 50); do
    p=$(( 20000 + RANDOM % 20000 ))
    if ! (exec 3<>"/dev/tcp/127.0.0.1/$p") 2>/dev/null; then echo "$p"; return; fi
  done
  fail "no free port"
}
port=$(free_port)
confhome="$scratch/config"
mkdir -p "$confhome/okphotos"
printf 'OKPHOTOS_STATE=%s\nOKPHOTOS_CACHE=%s\nOKPHOTOS_PORT=%s\n' "$scratch/state" "$scratch/cache" "$port" \
  > "$confhome/okphotos/okphotos.env"
# The unit's environment, as systemd builds it: Environment= lines in order, then the
# EnvironmentFile (%E is $XDG_CONFIG_HOME of the user manager, here the scratch one).
unit_env=()
while IFS= read -r line; do unit_env+=("${line#Environment=}"); done < <(grep '^Environment=' "$unit")
envfile=$(sed -n 's/^EnvironmentFile=-\{0,1\}//p' "$unit")
[[ $envfile == "%E/okphotos/okphotos.env" ]] || fail "unexpected EnvironmentFile=$envfile"
while IFS= read -r line; do [[ $line == *=* ]] && unit_env+=("$line"); done < "$confhome/okphotos/okphotos.env"
exec_line=$(sed -n 's/^ExecStart=//p' "$unit")
timeout_stop=$(sed -n 's/^TimeoutStopSec=//p' "$unit")
echo "test-dist: ExecStart=$exec_line"
# ${NAME} is one argument, with the value from the unit's environment (systemd.service(5)).
argv=()
for word in $exec_line; do
  if [[ $word =~ ^\$\{([A-Z_]+)\}$ ]]; then
    value=""
    for kv in "${unit_env[@]}"; do [[ ${kv%%=*} == "${BASH_REMATCH[1]}" ]] && value=${kv#*=}; done
    argv+=("$value")
  else
    argv+=("$word")
  fi
done
printf 'test-dist: argv:'; printf ' [%s]' "${argv[@]}"; echo
log1="$scratch/daemon1.log"
env -i HOME="$scratch/home" PATH=/usr/bin:/bin "${unit_env[@]}" "${argv[@]}" >"$log1" 2>&1 &
pid=$!
pids+=("$pid")
for _ in $(seq 1 600); do
  grep -q 'listening on' "$log1" && break
  alive "$pid" || { cat "$log1"; fail "the daemon exited at start"; }
  sleep 0.1
done
grep -q "listening on http://127.0.0.1:$port" "$log1" || { cat "$log1"; fail "no 'listening on' line for port $port"; }
sed -n '1p' "$log1"

# ---- 4. HTTP --------------------------------------------------------------------------------
step "HTTP: status, guard, roots, import a synthetic DNG, preview"
CGO_ENABLED=0 "$GO" build -C "$root" -o "$scratch/disttest" ./packaging/disttest
"$scratch/disttest" fixture "$scratch/source"
"$scratch/disttest" check -base "http://127.0.0.1:$port" -roots "$scratch/roots" \
  -source "$scratch/source" -version "$version" || { cat "$log1"; fail "HTTP check"; }
! grep -q 'okphotoctl not found' "$log1" || fail "the daemon did not find okphotoctl"

# ---- 5. SIGTERM ------------------------------------------------------------------------------
step "SIGTERM: clean exit within TimeoutStopSec=$timeout_stop"
t0=$(date +%s%N)
kill -TERM "$pid"
rc=0
wait "$pid" || rc=$?
ms=$(( ($(date +%s%N) - t0) / 1000000 ))
pids=()
tail -n 2 "$log1"
[[ $rc == 0 ]] || fail "exit status $rc after SIGTERM"
(( ms < timeout_stop * 1000 )) || fail "stopping took ${ms} ms (TimeoutStopSec=$timeout_stop)"
grep -q 'stopped' "$log1" || fail "no 'stopped' line"
echo "test-dist: stopped cleanly in ${ms} ms (exit 0)"

# ---- 6. okphotos-open ------------------------------------------------------------------------
step "okphotos-open starts the daemon (no systemd unit known), status, SIGTERM"
mkdir -p "$scratch/fakebin"
printf '#!/bin/sh\n# stand-in: the user manager knows no okphotos.service\nexit 1\n' > "$scratch/fakebin/systemctl"
chmod 755 "$scratch/fakebin/systemctl"
url=$(env -i HOME="$scratch/home" PATH="$scratch/fakebin:/usr/bin:/bin" XDG_CONFIG_HOME="$confhome" \
  XDG_STATE_HOME="$scratch/xdgstate" "$prefix/bin/okphotos-open" --no-browser) ||
  { cat "$scratch/xdgstate/okphotos/okphotos.log" 2>/dev/null; fail "okphotos-open"; }
[[ $url == "http://127.0.0.1:$port/" ]] || fail "okphotos-open printed '$url'"
status=$(curl -fsS -H 'X-OKPhotos: 1' "http://127.0.0.1:$port/api/status")
pid2=$(printf '%s' "$status" | sed -n 's/.*"pid":\([0-9]*\).*/\1/p')
[[ -n $pid2 ]] || fail "no pid in $status"
pids+=("$pid2")
printf '%s' "$status" | grep -q '"assets":1' || fail "the restarted daemon does not see the imported asset: $status"
echo "test-dist: okphotos-open -> $url, pid $pid2, catalog reopened with the asset"
# A second okphotos-open finds it running and starts nothing.
url2=$(env -i HOME="$scratch/home" PATH="$scratch/fakebin:/usr/bin:/bin" XDG_CONFIG_HOME="$confhome" \
  XDG_STATE_HOME="$scratch/xdgstate" "$prefix/bin/okphotos-open" --no-browser)
[[ $url2 == "$url" ]] || fail "second okphotos-open printed '$url2'"
[[ $(grep -c 'listening on' "$scratch/xdgstate/okphotos/okphotos.log") == 1 ]] || fail "okphotos-open started a second daemon"
t0=$(date +%s%N)
kill -TERM "$pid2"
for _ in $(seq 1 $(( timeout_stop * 10 ))); do alive "$pid2" || break; sleep 0.1; done
ms=$(( ($(date +%s%N) - t0) / 1000000 ))
! alive "$pid2" || fail "the daemon started by okphotos-open did not stop within ${timeout_stop}s"
pids=()
tail -n 1 "$scratch/xdgstate/okphotos/okphotos.log" | grep -q stopped || fail "no 'stopped' line in the okphotos-open log"
echo "test-dist: stopped in ${ms} ms"

# ---- 7. uninstall ----------------------------------------------------------------------------
step "uninstall"
"$prefix/share/okphotos/uninstall.sh" --dry-run --no-systemd
[[ $(snapshot) == "$first" ]] || fail "uninstall.sh --dry-run changed the prefix"
"$prefix/share/okphotos/uninstall.sh" --no-systemd
after=$(snapshot)
[[ $after == "$before" ]] || { diff <(echo "$before") <(echo "$after") || true; fail "uninstall did not restore the prefix"; }
[[ -f $scratch/state/config.json && -d $scratch/cache ]] || fail "uninstall touched STATE or CACHE"
echo "test-dist: the prefix is as before the install; STATE and CACHE kept"

step "uninstall --purge (STATE and CACHE from the scratch okphotos.env)"
"$pkg/install.sh" --prefix "$prefix" --no-systemd >/dev/null
purge() { env XDG_CONFIG_HOME="$confhome" "$prefix/share/okphotos/uninstall.sh" --no-systemd --purge --yes; }
# Refused while a daemon holds STATE (its flock on STATE/lock), and nothing is removed.
if ( flock -x 9 && purge ) 9>"$scratch/state/lock"; then fail "--purge went ahead while STATE was locked"; fi
[[ -f $scratch/state/config.json && -f $prefix/bin/okphotosd ]] || fail "a refused --purge removed something"
purge
[[ ! -e $scratch/state && ! -e $scratch/cache ]] || fail "--purge left STATE or CACHE"
[[ $(snapshot) == "$before" ]] || fail "uninstall --purge did not restore the prefix"
[[ -d $scratch/roots/working/.okphotos ]] || fail "--purge touched the library on the roots"
echo "test-dist: --purge refused while locked; then removed STATE and CACHE, not the roots"

echo
echo "test-dist: PASSED ($name.tar.gz, reproducible, installed, ran, stopped, uninstalled)"
