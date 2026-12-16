#!/bin/sh
# HTTP integration tests of okphotos-grid (pilot/README.md "Tests").
#
#   sh pilot/tests/run.sh GRID ROOT
#
# GRID is build/okphotos-grid, ROOT a pilot root from pilot/fixture/seed.sh (with fixture.tsv).
# Talks only to the grid's own numeric 127.0.0.1 ephemeral port. Needs curl and jq.
set -u

GRID=$1 ROOT=$2
TSV="$ROOT/fixture.tsv"
for tool in curl jq cmp; do
  command -v "$tool" >/dev/null || { echo "run.sh: $tool not found" >&2; exit 2; }
done
[ -x "$GRID" ] && [ -f "$TSV" ] || { echo "usage: run.sh GRID ROOT" >&2; exit 2; }

T=$(mktemp -d "${TMPDIR:-/tmp}/okcore-pilot.XXXXXX") || exit 2
PID=
cleanup() { [ -n "$PID" ] && kill -KILL "$PID" 2>/dev/null; rm -rf "$T"; }
trap cleanup EXIT
trap 'exit 130' INT TERM HUP

FAILS=0
fail() { FAILS=$((FAILS + 1)); echo "FAIL: $*" >&2; }
# curl to our own server only: no proxy, no URL globbing, bounded time, never follow redirects.
c() { curl -q --noproxy 127.0.0.1 -g --path-as-is -sS --max-time 20 "$@"; }

# start [ARGS]: run the grid in the background; sets PID and URL (its first stdout line).
start() {
  "$GRID" "$@" > "$T/out" 2> "$T/err" &
  PID=$!
  i=0
  while [ $i -lt 100 ]; do
    URL=$(head -n 1 "$T/out" 2>/dev/null)
    case $URL in http://127.0.0.1:*/) break;; esac
    kill -0 "$PID" 2>/dev/null || break
    sleep 0.1; i=$((i + 1))
  done
  case $URL in
    http://127.0.0.1:[0-9]*/) PORT=${URL#http://127.0.0.1:}; PORT=${PORT%/} ;;
    *) echo "run.sh: no URL from $GRID: $(cat "$T/err")" >&2; exit 1 ;;
  esac
}

# stop SIGNAL: the grid must exit 0 within 5 s.
stop() {
  kill "-$1" "$PID"
  ( sleep 5; kill -KILL "$PID" 2>/dev/null ) & w=$!
  wait "$PID"; rc=$?
  kill "$w" 2>/dev/null; wait "$w" 2>/dev/null
  PID=
  [ "$rc" -eq 0 ] || fail "grid exited $rc after SIG$1: $(cat "$T/err")"
}

# status METHOD PATH [CURL ARGS]: prints the HTTP status; body in $T/body (empty for HEAD: curl -I
# reads no body), headers in $T/hdr.
status() {
  m=$1 u="$URL${2#/}"; shift 2
  if [ "$m" = HEAD ]; then
    : > "$T/body"
    c -I -o /dev/null -D "$T/hdr" -w '%{http_code}' "$@" "$u"
  else
    c -o "$T/body" -D "$T/hdr" -w '%{http_code}' "$@" "$u"
  fi
}
header() { tr -d '\r' < "$T/hdr" | awk -v k="$1" 'BEGIN { k = tolower(k) ": " } index(tolower($0), k) == 1 { print substr($0, length(k) + 1) }'; }

# cache_ok WHAT CACHE-CONTROL ETAG X-OKPHOTOS-REV: the last reply's cache headers ("" = absent).
IMMUTABLE='private, max-age=31536000, immutable'
cache_ok() {
  [ "$(header cache-control)" = "$2" ] && [ "$(header etag)" = "$3" ] && [ "$(header x-okphotos-rev)" = "$4" ] ||
    fail "$1: cache-control '$(header cache-control)' etag '$(header etag)' x-okphotos-rev '$(header x-okphotos-rev)'"
}

# expect_json STATUS PATH JQ: status, JSON content type and a jq predicate on the body.
expect_json() { # STATUS PATH JQ [CURL ARGS]
  ej_w=$1 ej_p=$2 ej_q=$3; shift 3
  s=$(status GET "$ej_p" "$@")
  [ "$s" = "$ej_w" ] || { fail "GET $ej_p $*: status $s, want $ej_w: $(head -c 300 "$T/body")"; return; }
  [ "$(header content-type)" = application/json ] || fail "GET $ej_p $*: content-type $(header content-type)"
  jq -e "$ej_q" "$T/body" >/dev/null 2>&1 || fail "GET $ej_p $*: body $(head -c 300 "$T/body") does not satisfy $ej_q"
}

# ---- refusals: never serve a directory that is not a pilot root ----
if "$GRID" --root "$T" --port 0 > "$T/out" 2> "$T/err"; then fail "a plain directory was served"; fi
[ ! -s "$T/out" ] || fail "a refused root printed $(cat "$T/out")"
grep -q 'not a pilot root' "$T/err" || fail "refusal message: $(cat "$T/err")"
if "$GRID" --root "$ROOT" --port 70000 > /dev/null 2>&1; then fail "port 70000 accepted"; fi
if "$GRID" > /dev/null 2>&1; then fail "no --root accepted"; fi

start --root "$ROOT" --port 0
[ "$(wc -l < "$T/out")" -eq 1 ] || fail "stdout has more than the URL line"

# ---- static UI ----
for p in /index.html /app.js /app.css; do
  [ "$(status GET "$p")" = 200 ] || fail "GET $p"
  cmp -s "$T/body" "pilot/web${p}" || fail "GET $p: not the embedded file"
done
[ "$(status GET /)" = 200 ] && cmp -s "$T/body" pilot/web/index.html || fail "GET / is not index.html"
case $(header content-type) in text/html*) ;; *) fail "GET /: content-type $(header content-type)";; esac
for p in /ok/ok.css /ok/ok.js; do [ "$(status GET "$p")" = 200 ] || fail "GET $p"; done
grep -q 'https\?://' pilot/web/index.html pilot/web/app.js pilot/web/app.css && fail "the UI references an external URL"

# ---- /api/status ----
listed=$(awk -F '\t' 'NR > 1 && $5 == 1' "$TSV" | wc -l | tr -d ' ')
rows=$(awk -F '\t' 'NR > 1' "$TSV" | wc -l | tr -d ' ')
expect_json 200 /api/status ".app == \"okphotos\" and .api == 1 and .port == $PORT and .server == \"okcore-pilot\"
  and (.okcore | startswith(\"0.\")) and .library.assets == $listed and .library.trashed == $((rows - listed))
  and (.library.library_id | test(\"^[0-9a-f]{32}\$\")) and .library.schema >= 4 and (.started_at | test(\"Z\$\"))"
[ "$(header cache-control)" = no-store ] || fail "/api/status: cache-control $(header cache-control)"
expect_json 400 '/api/status?x=1' '.error == "bad_request" and .param == "x"'

# ---- /api/assets: every listed asset once, in captured_at order, across pages ----
first=$(( listed < 200 ? listed : 200 ))
expect_json 200 /api/assets ".matched == $listed and .total == $listed and .query == \"\" and (.items | length) == $first
  and (.next == null) == ($listed <= 200)"
# The reference order: the largest pages.
: > "$T/ids.all"; after=
while :; do
  q="limit=1000"; [ -n "$after" ] && q="$q&after=$after"
  [ "$(status GET "/api/assets?$q")" = 200 ] || { fail "GET /api/assets?$q"; break; }
  jq -r '.items[].id' "$T/body" >> "$T/ids.all"
  after=$(jq -r '.next // empty' "$T/body")
  [ -n "$after" ] || break
done
: > "$T/ids.paged"; after=; pages=0
while :; do
  q="limit=7"; [ -n "$after" ] && q="$q&after=$after"
  s=$(status GET "/api/assets?$q")
  [ "$s" = 200 ] || { fail "GET /api/assets?$q: $s $(cat "$T/body")"; break; }
  pages=$((pages + 1))
  if [ -n "$after" ]; then jq -e '.matched == null and .total == null' "$T/body" >/dev/null || fail "later page counts"; fi
  jq -r '.items[].id' "$T/body" >> "$T/ids.paged"
  after=$(jq -r '.next // empty' "$T/body")
  [ -n "$after" ] || break
  [ $pages -lt 1000 ] || { fail "paging does not end"; break; }
done
cmp -s "$T/ids.all" "$T/ids.paged" || fail "limit=7 pages differ from the limit=1000 walk"
[ $pages -eq $(( (listed + 6) / 7 )) ] || fail "$pages pages for $listed assets"
awk -F '\t' 'NR > 1 && $5 == 1 { print $1 }' "$TSV" | sort -n > "$T/want"
sort -n "$T/ids.all" | cmp -s - "$T/want" || fail "listed ids differ from the fixture's"
expect_json 200 '/api/assets?limit=1' '(.items[0] | keys) == (["aperture","captured_at","damaged","develop","edit_rev","edited",
  "embedded","flag","focal","folder_id","height","id","imported_at","iso","kind","label","lens","meta_rev","model","name",
  "orientation","rating","sha","shutter","size","stack","trashed_at","width"]) and (.items[0].sha | test("^[0-9a-f]{64}$"))'
for q in limit=0 limit=1001 limit=x 'limit=1&limit=2'; do expect_json 400 "/api/assets?$q" '.param == "limit"'; done
for q in after=0 after=x after=99999999; do expect_json 400 "/api/assets?$q" '.param == "after"'; done
expect_json 400 '/api/assets?rating=ge:3' '.error == "bad_request" and .param == "rating"'

# ---- /img/thumb: the cache file's exact bytes; status, errors, HEAD ----
big=0
while IFS="$(printf '\t')" read -r id sha rev kind lst want thumb; do
  [ "$id" = id ] && continue
  p="/img/thumb/$sha/$rev"
  s=$(status GET "$p")
  [ "$s" = "$want" ] || { fail "GET $p ($kind): status $s, want $want"; continue; }
  if [ "$want" = 200 ]; then
    f="$ROOT/cache/$thumb"
    size=$(wc -c < "$f" | tr -d ' ')
    [ "$size" -gt 16384 ] && big=$((big + 1))
    cmp -s "$T/body" "$f" || fail "GET $p: bytes differ from $thumb"
    [ "$(header content-type)" = image/jpeg ] || fail "GET $p: content-type $(header content-type)"
    [ "$(header content-length)" = "$size" ] || fail "GET $p: content-length $(header content-length), file $size"
    cache_ok "$p" "$IMMUTABLE" "\"t-$sha-$rev\"" ""
    hs=$(status HEAD "$p")
    [ "$hs" = 200 ] || fail "HEAD $p: status $hs"
    [ "$(header content-length)" = "$size" ] || fail "HEAD $p: content-length $(header content-length)"
    [ "$(header content-type)" = image/jpeg ] || fail "HEAD $p: content-type"
    cache_ok "HEAD $p" "$IMMUTABLE" "\"t-$sha-$rev\"" ""
    # If-None-Match with the current tag: 304, no body (GET and HEAD).
    for m in GET HEAD; do
      s=$(status "$m" "$p" -H "If-None-Match: \"t-$sha-$rev\"")
      [ "$s" = 304 ] && [ ! -s "$T/body" ] || fail "$m $p If-None-Match: $s, $(wc -c < "$T/body") bytes"
      cache_ok "$m $p 304" "$IMMUTABLE" "\"t-$sha-$rev\"" ""
    done
    # Another rev gets the current rendition, no-store, with X-OKPhotos-Rev (and never a 304).
    o="/img/thumb/$sha/$((rev + 1))"
    [ "$(status GET "$o" -H "If-None-Match: \"t-$sha-$rev\"")" = 200 ] && cmp -s "$T/body" "$f" || fail "rev+1 of $sha"
    cache_ok "$o" no-store "\"t-$sha-$rev\"" "$rev"
  else
    case $kind:$want in
      video:404) jq -e '.error == "no_preview"' "$T/body" >/dev/null || fail "$p: $(cat "$T/body")" ;;
      raw:503) jq -e '.error == "unavailable" and .root == "working"' "$T/body" >/dev/null || fail "$p: $(cat "$T/body")" ;;
      *:503) jq -e '.error == "unavailable" and .root == null' "$T/body" >/dev/null || fail "$p: $(cat "$T/body")" ;;
    esac
    cache_ok "$p" no-store "" ""
    [ "$(status HEAD "$p")" = "$want" ] || fail "HEAD $p"
  fi
done < "$TSV"
[ $big -gt 0 ] || fail "no thumbnail over 16 KiB was served"

sha=$(awk -F '\t' 'NR == 2 { print $2 }' "$TSV")
expect_json 400 "/img/thumb/ABC/0" '.error == "bad_request" and .param == "sha"'
expect_json 400 "/img/thumb/$(echo "$sha" | tr a-f A-F)/0" '.param == "sha"'
expect_json 400 "/img/thumb/$sha/-1" '.param == "rev"'
expect_json 400 "/img/thumb/$sha/99999999999999999999" '.param == "rev"'
expect_json 400 "/img/thumb/$sha/0?w=1" '.param == "w"'
expect_json 404 "/img/thumb/0000000000000000000000000000000000000000000000000000000000000000/0" '.error == "asset_not_found"'
expect_json 404 "/img/thumb/$sha" '.error == "not_found"'
expect_json 404 "/img/thumb/$sha/0/x" '.error == "not_found"'
# Traversal attempts never reach a file (the host may answer them itself, or the grid with 400).
for p in "/img/thumb/..%2f..%2fOKCORE-PILOT-ROOT/0" "/img/thumb/../../OKCORE-PILOT-ROOT" "/../fixture.tsv" "/%2e%2e/fixture.tsv"; do
  s=$(status GET "$p"); case $s in 4??) ;; *) fail "GET $p: $s";; esac
  grep -q okphotos-okcore-pilot-root "$T/body" && fail "GET $p leaked the marker"
done
expect_json 501 "/img/preview/$sha/0" '.error == "not_implemented"'
expect_json 404 /nope '.error == "not_found"'
expect_json 404 /state/catalog/okphotos.db '.error == "not_found"'
[ "$(status HEAD /nope)" = 404 ] || fail "HEAD /nope"

# Only GET and HEAD; only this host (the OkCore host's guards).
[ "$(c -o /dev/null -w '%{http_code}' -X POST "${URL}api/status")" = 405 ] || fail "POST was not 405"
[ "$(c -o /dev/null -w '%{http_code}' -X DELETE "${URL}img/thumb/$sha/0")" = 405 ] || fail "DELETE was not 405"
for h in example.com "example.com:$PORT" "127.0.0.1:$((PORT + 1))" "localhost:$((PORT + 1))" "127.0.0.1.example.com:$PORT"; do
  for p in /api/status "/img/thumb/$sha/0" /; do
    expect_json 403 "$p" '.error == "forbidden"' -H "Host: $h"
  done
done
for h in "127.0.0.1:$PORT" "localhost:$PORT"; do
  [ "$(status GET /api/status -H "Host: $h")" = 200 ] || fail "Host $h refused"
done
# Cross-site browser requests: refused by OkCore (Origin) or by the grid (Sec-Fetch-Site).
for p in /api/status "/api/assets?limit=1" "/img/thumb/$sha/0" /nope; do
  for h in 'Origin: http://evil.example' "Origin: http://localhost:$((PORT + 1))" 'Sec-Fetch-Site: cross-site' 'Sec-Fetch-Site: same-site'; do
    s=$(status GET "$p" -H "$h")
    [ "$s" = 403 ] || fail "GET $p with $h: $s"
    case $h in Sec-*) jq -e '.error == "cross_site_request"' "$T/body" >/dev/null || fail "$p $h: $(cat "$T/body")";; esac
  done
  for h in "Origin: http://127.0.0.1:$PORT" "Origin: http://localhost:$PORT" 'Sec-Fetch-Site: same-origin' 'Sec-Fetch-Site: none'; do
    s=$(status GET "$p" -H "$h")
    case $s in 403|5??) fail "GET $p with $h: $s";; esac
  done
done

# ---- concurrency: 16 clients x 25 requests, every body exact ----
awk -F '\t' 'NR > 1 && $6 == 200 { print $2 " " $3 " " $7 }' "$TSV" > "$T/ok"
n=$(wc -l < "$T/ok" | tr -d ' ')
k=0 clients=
while [ $k -lt 16 ]; do
  (
    j=0
    while [ $j -lt 25 ]; do
      line=$(( (k * 7 + j * 13) % n + 1 ))
      set -- $(sed -n "${line}p" "$T/ok")
      c -o "$T/c.$k" "${URL}img/thumb/$1/$2" && cmp -s "$T/c.$k" "$ROOT/cache/$3" || { echo "client $k: $1" > "$T/bad.$k"; break; }
      if [ $((j % 8)) -eq 0 ]; then c -o /dev/null -f "${URL}api/assets?limit=9" || { echo "client $k: list" > "$T/bad.$k"; break; }; fi
      j=$((j + 1))
    done
  ) &
  clients="$clients $!"
  k=$((k + 1))
done
for p in $clients; do wait "$p"; done   # not a bare wait: the grid is a child too
for f in "$T"/bad.*; do [ -e "$f" ] && fail "concurrent: $(cat "$f")"; done

# ---- clean stops ----
stop TERM
start --root "$ROOT" --port 0
[ "$(status GET /api/status)" = 200 ] || fail "restart"
stop INT

if [ $FAILS -ne 0 ]; then echo "run.sh: $FAILS failure(s)" >&2; exit 1; fi
echo "run.sh: ok ($rows assets, $n thumbnails, $big over 16 KiB)"
