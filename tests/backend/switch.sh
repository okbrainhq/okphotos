#!/bin/sh
# tests/backend/switch.sh - opt-in test of `make build BACKEND=go|c` (Linux; `make test-backend`).
#
# In its own build directory (SWITCH_BUILD, default build/backend-switch; never cleaned, so a
# second run checks the same switches on an existing tree) it builds go -> c -> go -> plain
# `make`, and checks after each that build/selected/okphotosd is a relative symlink to that
# backend's own output, that the other backend's output is untouched (same bytes and mtime),
# that no temporary link is left, and that the C build never ran Go (a trapped `go` shim, first
# on PATH and as GO, records every call and fails). It also checks that Go needs no SDK, that
# a failed C build exits non-zero and leaves the selection on Go, and that empty and invalid
# BACKEND values fail before anything is built, that make -j4 works, and that a symlinked
# selected/ or a real file at selected/okphotosd is refused, never written through or replaced. It runs no daemon and uses no state (var/ or
# a native root). Offline: GOPROXY=off GOTOOLCHAIN=local. Needs Go and the OkCore 0.4.2 SDK
# (OKCORE_SDK, default build/okcore-0.4.2; native/README.md "SDK").
set -u
cd "$(dirname "$0")/../.." || exit 2
unset MAKEFLAGS MFLAGS MAKELEVEL BACKEND NATIVE_SDK
MAKE=${MAKE:-make}
B=${SWITCH_BUILD:-build/backend-switch}
if [ -n "${OKCORE_SDK:-}" ]; then
  SDK=$OKCORE_SDK
elif [ "$(uname -s)" = Darwin ] && [ -f "$PWD/../okcore/build/sdk/VERSION" ]; then
  SDK=$(cd "$PWD/../okcore/build/sdk" && pwd)
else
  SDK=$PWD/build/okcore-0.4.2
fi
export GOPROXY=off GOTOOLCHAIN=local
case "$(uname -s)" in Linux|Darwin) ;; *) echo "switch: SKIPPED: Linux/macOS only"; exit 0;; esac
[ -f "$SDK/VERSION" ] || { echo "switch: no OkCore SDK at $SDK (OKCORE_SDK=...); fetch it offline:" >&2
  echo "  make -C /path/to/okcore/build/sdk fetch DEST=$PWD/build/okcore-0.4.2" >&2; exit 2; }

L=$B/selected/okphotosd
work=$B/switch-test; rm -rf "$work"; mkdir -p "$work/shim"
cat > "$work/shim/go" <<SHIM
#!/bin/sh
echo "go \$*" >> "$PWD/$work/go-calls.log"
echo "switch: trapped a Go call: go \$*" >&2
exit 97
SHIM
chmod +x "$work/shim/go"
fails=0
ok()   { echo "  ok   $*"; }
bad()  { echo "  FAIL $*"; fails=$((fails + 1)); }
if [ "$(uname -s)" = Darwin ]; then
  sig() { [ -e "$1" ] && { sha256sum < "$1" | cut -c1-16; stat -f %m "$1"; } | tr '\n' ' '; }
  lsig() { stat -f '%i %m %Y' "$1"; }
else
  sig() { [ -e "$1" ] && { sha256sum < "$1" | cut -c1-16; stat -c %Y "$1"; } | tr '\n' ' '; }
  lsig() { ls -l --time-style=+%s.%N "$1"; }
fi
run()  { log=$work/$1.log; shift; "$@" > "$log" 2>&1; }
expect_link() { # $1 = expected link text
  t=$(readlink "$L" 2>/dev/null); [ -L "$L" ] || { bad "no link at $L, want $1"; return; }
  if [ -L "$L" ] && [ "$t" = "$1" ] && [ -x "$B/selected/$t" ]; then ok "selected -> $t"; else bad "selected is '$t', want '$1'"; fi
  case "$t" in /*) bad "link is absolute";; esac
  [ "$(realpath "$L")" = "$(realpath "$B/selected/$1")" ] || bad "link does not resolve to $1"
  ls -A "$B/selected" | grep -q '^\.okphotosd\.tmp' && bad "temporary link left in $B/selected"
}

echo "switch: build dir $B, SDK $SDK"
# 1. go (no SDK: point both SDK variables at nothing)
if run 1-go "$MAKE" build BUILD="$B" BACKEND=go OKCORE_SDK=/nonexistent NATIVE_SDK=/nonexistent; then ok "BACKEND=go built without an SDK"; else bad "BACKEND=go (see $work/1-go.log)"; fi
expect_link ../okphotosd
go_sig=$(sig "$B/okphotosd")

# 2. c, with the trapped go shim first on PATH and as GO
if run 2-c env PATH="$PWD/$work/shim:$PATH" "$MAKE" build BUILD="$B" BACKEND=c OKCORE_SDK="$SDK" GO="$PWD/$work/shim/go"; then ok "BACKEND=c built"; else bad "BACKEND=c (see $work/2-c.log)"; fi
[ -s "$work/go-calls.log" ] && bad "BACKEND=c ran Go: $(cat "$work/go-calls.log")" || ok "BACKEND=c made 0 Go calls (trapped shim)"
grep -qF "$SDK/include" "$B/native/sdk.stamp" 2>/dev/null && ok "OKCORE_SDK reached the native build" || bad "OKCORE_SDK not used"
expect_link ../okphotos-native
[ "$(sig "$B/okphotosd")" = "$go_sig" ] && ok "Go output untouched by C build" || bad "C build changed $B/okphotosd"
c_sig=$(sig "$B/okphotos-native")

# 3. a failed C build (no SDK) after selecting go must not select the old C binary
run 3-go "$MAKE" build BUILD="$B" BACKEND=go || bad "BACKEND=go again (see $work/3-go.log)"
expect_link ../okphotosd
if run 3-cfail env PATH="$PWD/$work/shim:$PATH" "$MAKE" build BUILD="$B" BACKEND=c OKCORE_SDK=/nonexistent GO="$PWD/$work/shim/go"; then
  bad "BACKEND=c without SDK succeeded"; else ok "BACKEND=c without SDK fails ($(grep -m1 'no OkCore SDK' "$work/3-cfail.log" | cut -c1-60))"; fi
expect_link ../okphotosd
[ "$(sig "$B/okphotos-native")" = "$c_sig" ] && ok "C output untouched by Go builds" || bad "Go build changed $B/okphotos-native"

# 4. c again, then plain make (the default) back to go, all without clean
run 4-c env PATH="$PWD/$work/shim:$PATH" "$MAKE" build BUILD="$B" BACKEND=c OKCORE_SDK="$SDK" GO="$PWD/$work/shim/go" || bad "BACKEND=c again"
expect_link ../okphotos-native
[ -s "$work/go-calls.log" ] && bad "C builds ran Go" || ok "still 0 Go calls"
if [ "$(uname -s)" = Darwin ]; then
  run 4-default "$MAKE" BUILD="$B" OKCORE_SDK="$SDK" || bad "plain make (see $work/4-default.log)"
  [ -x "$B/OKPhotos.app/Contents/Helpers/okphotosd" ] && [ -x "$B/OKPhotos.app/Contents/Helpers/okphotos-native" ] &&
    ok "plain make on macOS bundled both Go and C helpers in OKPhotos.app" || bad "plain make on macOS missing dual-backend helpers"
else
  run 4-default "$MAKE" BUILD="$B" OKCORE_SDK=/nonexistent || bad "plain make (see $work/4-default.log)"
fi
expect_link ../okphotosd
[ "$(sig "$B/okphotosd")" = "$go_sig" ] && ok "plain make: up-to-date Go daemon not rebuilt" || ok "plain make relinked okphotosd (version changed)"

# 5. empty and invalid values fail before building (the shim traps any Go call; link unchanged)
before=$(lsig "$L")
n=0
for v in "" rust C "go " GO native c,go; do n=$((n + 1))
  if run "5-bad$n" env PATH="$PWD/$work/shim:$PATH" "$MAKE" build BUILD="$B" BACKEND="$v" GO="$PWD/$work/shim/go"; then
    bad "BACKEND='$v' accepted"
  else grep -q 'BACKEND' "$work/5-bad$n.log" && ok "BACKEND='$v' refused: $(grep -m1 -o 'BACKEND[^.(]*' "$work/5-bad$n.log" | head -1)" || bad "BACKEND='$v' unclear error"; fi
done
if run 5-envempty env BACKEND= PATH="$PWD/$work/shim:$PATH" "$MAKE" build BUILD="$B" GO="$PWD/$work/shim/go"; then bad "empty BACKEND in env accepted"; else ok "empty BACKEND in environment refused"; fi
# (make run BACKEND=c is the C launch: tests/backend/launch.sh; other goals stay refused)
if run 5-run env PATH="$PWD/$work/shim:$PATH" "$MAKE" test BUILD="$B" BACKEND=c GO="$PWD/$work/shim/go"; then bad "make test BACKEND=c accepted"; else ok "make test BACKEND=c refused (build and run only)"; fi
[ "$(lsig "$L")" = "$before" ] && ok "refused values left the link as it was" || bad "a refused value changed the link"
[ -s "$work/go-calls.log" ] && bad "Go ran: $(cat "$work/go-calls.log")" || ok "0 Go calls overall from shimmed runs"

# 6. make -j4 build BACKEND=c, and refusals to write through a symlinked selected/ or over a
#    real file at selected/okphotosd (both left untouched; the next build then recovers)
C="env PATH=$PWD/$work/shim:$PATH $MAKE -j4 build BUILD=$B BACKEND=c OKCORE_SDK=$SDK GO=$PWD/$work/shim/go"
run 6-j4 $C && ok "make -j4 build BACKEND=c" || bad "make -j4 BACKEND=c (see $work/6-j4.log)"
expect_link ../okphotos-native
rm -f "$L"; echo real > "$L"
if run 6-realfile $C; then bad "real file at $L replaced"; else
  [ "$(cat "$L")" = real ] && [ ! -L "$L" ] && ok "real file at selected/okphotosd refused, kept" || bad "real file changed"; fi
rm -f "$L"; rmdir "$B/selected"; mkdir -p "$work/elsewhere"; ln -s "$PWD/$work/elsewhere" "$B/selected"
if run 6-symdir $C; then bad "symlinked selected/ written through"; else
  [ -z "$(ls -A "$work/elsewhere")" ] && ok "symlinked selected/ refused, target untouched" || bad "wrote through symlinked selected/"; fi
rm -f "$B/selected"
run 6-recover $C && ok "recovers after removal" || bad "recover (see $work/6-recover.log)"
expect_link ../okphotos-native
if [ "$(uname -s)" = Darwin ]; then
  run 6-default "$MAKE" -j4 BUILD="$B" OKCORE_SDK="$SDK" || bad "plain make -j4 (see $work/6-default.log)"
else
  run 6-default "$MAKE" -j4 BUILD="$B" OKCORE_SDK=/nonexistent || bad "plain make -j4 (see $work/6-default.log)"
fi
expect_link ../okphotosd
[ -s "$work/go-calls.log" ] && bad "C builds ran Go" || ok "0 Go calls after -j4 C builds"

if [ "$fails" = 0 ]; then echo "switch: PASS (logs: $work)"; else echo "switch: FAILED: $fails check(s) (logs: $work)"; exit 1; fi
