#!/bin/sh
# Paired thumbnail benchmark: the C pilot (build/okphotos-grid) against the production Go
# handlers (pilot/compare/goref) on identical bytes. See pilot/compare/README.md.
#
#   sh pilot/compare/run.sh
#
# Environment (all optional):
#   OKCORE_SDK       verified OkCore 0.2.x/0.3.x SDK with bin/ok-compare.mjs, used for the grid and the
#                    timing (default build/okcore-0.3.0; fetched from OKCORE_SDK_SRC if missing)
#   OKCORE_SDK_SRC   local, read-only SDK to fetch from (default ../okcore/build/sdk, the sibling
#                    okcore checkout)
#   COMPARE_ASSETS   fixture size (default 300, 12..100000)
#   COMPARE_ROUNDS   ok-compare --rounds (default 6)
#   COMPARE_REQUESTS ok-compare --requests (default 200)
#   COMPARE_CONC     ok-compare --concurrency (default 1,4)
#
# Offline: GOTOOLCHAIN=local GOPROXY=off, no external hosts; both servers listen on 127.0.0.1
# ephemeral ports and every request goes to those numeric URLs. Everything runs in a private
# directory made by mktemp -d under build/compare/ (removed on exit; nothing else is ever
# removed); only the result log is kept in build/compare/results/. Exit status: 0 only when every step, both servers' clean stops and
# the cleanup succeeded.
set -eu

die() { echo "compare: $*" >&2; exit 1; }
say() { echo "compare: $*" >&2; }

TOP=$(cd "$(dirname "$0")/../.." && pwd -P)
cd "$TOP"
[ -f pilot/compare/goref/main.go ] && [ -f pilot/fixture/seed.sh ] || die "run from an okphotos checkout"
BUILD=$TOP/build
OKCORE_SDK=${OKCORE_SDK:-$BUILD/okcore-0.3.0}
OKCORE_SDK_SRC=${OKCORE_SDK_SRC:-$TOP/../okcore/build/sdk}
ASSETS=${COMPARE_ASSETS:-300}
ROUNDS=${COMPARE_ROUNDS:-6}
REQUESTS=${COMPARE_REQUESTS:-200}
CONC=${COMPARE_CONC:-1,4}
case $ASSETS in ''|*[!0-9]*) die "COMPARE_ASSETS must be a number";; esac

export GOTOOLCHAIN=local GOPROXY=off GOFLAGS=-mod=readonly GOTELEMETRY=off
unset HTTP_PROXY HTTPS_PROXY ALL_PROXY http_proxy https_proxy all_proxy
export NO_PROXY=127.0.0.1 no_proxy=127.0.0.1

for t in make cc node curl jq sqlite3 sha256sum; do
  command -v "$t" >/dev/null || die "$t not found"
done
GO=${GO:-$(command -v go || true)}
[ -n "$GO" ] || for p in "$HOME/.local/go/bin/go" "$HOME/.local/bin/go"; do [ -x "$p" ] && GO=$p && break; done
[ -n "$GO" ] && [ -x "$GO" ] || die "Go not found (set GO=/path/to/go)"

# Every request goes to our own numeric loopback port, never through a proxy.
CURL="curl -q --noproxy 127.0.0.1 -g -sS --max-time 20"

RUN='' CPID='' GPID=''   # RUN is set only once mktemp -d has created it for this run
cleanup() {
  rc=$?
  set +e
  trap - EXIT INT TERM HUP
  if [ -n "$CPID" ]; then kill -TERM "$CPID" 2>/dev/null; wait "$CPID"; s=$?
    [ $s -eq 0 ] || { say "okphotos-grid exited with $s"; [ $rc -ne 0 ] || rc=1; }; fi
  if [ -n "$GPID" ]; then exec 9>&-; kill -TERM "$GPID" 2>/dev/null; wait "$GPID"; s=$?
    [ $s -eq 0 ] || { say "goref exited with $s"; [ $rc -ne 0 ] || rc=1; }; fi
  if [ -n "$RUN" ]; then rm -rf "$RUN" || { say "cannot remove $RUN"; [ $rc -ne 0 ] || rc=1; }; fi
  exit $rc
}
trap cleanup EXIT
trap 'exit 130' INT TERM HUP

# 1. One verified OkCore 0.2.x or 0.3.x SDK with the built-in comparator (fetched offline if missing; an
# existing copy is never overwritten), then the core, the grid and the Go reference.
if [ ! -e "$OKCORE_SDK" ]; then
  [ -f "$OKCORE_SDK_SRC/bin/ok-sdk" ] || die "no OkCore SDK at $OKCORE_SDK_SRC (OKCORE_SDK_SRC=...)"
  make -s -C "$OKCORE_SDK_SRC" fetch DEST="$OKCORE_SDK" >&2 || die "SDK fetch into $OKCORE_SDK failed"
fi
[ -f "$OKCORE_SDK/bin/ok-sdk" ] && sh "$OKCORE_SDK/bin/ok-sdk" verify "$OKCORE_SDK" >/dev/null ||
  die "$OKCORE_SDK does not verify against its SHA256SUMS"
case $(cat "$OKCORE_SDK/VERSION") in 0.2.*|0.3.*) ;; *) die "$OKCORE_SDK is SDK $(cat "$OKCORE_SDK/VERSION"), want 0.2.x or 0.3.x";; esac
TOOL=$OKCORE_SDK/bin/ok-compare.mjs
grep -q '  bin/ok-compare\.mjs$' "$OKCORE_SDK/SHA256SUMS" ||
  die "$OKCORE_SDK has no bin/ok-compare.mjs (stale SDK copy? remove it to refetch from $OKCORE_SDK_SRC)"
say "building (core, okphotos-grid, goref)"
make -s core okcore-pilot OKCORE_SDK="$OKCORE_SDK" >&2
mkdir -p "$BUILD/compare/results"
CGO_ENABLED=1 CGO_CFLAGS="-g -O2 -I$TOP/core/include -DOKP_LIB_STAMP=$(cksum < "$BUILD/libokphoto.a" | tr -c '0-9\n' '_')" \
  CGO_LDFLAGS="-L$BUILD" "$GO" build -tags okpcompare -o "$BUILD/compare/goref" ./pilot/compare/goref

# 2. A fresh fixture (synthetic images from the core only) in a fresh run directory.
d=$(mktemp -d "$BUILD/compare/run.XXXXXX") && [ -d "$d" ] || die "mktemp -d under $BUILD/compare failed"
RUN=$d
ROOT=$RUN/root
say "seeding $ASSETS assets"
sh pilot/fixture/seed.sh "$BUILD/okphotoctl" internal/catalog/migrations "$ROOT" "$ASSETS" >&2

# 3. Eligible thumbnails: JPEG originals, not trashed or damaged, original present with its
# catalog SHA-256 and size, and a cached thumbnail at the current edit_rev. Everything else
# (stale, missing, trashed, RAW/video/TIFF) is left out of the timing.
DB="file:$ROOT/state/catalog/okphotos.db?mode=ro&immutable=1"
sqlite3 -readonly -separator ' ' "$DB" \
  "SELECT lower(hex(sha256)), edit_rev, size, kind, (trashed_at IS NOT NULL), damaged FROM assets ORDER BY id" \
  > "$RUN/assets.txt"
mkdir -p "$RUN/in/thumbs"
: > "$RUN/eligible.txt"
n_all=0 n_kind=0 n_trash=0 n_orig=0 n_stale=0 n_miss=0
while read -r sha rev size kind trashed damaged; do
  n_all=$((n_all + 1))
  [ "$kind" = jpeg ] || { n_kind=$((n_kind + 1)); continue; }
  [ "$trashed" = 0 ] && [ "$damaged" = 0 ] || { n_trash=$((n_trash + 1)); continue; }
  o=$ROOT/state/inbox/i_00001/$sha.jpg
  if [ ! -f "$o" ] || [ -L "$o" ] || [ "$(wc -c < "$o" | tr -d ' ')" != "$size" ] ||
     [ "$(sha256sum < "$o" | cut -c1-64)" != "$sha" ]; then n_orig=$((n_orig + 1)); continue; fi
  shard=$(printf %s "$sha" | cut -c1-2)/$(printf %s "$sha" | cut -c3-4)
  f=$ROOT/cache/thumbs/$shard/$sha-$rev.jpg
  if [ ! -f "$f" ] || [ -L "$f" ]; then
    if ls "$ROOT/cache/thumbs/$shard/$sha-"*.jpg >/dev/null 2>&1; then n_stale=$((n_stale + 1)); else n_miss=$((n_miss + 1)); fi
    continue
  fi
  mkdir -p "$RUN/in/thumbs/$shard"
  cp "$f" "$RUN/in/thumbs/$shard/"
  printf '%s %s %s %s\n' "$sha" "$rev" "$(wc -c < "$f" | tr -d ' ')" "$(sha256sum < "$f" | cut -c1-64)" >> "$RUN/eligible.txt"
done < "$RUN/assets.txt"
N=$(wc -l < "$RUN/eligible.txt" | tr -d ' ')
BIG=$(awk '$3 > 16384' "$RUN/eligible.txt" | wc -l | tr -d ' ')
say "assets $n_all: eligible $N ($BIG over 16 KiB); left out: non-JPEG $n_kind, trashed/damaged $n_trash, bad original $n_orig, stale $n_stale, missing $n_miss"
[ "$N" -gt 0 ] || die "no eligible thumbnails"
[ "$BIG" -gt 0 ] || die "no eligible thumbnail over 16 KiB"
awk '{ printf "/img/thumb/%s/%s\n", $1, $2 }' "$RUN/eligible.txt" > "$RUN/paths.txt"

# 4. Start both servers on 127.0.0.1 ephemeral ports.
wait_line() { # FILE PID NAME: first stdout line of a starting server
  i=0
  while [ ! -s "$1" ] || ! grep -q . "$1"; do
    kill -0 "$2" 2>/dev/null || die "$3 exited during startup"
    i=$((i + 1)); [ $i -le 600 ] || die "$3 did not start in 60 s"
    sleep 0.1
  done
  head -n 1 "$1"
}
"$BUILD/okphotos-grid" --root "$ROOT" --port 0 > "$RUN/c.out" 2> "$RUN/c.err" &
CPID=$!
CURL_C=$(wait_line "$RUN/c.out" "$CPID" okphotos-grid)
CPORT=$(printf '%s\n' "$CURL_C" | sed -n 's#^http://127\.0\.0\.1:\([0-9][0-9]*\)/$#\1#p')
[ -n "$CPORT" ] || die "okphotos-grid printed an unexpected URL: $CURL_C"

mkfifo "$RUN/go.in"
"$BUILD/compare/goref" -thumbs "$RUN/in" -work "$RUN/go" -exit-on-eof < "$RUN/go.in" > "$RUN/go.out" 2> "$RUN/go.err" &
GPID=$!
exec 9> "$RUN/go.in"   # goref stops when this closes, even if this script is killed
READY=$(wait_line "$RUN/go.out" "$GPID" goref)
GURL=$(printf '%s\n' "$READY" | jq -er 'select(.ready == true and .impl == "go") | .url') || die "goref: $READY"
GPORT=$(printf '%s\n' "$GURL" | sed -n 's#^http://127\.0\.0\.1:\([0-9][0-9]*\)$#\1#p')
[ -n "$GPORT" ] || die "goref printed an unexpected URL: $GURL"
MAN=$RUN/go/manifest.json
say "C http://127.0.0.1:$CPORT  Go http://127.0.0.1:$GPORT"

# Same file system for the C root, the Go input and the Go library/cache.
d_root=$(stat -c %d "$ROOT/cache/thumbs") d_go=$(stat -c %d "$RUN/go/cache")
[ "$d_root" = "$d_go" ] && [ "$(jq -r '.work_dev == .input_dev' "$MAN")" = true ] ||
  die "the C root and the Go library are not on one file system"
[ "$(jq -r .count "$MAN")" = "$N" ] || die "goref seeded $(jq -r .count "$MAN") thumbnails, want $N"
jq -r '.thumbs[] | "\(.sha) \(.rev) \(.bytes) \(.content_sha256)"' "$MAN" | sort > "$RUN/go.txt"
sort "$RUN/eligible.txt" | cmp -s - "$RUN/go.txt" || die "Go manifest (sha, rev, bytes, sha256) differs from the C fixture"

# 5. Every timed path: 200 on both, current-rev cache hit (immutable, ETag, no stale/rev
# header), image/jpeg, and the same bytes as the fixture file.
check() { # PORT SHA REV SUM NAME
  url="http://127.0.0.1:$1/img/thumb/$2/$3"
  code=$($CURL -D "$RUN/h" -o "$RUN/b" -w '%{http_code}' "$url") || die "$5: $url: curl failed"
  [ "$code" = 200 ] || die "$5: $url: HTTP $code"
  tr -d '\r' < "$RUN/h" | tr 'A-Z' 'a-z' > "$RUN/hl"
  grep -qx 'content-type: image/jpeg' "$RUN/hl" || die "$5: $url: not image/jpeg"
  grep -qx 'cache-control: private, max-age=31536000, immutable' "$RUN/hl" || die "$5: $url: not an immutable current-rev hit"
  grep -qx "etag: \"t-$2-$3\"" "$RUN/hl" || die "$5: $url: wrong ETag"
  ! grep -q '^x-okphotos-\(stale\|rev\):' "$RUN/hl" || die "$5: $url: stale or other-rev rendition"
  [ "$(sha256sum < "$RUN/b" | cut -c1-64)" = "$4" ] || die "$5: $url: bytes differ from the fixture"
}
say "checking $N paths on both servers"
while read -r sha rev bytes sum; do
  check "$CPORT" "$sha" "$rev" "$sum" C
  check "$GPORT" "$sha" "$rev" "$sum" Go
done < "$RUN/eligible.txt"

# 6. The comparison, with the SDK's own ok-compare.mjs (verified in step 1).
RES=$BUILD/compare/results/$(date +%Y%m%dT%H%M%S).$$.txt
{
  echo "# okphotos pilot compare $(date -u +%Y-%m-%dT%H:%M:%SZ) rev $(git rev-parse --short HEAD 2>/dev/null || echo ?)"
  echo "# SDK $(cat "$OKCORE_SDK/VERSION") $OKCORE_SDK, tool $TOOL ($(sha256sum < "$TOOL" | cut -c1-16))"
  echo "# fs $(stat -f -c %T "$ROOT") dev $d_root; assets $n_all, timed $N ($BIG > 16 KiB), bytes min/median/max $(cut -d' ' -f3 "$RUN/eligible.txt" | sort -n | awk '{a[NR]=$1} END {print a[1] "/" a[int((NR+1)/2)] "/" a[NR]}')"
  echo "# left out: non-JPEG $n_kind, trashed/damaged $n_trash, bad original $n_orig, stale $n_stale, missing $n_miss"
  echo "# loadavg $(cut -d' ' -f1-3 /proc/loadavg), $(nproc) CPUs"
  echo "# node $TOOL --c $CPORT --go $GPORT --paths paths.txt --rounds $ROUNDS --requests $REQUESTS --concurrency $CONC"
} > "$RES"
say "running ok-compare (rounds $ROUNDS, requests $REQUESTS, concurrency $CONC)"
node "$TOOL" --c "$CPORT" --go "$GPORT" --paths "$RUN/paths.txt" --rounds "$ROUNDS" \
  --requests "$REQUESTS" --concurrency "$CONC" > "$RUN/compare.out" 2> "$RUN/compare.err" ||
  { s=$?; cat "$RUN/compare.out" "$RUN/compare.err" >&2; cat "$RUN/compare.out" "$RUN/compare.err" >> "$RES"; die "ok-compare failed (exit $s); log $RES"; }
cat "$RUN/compare.out" >> "$RES"
[ -s "$RUN/compare.err" ] && { echo "# stderr:"; cat "$RUN/compare.err"; } >> "$RES"
echo "# loadavg after $(cut -d' ' -f1-3 /proc/loadavg)" >> "$RES"
jq -e '.ok == true and (.errors | length) == 0 and .preflight.ok == true and
  all(.results[]; .c.errors == 0 and .go.errors == 0 and .ratios.c_to_go_bytes == 1)' \
  "$RUN/compare.out" >/dev/null || die "ok-compare reported errors or unequal bytes; log $RES"
# Summary: pooled p95 and throughput per concurrency, with the per-round throughput range.
jq -r '"conc  impl  p95_ms  req/s   (rounds req/s min-max)",
  (.results[] | . as $r | ("c", "go") as $k | $r[$k] as $s |
   ([$r.rounds[][$k].requests_per_sec] | "\(min | floor)-\(max | floor)") as $range |
   "c\($r.concurrency)    \($k | if . == "c" then "C " else "Go" end)    \($s.p95_ms)  \($s.requests_per_sec | floor)  (\($range))")' \
  "$RUN/compare.out" > "$RUN/summary.txt"
{ echo "# summary"; sed 's/^/# /' "$RUN/summary.txt"; } >> "$RES"

# Both servers must still be up (and then stop cleanly in cleanup).
kill -0 "$CPID" 2>/dev/null || die "okphotos-grid died during the comparison"
kill -0 "$GPID" 2>/dev/null || die "goref died during the comparison"
sed -n '1,6p' "$RES"
cat "$RUN/summary.txt"
say "full ok-compare JSON in $RES"
