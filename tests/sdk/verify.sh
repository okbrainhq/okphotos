#!/bin/sh
# tests/sdk/verify.sh - isolated standalone-clone, override, unknown-platform, Go-independence,
# and negative tamper tests for vendored OkCore SDKs (`make test-sdk`).
#
# Creates an isolated temporary git repository + fresh clone under ${TMPDIR:-/tmp} (never touches
# live state, never commits to the workspace, never installs). When the host platform's SDK is
# already vendored under third_party/okcore/<os>-<arch>/, tests it directly; otherwise, if
# TEST_SDK_SRC=/path/to/sdk is given, stages it ONLY inside the temporary git snapshot to exercise
# full standalone clone builds and tamper checks before vendor SDKs are committed.
set -eu

REPO=$(cd "$(dirname "$0")/../.." && pwd -P)
cd "$REPO"
MAKE=${MAKE:-make}
KEEP=${KEEP:-0}
TEST_SDK_SRC=${TEST_SDK_SRC:-}

# Resolve Go offline (same search as root Makefile).
GOBIN=${GO:-$(command -v go 2>/dev/null || true)}
if [ -z "$GOBIN" ]; then
  for p in /opt/homebrew/bin/go /usr/local/go/bin/go /usr/local/bin/go "$HOME/.local/go/bin/go" "$HOME/.local/bin/go"; do
    [ -x "$p" ] && { GOBIN=$p; break; }
  done
fi

if command -v sha256sum >/dev/null 2>&1; then
  sha256_file() { sha256sum < "$1" | cut -c1-64; }
elif command -v shasum >/dev/null 2>&1; then
  sha256_file() { shasum -a 256 < "$1" | cut -c1-64; }
else
  echo "test-sdk: need sha256sum or shasum" >&2; exit 2
fi

W=$(mktemp -d "${TMPDIR:-/tmp}/okp-sdk-test.XXXXXX")
W=$(cd "$W" && pwd -P)
cleanup() {
  if [ "$KEEP" = "1" ]; then
    echo "test-sdk: kept scratch dir $W" >&2
  else
    chmod -R u+rwX "$W" 2>/dev/null || true
    rm -rf "$W"
  fi
}
trap cleanup EXIT
trap 'exit 130' INT TERM HUP

passes=0
fails=0
ok()  { passes=$((passes + 1)); echo "  ok   $*"; }
bad() { fails=$((fails + 1)); echo "  FAIL $*"; }

HOST_OS=$(uname -s)
HOST_ARCH=$(uname -m)
PLAT=$(sh "$REPO/third_party/okcore/resolve-sdk.sh" --platform 2>/dev/null || true)

# Build a clean git snapshot of the current workspace (including uncommitted edits, excluding build/var/.git)
# in $W/origin, then git clone it into $W/isolated/clone (with NO sibling okcore/ directory).
mkdir -p "$W/origin" "$W/isolated" "$W/home" "$W/tmp"
tar -C "$REPO" --exclude='./.git' --exclude='./build' --exclude='./var' --exclude='./.okbrain' -cf - . | tar -C "$W/origin" -xf -

SDK_MODE="none"
if [ -n "$PLAT" ] && [ -f "$W/origin/third_party/okcore/$PLAT/SHA256SUMS" ]; then
  SDK_MODE="in-workspace"
elif [ -n "$PLAT" ] && [ -n "$TEST_SDK_SRC" ] && [ -f "$TEST_SDK_SRC/SHA256SUMS" ]; then
  SDK_MODE="temp-staged"
  mkdir -p "$W/origin/third_party/okcore/$PLAT"
  cp -Rp "$TEST_SDK_SRC/." "$W/origin/third_party/okcore/$PLAT/"
  staged_pin=$(sha256_file "$W/origin/third_party/okcore/$PLAT/SHA256SUMS")
  awk -v k="OKCORE_SDK_SHA256_${PLAT}" -v v="$staged_pin" '
    $0 ~ ("^" k "[[:space:]]*:=") { print k " := " v; next }
    { print }
  ' "$W/origin/third_party/okcore/sdk.mk" > "$W/origin/third_party/okcore/sdk.mk.tmp"
  mv "$W/origin/third_party/okcore/sdk.mk.tmp" "$W/origin/third_party/okcore/sdk.mk"
fi

# Test gitignore + gitattributes with a hostile global excludesfile (*.a, bin/*, lib/*).
printf '*.a\nbin/*\nlib/*\n*.mjs\n' > "$W/global-ignore"
(
  cd "$W/origin"
  git init -q
  git config user.name "okphotos-test"
  git config user.email "test@example.invalid"
  git config core.excludesfile "$W/global-ignore"
  git add -A
  git commit -q -m "snapshot"
)

# Verify gitattributes (-text), gitignore (!*.a), executable bits (100755), full file tracking,
# and pinned SHA256SUMS + HOST for EVERY vendored platform.
for spec in \
  "darwin-arm64:Darwin:arm64" \
  "darwin-x86_64:Darwin:x86_64" \
  "linux-x86_64:Linux:x86_64" \
  "linux-aarch64:Linux:aarch64"
do
  p=${spec%%:*}
  rest=${spec#*:}
  p_os=${rest%%:*}
  p_arch=${rest#*:}
  if [ ! -d "$W/origin/third_party/okcore/$p" ]; then
    if [ "$SDK_MODE" = "in-workspace" ]; then
      bad "[$p] vendored SDK directory missing from checkout"
    fi
    continue
  fi
  attr=$(git -C "$W/origin" check-attr text -- "third_party/okcore/$p/SHA256SUMS" "third_party/okcore/$p/lib/libokcore.a")
  if printf '%s\n' "$attr" | grep -q 'SHA256SUMS: text: unset' && printf '%s\n' "$attr" | grep -q 'libokcore.a: text: unset'; then
    ok ".gitattributes sets -text on third_party/okcore/$p/**"
  else
    bad ".gitattributes text unset check failed for $p: $attr"
  fi
  if git -C "$W/origin" ls-files --error-unmatch "third_party/okcore/$p/lib/libokcore.a" >/dev/null 2>&1; then
    ok "[$p] lib/libokcore.a tracked despite global *.a ignore"
  else
    bad "[$p] lib/libokcore.a was ignored by global *.a ignore"
  fi
  manifest_count=$(wc -l < "$W/origin/third_party/okcore/$p/SHA256SUMS" | tr -d ' ')
  tracked_count=$(git -C "$W/origin" ls-files "third_party/okcore/$p" | wc -l | tr -d ' ')
  if [ "$tracked_count" = "$((manifest_count + 1))" ]; then
    ok "[$p] all $tracked_count SDK files (manifest + SHA256SUMS) tracked in Git"
  else
    bad "[$p] tracked file count $tracked_count != expected $((manifest_count + 1))"
  fi
  if git -C "$W/origin" ls-files --stage "third_party/okcore/$p/bin/ok-embed" "third_party/okcore/$p/bin/ok-sdk" | awk '$1 != "100755" { bad=1 } END { exit bad }'; then
    ok "[$p] executable bits (100755) preserved in Git for bin/ok-embed and bin/ok-sdk"
  else
    bad "[$p] executable bits not 100755 in Git index"
  fi
  p_pin=$(sed -n "s/^OKCORE_SDK_SHA256_${p}[[:space:]]*:=[[:space:]]*//p" "$W/origin/third_party/okcore/sdk.mk" | head -n 1)
  if sh "$W/origin/third_party/okcore/verify-sdk.sh" \
       --sdk "$W/origin/third_party/okcore/$p" --sha256 "$p_pin" \
       --min-version 0.4.0 --platform "$p" --source vendored \
       --host-os "$p_os" --host-arch "$p_arch" --check-host 1 --label "verify-$p" \
       --require-file include/ok/jobs.h --require-file web/live.js --require-file web/live.css; then
    ok "[$p] vendored SDK matches pinned SHA256SUMS ($p_pin) and HOST '$p_os $p_arch'"
  else
    bad "[$p] vendored SDK failed verification against sdk.mk pin"
  fi
done
if [ -n "$PLAT" ] && [ ! -d "$W/origin/third_party/okcore/$PLAT" ]; then
  attr=$(git -C "$W/origin" check-attr text -- "third_party/okcore/$PLAT/SHA256SUMS" "third_party/okcore/$PLAT/lib/libokcore.a")
  if printf '%s\n' "$attr" | grep -q 'SHA256SUMS: text: unset' && printf '%s\n' "$attr" | grep -q 'libokcore.a: text: unset'; then
    ok ".gitattributes sets -text on third_party/okcore/$PLAT/**"
  else
    bad ".gitattributes text unset check failed: $attr"
  fi
fi

# Clone into an isolated directory with NO sibling ../okcore/build/sdk.
git clone -q "$W/origin" "$W/isolated/clone"
CLONE="$W/isolated/clone"

# Verify offline clone preserves executable modes, exact bytes under core.autocrlf=true (-text),
# and all platform selectors (resolve-sdk.sh + sdk.mk) across all vendored platforms.
if [ "$SDK_MODE" != "none" ]; then
  git clone -q -c core.autocrlf=true "$W/origin" "$W/crlf-check"
  crlf_ok=1
  for spec in \
    "darwin-arm64:Darwin:arm64" \
    "darwin-x86_64:Darwin:x86_64" \
    "linux-x86_64:Linux:x86_64" \
    "linux-aarch64:Linux:aarch64"
  do
    p=${spec%%:*}
    rest=${spec#*:}
    p_os=${rest%%:*}
    p_arch=${rest#*:}
    [ -d "$W/origin/third_party/okcore/$p" ] || continue
    orig_pin=$(sha256_file "$W/origin/third_party/okcore/$p/SHA256SUMS")
    crlf_pin=$(sha256_file "$W/crlf-check/third_party/okcore/$p/SHA256SUMS")
    if [ "$crlf_pin" != "$orig_pin" ] || ! sh "$CLONE/third_party/okcore/verify-sdk.sh" \
         --sdk "$W/crlf-check/third_party/okcore/$p" --sha256 "$orig_pin" \
         --min-version 0.4.0 --platform "$p" --source vendored \
         --host-os "$p_os" --host-arch "$p_arch" --check-host 1 --label "crlf-$p" \
         --require-file include/ok/jobs.h --require-file web/live.js --require-file web/live.css; then
      bad "[$p] SDK bytes/modes corrupted under git clone -c core.autocrlf=true"
      crlf_ok=0
    fi
  done
  if [ "$crlf_ok" = "1" ]; then
    ok "exact SDK bytes & modes preserved for all vendored platforms under core.autocrlf=true (-text)"
  fi
  rm -rf "$W/crlf-check"
fi

# Verify platform selectors (resolve-sdk.sh and sdk.mk) for all 4 platforms + Linux arm64 alias.
cat > "$W/print-sdk-vars.mk" <<'MK'
include third_party/okcore/sdk.mk
.PHONY: print-sdk-vars
print-sdk-vars:
	@printf '%s|%s|%s|%s|%s\n' "$(OKCORE_PLATFORM)" "$(OKCORE_SDK)" "$(NATIVE_SDK)" "$(OKCORE_SDK_SHA256)" "$(NATIVE_SDK_SHA256)"
MK
for spec in \
  "Darwin:arm64:darwin-arm64" \
  "Darwin:x86_64:darwin-x86_64" \
  "Linux:x86_64:linux-x86_64" \
  "Linux:aarch64:linux-aarch64" \
  "Linux:arm64:linux-aarch64"
do
  s_os=${spec%%:*}
  rest=${spec#*:}
  s_arch=${rest%%:*}
  want_p=${rest#*:}
  want_path="$CLONE/third_party/okcore/$want_p"
  want_pin=$(sed -n "s/^OKCORE_SDK_SHA256_${want_p}[[:space:]]*:=[[:space:]]*//p" "$CLONE/third_party/okcore/sdk.mk" | head -n 1)
  got_sh_p=$(OKCORE_HOST_OS="$s_os" OKCORE_HOST_ARCH="$s_arch" sh "$CLONE/third_party/okcore/resolve-sdk.sh" --platform)
  got_sh_path=$(OKCORE_HOST_OS="$s_os" OKCORE_HOST_ARCH="$s_arch" sh "$CLONE/third_party/okcore/resolve-sdk.sh" --path)
  got_sh_pin=$(OKCORE_HOST_OS="$s_os" OKCORE_HOST_ARCH="$s_arch" sh "$CLONE/third_party/okcore/resolve-sdk.sh" --pin)
  got_mk=$("$MAKE" -s -C "$CLONE" -f "$W/print-sdk-vars.mk" print-sdk-vars OKCORE_HOST_OS="$s_os" OKCORE_HOST_ARCH="$s_arch")
  want_mk="${want_p}|${want_path}|${want_path}|${want_pin}|${want_pin}"
  if [ "$got_sh_p" = "$want_p" ] && [ "$got_sh_path" = "$want_path" ] && [ "$got_sh_pin" = "$want_pin" ] && [ "$got_mk" = "$want_mk" ] && [ -n "$want_pin" ]; then
    ok "selector $s_os/$s_arch -> $want_p (resolve-sdk.sh + sdk.mk, pin $want_pin)"
  else
    bad "selector $s_os/$s_arch mismatch: sh=($got_sh_p,$got_sh_path,$got_sh_pin) mk=($got_mk) want=($want_mk)"
  fi
done

# Isolated env: preserve GOCACHE/GOPATH offline, isolate HOME/TMPDIR, clear overrides.
export GOCACHE="${GOCACHE:-$([ -n "$GOBIN" ] && "$GOBIN" env GOCACHE || echo "$W/gocache")}"
export GOPATH="${GOPATH:-$([ -n "$GOBIN" ] && "$GOBIN" env GOPATH || echo "$W/gopath")}"
export GOPROXY=off GOTOOLCHAIN=local
unset OKCORE_SDK NATIVE_SDK OKCORE_SDK_SHA256 NATIVE_SDK_SHA256 OKCORE_HOST_OS OKCORE_HOST_ARCH BACKEND

run_mk() {
  tag=$1; shift
  log="$W/$tag.log"
  HOME="$W/home" TMPDIR="$W/tmp" "$MAKE" -C "$CLONE" "$@" >"$log" 2>&1
}

echo "test-sdk: scratch $W, host $HOST_OS $HOST_ARCH (platform ${PLAT:-unknown}), mode $SDK_MODE"

# 1. Go-only independence (even on an unknown platform and with broken SDK overrides).
if [ -n "$GOBIN" ]; then
  if run_mk go-only build BACKEND=go GO="$GOBIN" OKCORE_HOST_OS=Linux OKCORE_HOST_ARCH=riscv64 OKCORE_SDK=/nonexistent NATIVE_SDK=/nonexistent; then
    ok "BACKEND=go succeeds independently on unknown platform without SDK"
  else
    bad "BACKEND=go failed (see $W/go-only.log): $(tail -n 3 "$W/go-only.log")"
  fi
fi

# 2. Unknown platform helpful error (both native and pilot).
if run_mk unk-native native OKCORE_HOST_OS=Linux OKCORE_HOST_ARCH=riscv64; then
  bad "native unexpectedly succeeded on unknown platform"
elif grep -q "Linux riscv64" "$W/unk-native.log" && grep -q "BACKEND=go" "$W/unk-native.log"; then
  ok "unknown platform fails with helpful error on make native"
else
  bad "unknown platform error unclear: $(cat "$W/unk-native.log")"
fi

if run_mk unk-pilot okcore-pilot OKCORE_HOST_OS=Linux OKCORE_HOST_ARCH=riscv64; then
  bad "okcore-pilot unexpectedly succeeded on unknown platform"
elif grep -q "Linux riscv64" "$W/unk-pilot.log" && grep -q "BACKEND=go" "$W/unk-pilot.log"; then
  ok "unknown platform fails with helpful error on make okcore-pilot"
else
  bad "unknown platform pilot error unclear: $(cat "$W/unk-pilot.log")"
fi

# 3. Conflicting OKCORE_SDK and NATIVE_SDK overrides rejected.
if run_mk conflict native OKCORE_SDK=/tmp/a NATIVE_SDK=/tmp/b; then
  bad "conflicting OKCORE_SDK and NATIVE_SDK accepted"
elif grep -q "differ; give one of them" "$W/conflict.log"; then
  ok "conflicting OKCORE_SDK and NATIVE_SDK rejected"
else
  bad "conflicting override error unclear: $(cat "$W/conflict.log")"
fi

# 4. If no SDK is present yet in this checkout and no TEST_SDK_SRC was supplied, verify we never
#    fall back to a sibling ../okcore/build/sdk or stale build/okcore-0.4.2, then stop cleanly.
if [ "$SDK_MODE" = "none" ]; then
  mkdir -p "$W/isolated/okcore/build/sdk" "$CLONE/build/okcore-0.4.2"
  printf '0.4.2\n' > "$W/isolated/okcore/build/sdk/VERSION"
  printf '0.4.2\n' > "$CLONE/build/okcore-0.4.2/VERSION"
  if run_mk no-fallback native; then
    bad "native succeeded without vendored SDK"
  elif grep -q "third_party/okcore/$PLAT" "$W/no-fallback.log"; then
    ok "missing vendored SDK fails cleanly on third_party/okcore/$PLAT (ignores sibling & stale build/)"
  else
    bad "unexpected missing-SDK error: $(cat "$W/no-fallback.log")"
  fi
  echo "test-sdk: NOTE: no vendored SDK present for $PLAT yet; pass TEST_SDK_SRC=/path/to/sdk to run full build + tamper suite"
  echo "test-sdk: $passes ok, $fails failed"
  [ "$fails" = 0 ]
  exit $?
fi

SDK_IN_CLONE="$CLONE/third_party/okcore/$PLAT"
PIN=$(sha256_file "$SDK_IN_CLONE/SHA256SUMS")

# 5. Standalone clone build: make native with NO siblings, NO overrides, and trapped Go shim.
mkdir -p "$W/shim"
cat > "$W/shim/go" <<SHIM
#!/bin/sh
echo "go \$*" >> "$W/go-calls.log"
exit 97
SHIM
chmod 755 "$W/shim/go"

if PATH="$W/shim:$PATH" run_mk standalone-native native GO="$W/shim/go"; then
  if [ -x "$CLONE/build/okphotos-native" ] && [ ! -s "$W/go-calls.log" ] && grep -qF "$SDK_IN_CLONE/include" "$CLONE/build/native/sdk.stamp"; then
    ok "standalone clone make native succeeded with in-tree SDK and 0 Go calls"
  else
    bad "standalone make native missing binary or used wrong SDK"
  fi
else
  bad "standalone clone make native failed (see $W/standalone-native.log): $(tail -n 5 "$W/standalone-native.log")"
fi

# 6. Plant poisoned sibling ../okcore/build/sdk and stale build/okcore-0.4.2; verify in-tree still preferred.
mkdir -p "$W/isolated/okcore/build/sdk/bin" "$CLONE/build/okcore-0.4.2/bin"
printf '0.4.2\n' > "$W/isolated/okcore/build/sdk/VERSION"
printf '0.4.2\n' > "$CLONE/build/okcore-0.4.2/VERSION"
printf 'POISON\n' > "$W/isolated/okcore/build/sdk/SHA256SUMS"
printf 'POISON\n' > "$CLONE/build/okcore-0.4.2/SHA256SUMS"

if PATH="$W/shim:$PATH" run_mk prefer-intree native BUILD=build-pref GO="$W/shim/go"; then
  if grep -qF "$SDK_IN_CLONE/include" "$CLONE/build-pref/native/sdk.stamp"; then
    ok "in-tree SDK preferred even when sibling ../okcore/build/sdk and build/okcore-0.4.2 exist"
  else
    bad "did not use in-tree SDK when sibling/stale existed"
  fi
else
  bad "prefer-intree failed (see $W/prefer-intree.log): $(tail -n 5 "$W/prefer-intree.log")"
fi
rm -rf "$W/isolated/okcore" "$CLONE/build/okcore-0.4.2"

# 7. Standalone clone make build (full default build: Go + on macOS dual-backend OKPhotos.app, NO overrides).
if [ -n "$GOBIN" ]; then
  if run_mk standalone-build build BUILD=build-full GO="$GOBIN"; then
    if [ -x "$CLONE/build-full/okphotosd" ] && [ -L "$CLONE/build-full/selected/okphotosd" ]; then
      if [ "$HOST_OS" = "Darwin" ]; then
        if [ -x "$CLONE/build-full/OKPhotos.app/Contents/Helpers/okphotos-native" ] && [ -x "$CLONE/build-full/OKPhotos.app/Contents/Helpers/okphotosd" ]; then
          ok "standalone clone make build succeeded (okphotosd + okphotos-native + OKPhotos.app)"
        else
          bad "standalone make build on macOS missing bundled helpers"
        fi
      else
        ok "standalone clone make build succeeded (okphotosd)"
      fi
    else
      bad "standalone make build missing outputs"
    fi
  else
    bad "standalone clone make build failed (see $W/standalone-build.log): $(tail -n 5 "$W/standalone-build.log")"
  fi
fi

# 8. Explicit overrides OKCORE_SDK and NATIVE_SDK (including trusted custom local SDK + NATIVE_SDK_SHA256).
EXT_SDK="$W/ext-sdk"
cp -Rp "$SDK_IN_CLONE" "$EXT_SDK"
if PATH="$W/shim:$PATH" run_mk ov-okcore native BUILD=build-ov1 OKCORE_SDK="$EXT_SDK" GO="$W/shim/go"; then
  grep -qF "$EXT_SDK/include" "$CLONE/build-ov1/native/sdk.stamp" && ok "explicit OKCORE_SDK override works" || bad "OKCORE_SDK not recorded"
else
  bad "explicit OKCORE_SDK override failed: $(tail -n 5 "$W/ov-okcore.log")"
fi

if PATH="$W/shim:$PATH" run_mk ov-native native BUILD=build-ov2 NATIVE_SDK="$EXT_SDK" GO="$W/shim/go"; then
  grep -qF "$EXT_SDK/include" "$CLONE/build-ov2/native/sdk.stamp" && ok "explicit NATIVE_SDK override works" || bad "NATIVE_SDK not recorded"
else
  bad "explicit NATIVE_SDK override failed: $(tail -n 5 "$W/ov-native.log")"
fi

# Trusted local override with custom SHA256SUMS (regenerate SHA256SUMS after benign README edit).
CUSTOM_SDK="$W/custom-sdk"
cp -Rp "$SDK_IN_CLONE" "$CUSTOM_SDK"
printf '\n# local trusted test\n' >> "$CUSTOM_SDK/README.md"
(
  cd "$CUSTOM_SDK"
  find . -type f ! -path ./SHA256SUMS -print | while IFS= read -r rel; do
    h=$(sha256_file "$rel")
    printf '%s  %s\n' "$h" "${rel#./}"
  done | LC_ALL=C sort -k2 > SHA256SUMS
)
CUSTOM_PIN=$(sha256_file "$CUSTOM_SDK/SHA256SUMS")

if run_mk ov-custom-unpinned native BUILD=build-ov3 NATIVE_SDK="$CUSTOM_SDK"; then
  bad "custom SDK succeeded without matching NATIVE_SDK_SHA256"
elif grep -q "not the pinned" "$W/ov-custom-unpinned.log"; then
  ok "custom SDK rejected without matching NATIVE_SDK_SHA256"
else
  bad "unexpected error for unpinned custom SDK: $(cat "$W/ov-custom-unpinned.log")"
fi

if PATH="$W/shim:$PATH" run_mk ov-custom-pinned native BUILD=build-ov3 NATIVE_SDK="$CUSTOM_SDK" NATIVE_SDK_SHA256="$CUSTOM_PIN" GO="$W/shim/go"; then
  ok "trusted override with explicit NATIVE_SDK_SHA256 succeeds"
else
  bad "trusted override with explicit NATIVE_SDK_SHA256 failed: $(tail -n 5 "$W/ov-custom-pinned.log")"
fi

# 9. Negative tamper tests (verify-before-execute!).
make_tamper_copy() {
  dst="$W/tamper-$1"
  rm -rf "$dst"
  cp -Rp "$SDK_IN_CLONE" "$dst"
  printf '%s\n' "$dst"
}

# 9a. Tampered bin/ok-sdk must NEVER execute!
T=$(make_tamper_copy oksdk)
MARK="$W/mark-oksdk"
printf '#!/bin/sh\ntouch %s\nexit 0\n' "$MARK" > "$T/bin/ok-sdk"
chmod 755 "$T/bin/ok-sdk"
if run_mk t-oksdk native BUILD=build-t1 NATIVE_SDK="$T"; then
  bad "tampered bin/ok-sdk accepted"
elif [ -e "$MARK" ]; then
  bad "CRITICAL: tampered bin/ok-sdk was EXECUTED!"
else
  ok "tamper: modified bin/ok-sdk rejected without executing it"
fi

# 9b. Tampered bin/ok-embed must NEVER execute!
T=$(make_tamper_copy okembed)
MARK="$W/mark-okembed"
printf '#!/bin/sh\ntouch %s\nexit 0\n' "$MARK" > "$T/bin/ok-embed"
chmod 755 "$T/bin/ok-embed"
if run_mk t-okembed native BUILD=build-t2 NATIVE_SDK="$T"; then
  bad "tampered bin/ok-embed accepted"
elif [ -e "$MARK" ]; then
  bad "CRITICAL: tampered bin/ok-embed was EXECUTED!"
else
  ok "tamper: modified bin/ok-embed rejected without executing it"
fi

# 9c. Tampered bin/ok-embed + re-signed SHA256SUMS (wrong pinned digest) must fail BEFORE executing!
T=$(make_tamper_copy manifest)
MARK="$W/mark-manifest"
printf '#!/bin/sh\ntouch %s\nexit 0\n' "$MARK" > "$T/bin/ok-embed"
chmod 755 "$T/bin/ok-embed"
(
  cd "$T"
  find . -type f ! -path ./SHA256SUMS -print | while IFS= read -r rel; do
    h=$(sha256_file "$rel")
    printf '%s  %s\n' "$h" "${rel#./}"
  done | LC_ALL=C sort -k2 > SHA256SUMS
)
if run_mk t-manifest native BUILD=build-t3 NATIVE_SDK="$T"; then
  bad "re-hashed tampered SDK accepted despite pinned digest mismatch"
elif [ -e "$MARK" ]; then
  bad "CRITICAL: re-hashed tampered bin/ok-embed was EXECUTED!"
elif grep -q "not the pinned" "$W/t-manifest.log"; then
  ok "tamper: re-hashed SHA256SUMS rejected at pinned digest check without executing anything"
else
  bad "tamper: unexpected manifest error: $(cat "$W/t-manifest.log")"
fi

# 9d. Tampered lib/libokcore.a (1 byte appended).
T=$(make_tamper_copy liba)
printf 'X' >> "$T/lib/libokcore.a"
if run_mk t-liba native BUILD=build-t4 NATIVE_SDK="$T"; then
  bad "tampered lib/libokcore.a accepted"
elif grep -q "modified: lib/libokcore.a" "$W/t-liba.log"; then
  ok "tamper: modified lib/libokcore.a rejected"
else
  bad "tamper: unexpected libokcore.a error: $(cat "$W/t-liba.log")"
fi

# 9e. Spurious extra file inside vendored SDK.
printf 'junk\n' > "$SDK_IN_CLONE/spurious.txt"
if run_mk t-spurious native BUILD=build-t5; then
  bad "spurious file in vendored SDK accepted"
elif grep -q "unlisted: spurious.txt" "$W/t-spurious.log"; then
  ok "tamper: spurious file in vendored SDK rejected"
else
  bad "tamper: unexpected spurious-file error: $(cat "$W/t-spurious.log")"
fi
rm -f "$SDK_IN_CLONE/spurious.txt"

# 9f. Spurious empty directory inside vendored SDK.
mkdir -p "$SDK_IN_CLONE/spurious-dir"
if run_mk t-emptydir native BUILD=build-t6; then
  bad "spurious empty dir in vendored SDK accepted"
elif grep -q "spurious empty directory" "$W/t-emptydir.log"; then
  ok "tamper: spurious empty directory in vendored SDK rejected"
else
  bad "tamper: unexpected empty-dir error: $(cat "$W/t-emptydir.log")"
fi
rmdir "$SDK_IN_CLONE/spurious-dir"

# 9g. Symlink inside SDK (even pointing to identical valid bytes).
T=$(make_tamper_copy symlink)
cp "$T/LICENSE" "$W/ext-license"
rm -f "$T/LICENSE"
ln -s "$W/ext-license" "$T/LICENSE"
if run_mk t-symlink native BUILD=build-t7 NATIVE_SDK="$T"; then
  bad "symlink inside SDK accepted"
elif grep -q "non-regular file or symlink" "$W/t-symlink.log"; then
  ok "tamper: symlink inside SDK rejected"
else
  bad "tamper: unexpected symlink error: $(cat "$W/t-symlink.log")"
fi

# 9h. Missing executable bit on bin/ok-embed.
T=$(make_tamper_copy noexec)
chmod 644 "$T/bin/ok-embed"
if run_mk t-noexec native BUILD=build-t8 NATIVE_SDK="$T"; then
  bad "non-executable bin/ok-embed accepted"
elif grep -q "not executable" "$W/t-noexec.log"; then
  ok "tamper: non-executable bin/ok-embed rejected"
else
  bad "tamper: unexpected noexec error: $(cat "$W/t-noexec.log")"
fi

# 9i. Empty or malformed NATIVE_SDK_SHA256 rejected.
if run_mk t-emptypin native BUILD=build-t9 NATIVE_SDK="$EXT_SDK" NATIVE_SDK_SHA256=; then
  bad "empty NATIVE_SDK_SHA256 accepted"
else
  ok "tamper: empty NATIVE_SDK_SHA256 rejected"
fi
if run_mk t-badpin native BUILD=build-t9 NATIVE_SDK="$EXT_SDK" NATIVE_SDK_SHA256=not-hex; then
  bad "malformed NATIVE_SDK_SHA256 accepted"
else
  ok "tamper: malformed NATIVE_SDK_SHA256 rejected"
fi

# 9j. Wrong-host SDK rejected even with matching pin.
T=$(make_tamper_copy wronghost)
printf 'Plan9 mips\n' > "$T/HOST"
(
  cd "$T"
  find . -type f ! -path ./SHA256SUMS -print | while IFS= read -r rel; do
    h=$(sha256_file "$rel")
    printf '%s  %s\n' "$h" "${rel#./}"
  done | LC_ALL=C sort -k2 > SHA256SUMS
)
WRONG_PIN=$(sha256_file "$T/SHA256SUMS")
if run_mk t-wronghost native BUILD=build-t10 NATIVE_SDK="$T" NATIVE_SDK_SHA256="$WRONG_PIN"; then
  bad "wrong-host SDK accepted"
elif grep -q "built for host 'Plan9 mips'" "$W/t-wronghost.log"; then
  ok "tamper: wrong-host SDK rejected"
else
  bad "tamper: unexpected wrong-host error: $(cat "$W/t-wronghost.log")"
fi

# 9k. Pilot target (make okcore-pilot) also verifies before executing bin/ok-embed.
T=$(make_tamper_copy pilot-tamper)
MARK="$W/mark-pilot"
printf '#!/bin/sh\ntouch %s\nexit 0\n' "$MARK" > "$T/bin/ok-embed"
chmod 755 "$T/bin/ok-embed"
if run_mk t-pilot okcore-pilot BUILD=build-t11 OKCORE_SDK="$T"; then
  bad "pilot accepted tampered bin/ok-embed"
elif [ -e "$MARK" ]; then
  bad "CRITICAL: pilot EXECUTED tampered bin/ok-embed!"
else
  ok "tamper: make okcore-pilot rejects tampered bin/ok-embed without executing it"
fi

echo "test-sdk: $passes ok, $fails failed"
[ "$fails" = 0 ]
