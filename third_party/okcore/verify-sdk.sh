#!/bin/sh
# third_party/okcore/verify-sdk.sh - verify an OkCore SDK BEFORE executing anything inside it.
#
# Verification order (strict, never executes anything from --sdk):
#   1. Confirm SDK directory and regular SHA256SUMS file exist.
#   2. Validate and check the pinned sha256 digest of SHA256SUMS FIRST.
#   3. Validate SHA256SUMS format, required SDK files, absence of symlinks/non-regular files,
#      absence of empty/spurious directories, and exact sha256 match of EVERY file in the SDK.
#   4. Check executable bits on bin/ok-embed and bin/ok-sdk, minimum VERSION, and matching HOST.
set -eu

label="okcore"
sdk=""
pin=""
min_ver="0.4.0"
platform=""
host_os=""
host_arch=""
source_kind="vendored"
check_host="1"
extra_required=""

usage() {
  echo "usage: verify-sdk.sh --sdk DIR --sha256 HEX --min-version VER [--platform PLAT] [--host-os OS] [--host-arch ARCH] [--source vendored|override] [--label NAME] [--require-file PATH]... [--check-host 0|1]" >&2
  exit 2
}

while [ $# -gt 0 ]; do
  case "$1" in
    --sdk)          [ $# -ge 2 ] || usage; sdk=$2; shift 2 ;;
    --sha256)       [ $# -ge 2 ] || usage; pin=$2; shift 2 ;;
    --min-version)  [ $# -ge 2 ] || usage; min_ver=$2; shift 2 ;;
    --platform)     [ $# -ge 2 ] || usage; platform=$2; shift 2 ;;
    --host-os)      [ $# -ge 2 ] || usage; host_os=$2; shift 2 ;;
    --host-arch)    [ $# -ge 2 ] || usage; host_arch=$2; shift 2 ;;
    --source)       [ $# -ge 2 ] || usage; source_kind=$2; shift 2 ;;
    --label)        [ $# -ge 2 ] || usage; label=$2; shift 2 ;;
    --require-file) [ $# -ge 2 ] || usage; extra_required="$extra_required $2"; shift 2 ;;
    --check-host)   [ $# -ge 2 ] || usage; check_host=$2; shift 2 ;;
    *) usage ;;
  esac
done

[ -n "$host_os" ] || host_os=$(uname -s)
[ -n "$host_arch" ] || host_arch=$(uname -m)

die() {
  echo "$label: $*" >&2
  exit 1
}

if command -v sha256sum >/dev/null 2>&1; then
  hash_stdin() { sha256sum | cut -c1-64; }
elif command -v shasum >/dev/null 2>&1; then
  hash_stdin() { shasum -a 256 | cut -c1-64; }
elif command -v sha256 >/dev/null 2>&1; then
  hash_stdin() { sha256 -q | cut -c1-64; }
else
  die "need sha256sum, shasum or sha256 to verify OkCore SDK"
fi

# 1. SDK path presence and unknown-platform guidance.
if [ -z "$sdk" ]; then
  if [ "$source_kind" = "override" ]; then
    die "OKCORE_SDK / NATIVE_SDK override is empty; pass a valid SDK directory or unset it to use third_party/okcore/<os>-<arch>"
  fi
  echo "$label: no vendored OkCore 0.4.2 SDK for host platform '$host_os $host_arch'" >&2
  echo "  supported vendored platforms: darwin-arm64, darwin-x86_64, linux-x86_64, linux-aarch64" >&2
  echo "  pass an explicit verified SDK with OKCORE_SDK=/path/to/sdk NATIVE_SDK_SHA256=<64-hex>" >&2
  echo "  (or NATIVE_SDK=/path/to/sdk NATIVE_SDK_SHA256=<64-hex>); for Go-only builds use: make build BACKEND=go" >&2
  exit 1
fi

if [ ! -d "$sdk" ] || [ ! -e "$sdk/SHA256SUMS" ]; then
  if [ "$source_kind" = "vendored" ]; then
    echo "$label: no OkCore SDK at $sdk (platform ${platform:-$host_os-$host_arch})" >&2
    echo "  the vendored OkCore 0.4.2 SDK for ${platform:-$host_os-$host_arch} is not present in this checkout." >&2
    echo "  pass an explicit verified SDK with OKCORE_SDK=/path/to/sdk NATIVE_SDK_SHA256=<64-hex>" >&2
    echo "  (or NATIVE_SDK=...); for Go-only builds use: make build BACKEND=go" >&2
  else
    echo "$label: no OkCore SDK at $sdk (OKCORE_SDK=... or NATIVE_SDK=...)" >&2
  fi
  exit 1
fi

if [ -L "$sdk/SHA256SUMS" ] || [ ! -f "$sdk/SHA256SUMS" ]; then
  die "$sdk/SHA256SUMS must be a regular file (not a symlink)"
fi

# 2. Verify the pinned sha256 digest of SHA256SUMS FIRST, before reading/hashing SDK files or executing anything.
got_manifest=$(hash_stdin < "$sdk/SHA256SUMS")
if [ -z "$pin" ]; then
  if [ "$source_kind" = "vendored" ] && [ -n "$platform" ]; then
    echo "$label: no pinned SHA256SUMS digest in third_party/okcore/sdk.mk for platform '$platform'" >&2
    echo "  (SDK at $sdk has SHA256SUMS sha256 $got_manifest)" >&2
    echo "  pass NATIVE_SDK_SHA256=$got_manifest to pin a trusted local SDK, or use: make build BACKEND=go" >&2
  else
    echo "$label: NATIVE_SDK_SHA256 must be the 64-digit lowercase hex sha256 of the SDK's SHA256SUMS" >&2
    echo "  (pass NATIVE_SDK_SHA256=$got_manifest to pin a trusted local SDK)" >&2
  fi
  exit 1
fi

if ! printf '%s\n' "$pin" | grep -Eqx '[0-9a-f]{64}'; then
  die "NATIVE_SDK_SHA256 must be the 64-digit lowercase hex sha256 of the SDK's SHA256SUMS (got '$pin')"
fi

if [ "$got_manifest" != "$pin" ]; then
  echo "$label: $sdk/SHA256SUMS has sha256 $got_manifest, not the pinned $pin" >&2
  echo "  (pinned in third_party/okcore/sdk.mk; pass NATIVE_SDK_SHA256=$got_manifest to pin a trusted local SDK)" >&2
  exit 1
fi

# 3. Validate SHA256SUMS syntax, required files, file types, and exact file hashes.
bad_line=$(awk '
  !/^[0-9a-f]{64}  [^\/].*$/ { print NR ": " $0; exit }
  {
    p = substr($0, 67)
    if (p == ".." || index(p, "/../") > 0 || substr(p, 1, 3) == "../" || substr(p, length(p) - 2) == "/..") {
      print NR ": " $0; exit
    }
  }
' "$sdk/SHA256SUMS")
[ -z "$bad_line" ] || die "$sdk/SHA256SUMS has malformed entry at line $bad_line"

base_required="VERSION HOST LICENSE Makefile README.md bin/ok-embed bin/ok-sdk lib/libokcore.a include/ok/ok.h web/ok.css web/ok.js"
all_required="$base_required$extra_required"
lost=$(awk -v req="$all_required" '
  BEGIN { n = split(req, r, /[ \t\n]+/) }
  { have[substr($0, 67)] = 1 }
  END { for (i = 1; i <= n; i++) if (r[i] != "" && !(r[i] in have)) print "  required: " r[i] }
' "$sdk/SHA256SUMS")
if [ -n "$lost" ]; then
  printf '%s\n' "$lost" >&2
  die "$sdk/SHA256SUMS lacks required SDK files"
fi

# Reject symlinks, FIFOs, sockets, or devices anywhere inside the SDK.
# For vendored SDKs nothing is pruned (zero spurious files/dirs); for override SDKs match ok-sdk by pruning ./build.
if [ "$source_kind" = "vendored" ]; then
  odd=$(cd "$sdk" && find . ! -type d ! -type f -print) || die "$sdk: failed to scan files"
  empty_dirs=$(cd "$sdk" && find . -mindepth 1 -type d -empty -print) || die "$sdk: failed to scan directories"
else
  odd=$(cd "$sdk" && find . -path ./build -prune -o ! -type d ! -type f -print) || die "$sdk: failed to scan files"
  empty_dirs=$(cd "$sdk" && find . -mindepth 1 -path ./build -prune -o -type d -empty -print) || die "$sdk: failed to scan directories"
fi
[ -z "$odd" ] || die "$sdk: non-regular file or symlink found: $odd"
[ -z "$empty_dirs" ] || die "$sdk: spurious empty directory found: $empty_dirs"

vt=$(mktemp "${TMPDIR:-/tmp}/okcore-verify.XXXXXX") || die "cannot create temp file"
vt_list="$vt.list"
vt_raw="$vt.raw"
trap 'rm -f "$vt" "$vt_list" "$vt_raw"' EXIT HUP INT TERM

# Hash every regular file under $sdk (except ./SHA256SUMS) in sorted relative path order.
if [ "$source_kind" = "vendored" ]; then
  (cd "$sdk" && find . -type f ! -path ./SHA256SUMS -print) > "$vt_list" || die "$sdk: failed to list files"
else
  (cd "$sdk" && find . -path ./build -prune -o -type f ! -path ./SHA256SUMS -print) > "$vt_list" || die "$sdk: failed to list files"
fi
: > "$vt_raw"
while IFS= read -r rel; do
  [ -n "$rel" ] || continue
  h=$(hash_stdin < "$sdk/$rel") || die "$sdk: cannot hash $rel"
  clean=${rel#./}
  printf '%s  %s\n' "$h" "$clean" >> "$vt_raw"
done < "$vt_list"
LC_ALL=C sort -k2 "$vt_raw" > "$vt" || die "$sdk: cannot sort hashes"

if ! cmp -s "$vt" "$sdk/SHA256SUMS"; then
  awk '
    NR == FNR { want[substr($0, 67)] = substr($0, 1, 64); next }
    { have[substr($0, 67)] = substr($0, 1, 64) }
    END {
      for (p in want) {
        if (!(p in have)) print "  missing: " p
        else if (want[p] != have[p]) print "  modified: " p
      }
      for (p in have) {
        if (!(p in want)) print "  unlisted: " p
      }
    }
  ' "$sdk/SHA256SUMS" "$vt" | LC_ALL=C sort >&2
  die "$sdk: does not match pinned SHA256SUMS"
fi

# 4. Check executable bits, VERSION, and HOST (still without executing anything inside $sdk).
[ -x "$sdk/bin/ok-embed" ] || die "$sdk/bin/ok-embed is not executable (chmod 755 required)"
[ -x "$sdk/bin/ok-sdk" ] || die "$sdk/bin/ok-sdk is not executable (chmod 755 required)"

sdk_ver=$(cat "$sdk/VERSION")
if ! awk -v v="$sdk_ver" -v m="$min_ver" 'BEGIN {
  nv = split(v, a, "."); nm = split(m, b, ".")
  if (nv < 2 || nm < 2) exit 1
  for (i = 1; i <= 3; i++) {
    av = (i <= nv ? a[i] : 0)
    bv = (i <= nm ? b[i] : 0)
    if (av !~ /^[0-9]+$/ || bv !~ /^[0-9]+$/) exit 1
    if (av + 0 > bv + 0) exit 0
    if (av + 0 < bv + 0) exit 1
  }
  exit 0
}'; then
  die "$sdk is OkCore SDK '$sdk_ver'; need $min_ver+"
fi

if [ "$check_host" = "1" ]; then
  sdk_host=$(cat "$sdk/HOST")
  want_arch="$host_arch"
  if [ "$host_os" = "Linux" ] && [ "$want_arch" = "arm64" ]; then
    want_arch="aarch64"
  fi
  want_host="$host_os $want_arch"
  if [ "$sdk_host" != "$want_host" ]; then
    die "$sdk is built for host '$sdk_host', not '$want_host'"
  fi
fi

exit 0
