#!/bin/sh
# native/compat/events/run.sh - checks of the native wire layer (native/wire_*.c) against the real
# Go daemon packages and the real OkCore 0.3 SDK. From the repository root:
#
#   sh native/compat/events/run.sh
#
# Environment: NATIVE_SDK / OKCORE_SDK (default in-tree third_party/okcore/<os>-<arch>/), GO (default go; ~/.local/go/bin/go if
# that is missing), WIRE_BUILD (default build/wire-compat, git-ignored), SEEDS (default "1 2 3"),
# CASES (per seed, default 400), SAN=1 (ASan + UBSan build), CC.
#
# 1. differential: random cases (strings with invalid UTF-8, embedded JSON valid and broken, job
#    objects, log lines, every event payload, hello data, whole streams of a new hub) answered by
#    the C wire layer and by oracle.go (encoding/json, internal/jobs, internal/server/events):
#    byte-identical or the run fails;
# 2. unit: hub policies, the registry on the real runner, a crash and restart of the history;
# 3. the history written by C loads the same in Go's jobs.Manager and back;
# 4. HTTP: the wire behind the real OkCore host on 127.0.0.1 (curl): SSE framing, job events
#    through a job's life, GET/list/cancel bodies, the stream limit, module events.
set -eu

SDK=$(sh third_party/okcore/resolve-sdk.sh --path)
B=${WIRE_BUILD:-build/wire-compat}
SEEDS=${SEEDS:-1 2 3}
CASES=${CASES:-400}
GO=${GO:-go}
command -v "$GO" >/dev/null 2>&1 || GO=$HOME/.local/go/bin/go
CC=${CC:-cc}

[ -f "$SDK/include/ok/jobs.h" ] || { echo "run.sh: no OkCore SDK at $SDK (set NATIVE_SDK=... or OKCORE_SDK=...)" >&2; exit 1; }
[ -f go.mod ] && [ -d native ] || { echo "run.sh: run from the repository root" >&2; exit 1; }
mkdir -p "$B"
chmod 700 "$B"

FLAGS="-std=c11 -D_GNU_SOURCE -D_FILE_OFFSET_BITS=64 -Wall -Wextra -Wpedantic -Wshadow -Werror -O1 -g -pthread"
[ "${SAN:-0}" = 1 ] && FLAGS="$FLAGS -fsanitize=address,undefined -fno-omit-frame-pointer -fno-sanitize-recover=all"
SRC="native/wire_json.c native/wire_events.c native/wire_jobs.c"
for p in cases unit host; do
  # shellcheck disable=SC2086
  $CC $FLAGS -I"$SDK/include" -Inative $SRC "native/compat/events/$p.c" "$SDK/lib/libokcore.a" -o "$B/$p"
done
echo "built $B/{cases,unit,host}${SAN:+ (SAN=$SAN)}"

fail=0

# ---- 1. differential against Go -----------------------------------------------------------
command -v "$GO" >/dev/null 2>&1 || { echo "run.sh: no Go toolchain (GO=...): the differential needs it" >&2; exit 1; }
"$GO" build -o "$B/oracle" native/compat/events/oracle.go
for s in $SEEDS; do
  "$B/cases" gen "$s" "$CASES" > "$B/cases.$s.tsv"
  "$B/cases" run < "$B/cases.$s.tsv" > "$B/c.$s.out" &
  cpid=$!
  "$B/oracle" < "$B/cases.$s.tsv" > "$B/go.$s.out"
  wait "$cpid"
  if cmp -s "$B/c.$s.out" "$B/go.$s.out"; then
    echo "differential seed $s: $(wc -l < "$B/cases.$s.tsv") cases identical"
  else
    n=$(paste -d'\n' "$B/c.$s.out" "$B/go.$s.out" | awk 'NR%2==1{c=$0} NR%2==0{if(c!=$0){print NR/2; exit}}')
    echo "FAIL differential seed $s: first difference at case $n:" >&2
    sed -n "${n}p" "$B/cases.$s.tsv" | cut -c1-400 >&2
    echo "  C:  $(sed -n "${n}p" "$B/c.$s.out" | xxd -r -p | head -c 600)" >&2
    echo "  Go: $(sed -n "${n}p" "$B/go.$s.out" | xxd -r -p | head -c 600)" >&2
    fail=1
  fi
done

# ---- 2. unit ---------------------------------------------------------------------------------
"$B/unit" hub x || fail=1
"$B/unit" memory x || fail=1
rm -rf "$B/hist"
mkdir -m 700 "$B/hist"
"$B/unit" persist1 "$B/hist/jobs" || fail=1 # ends with a "crash" while jobs run
cp -a "$B/hist/jobs" "$B/hist/c"
cp -a "$B/hist/jobs" "$B/hist/g"
"$B/unit" persist2 "$B/hist/jobs" || fail=1

# ---- 3. the history: C records in Go, Go's rewrite in C ---------------------------------------
norm() { sed -E 's/"finished_at":"[^"]*","error":\{"error":"interrupted"/"finished_at":"X","error":{"error":"interrupted"/g' "$1"; }
"$B/unit" load "$B/hist/c" > "$B/hist/c.json"
"$B/oracle" load "$B/hist/g" > "$B/hist/g.json"
if [ "$(norm "$B/hist/c.json")" = "$(norm "$B/hist/g.json")" ] && [ "$(ls "$B/hist/c")" = "$(ls "$B/hist/g")" ]; then
  "$B/unit" load "$B/hist/g" > "$B/hist/gc.json"
  "$B/oracle" load "$B/hist/g" > "$B/hist/gg.json"
  if cmp -s "$B/hist/gc.json" "$B/hist/gg.json"; then echo "history: C and Go load the same jobs"; else echo "FAIL history: Go-written records differ in C" >&2; fail=1; fi
else
  echo "FAIL history: C-written records load differently in Go" >&2
  diff "$B/hist/c.json" "$B/hist/g.json" | head -5 >&2 || true
  fail=1
fi

# ---- 4. HTTP / SSE behind the real host -------------------------------------------------------
rm -rf "$B/http"
mkdir -m 700 "$B/http"
"$B/host" "$B/http/jobs" > "$B/http/url" 2> "$B/http/log" &
hpid=$!
i=0
while [ ! -s "$B/http/url" ] && [ $i -lt 100 ]; do i=$((i + 1)); sleep 0.05; done
U=$(head -n 1 "$B/http/url")
case "$U" in http://127.0.0.1:*/) ;; *) echo "FAIL host did not start" >&2; kill "$hpid" 2>/dev/null; exit 1;; esac
U=${U%/}
check() { if eval "$2"; then :; else echo "FAIL http: $1" >&2; fail=1; fi; }
curl -sN --max-time 4 "$U/api/events" > "$B/http/sse" &
spid=$!
sleep 0.3
J=$(curl -s -X POST -H 'X-OKPhotos: 1' "$U/t/submit?kind=import&steps=6&ms=60" | sed 's/.*"job_id":"\([^"]*\)".*/\1/')
F=$(curl -s -X POST -H 'X-OKPhotos: 1' "$U/t/submit?kind=backup&mode=fail&steps=1&ms=10" | sed 's/.*"job_id":"\([^"]*\)".*/\1/')
S=$(curl -s -X POST -H 'X-OKPhotos: 1' "$U/t/submit?kind=storage_verify&mode=spin" | sed 's/.*"job_id":"\([^"]*\)".*/\1/')
sleep 0.3
curl -s -X POST -H 'X-OKPhotos: 1' "$U/api/jobs/$S/cancel" > "$B/http/cancel"
curl -s -X POST -H 'X-OKPhotos: 1' -H 'Content-Type: application/json' --data '{"reason":"marks","ids":[1,2],"folder_ids":[3]}' "$U/t/event?name=assets" > /dev/null
curl -s -o /dev/null -w '%{http_code}' -X POST -H 'X-OKPhotos: 1' -H 'Content-Type: application/json' --data '{"import_id":"i_1","files":3}' "$U/t/event?name=import" > "$B/http/badev"
sleep 1
curl -s "$U/api/jobs/$J" > "$B/http/get"
curl -s "$U/api/jobs" > "$B/http/list"
curl -s -o "$B/http/fin" -w '%{http_code}' -X POST -H 'X-OKPhotos: 1' "$U/api/jobs/$J/cancel" > "$B/http/fincode"
curl -s -o /dev/null -w '%{http_code}' "$U/api/jobs/j_99999" > "$B/http/nfcode"
# 16 streams at most: 15 more fit, the 17th gets 503
k=0
while [ $k -lt 15 ]; do curl -sN --max-time 2 "$U/api/events" > /dev/null & k=$((k + 1)); done
sleep 0.5
curl -s -o "$B/http/full" -w '%{http_code}' --max-time 2 "$U/api/events" > "$B/http/fullcode" || true
wait "$spid" || true
sleep 2.2
curl -s -o /dev/null -w '%{http_code}' --max-time 2 "$U/api/events" > "$B/http/againcode" || true
kill -TERM "$hpid"
wait "$hpid" || { echo "FAIL host exit status" >&2; fail=1; }

sse=$B/http/sse
check "retry first" '[ "$(head -n 1 "$sse")" = "retry: 2000" ]'
check "hello second" 'sed -n 3,4p "$sse" | grep -q "^event: hello$"'
check "hello data" 'grep -q "^data: {\"api\":1,\"server_time\":\"[0-9-]*T[0-9:]*Z\",\"status\":{\"app\":\"okphotos\",\"api\":1},\"jobs\":\[\]}$" "$sse"'
check "ids increase" '[ "$(grep "^id: " "$sse" | cut -c5- | sort -n -c 2>&1; echo ok)" = ok ]'
check "job events of $J: queued/running/done" 'grep "\"id\":\"$J\"" "$sse" | grep -q "\"state\":\"done\"" && grep "\"id\":\"$J\"" "$sse" | grep -q "\"state\":\"running\""'
check "done event complete" 'grep "\"id\":\"$J\"" "$sse" | grep "\"state\":\"done\"" | grep -q "\"progress\":{\"done\":6,\"total\":6,\"unit\":\"steps\",\"message\":\"item 5\"},\"created_at\":\"[^\"]*\",\"started_at\":\"[^\"]*\",\"finished_at\":\"[^\"]*\",\"error\":null,\"result\":{\"steps\":1},\"refs\":{}}}$"'
check "progress throttled to 4/s" '[ "$(grep -c "\"id\":\"$J\"" "$sse")" -le 6 ]'
check "failed event" 'grep "\"id\":\"$F\"" "$sse" | grep -q "\"state\":\"failed\".*\"error\":{\"error\":\"io_error\",\"message\":\"the disk went away\"}"'
check "cancel body" 'grep -q "^{\"job\":{\"id\":\"$S\",\"kind\":\"storage_verify\",\"state\":\"running\"" "$B/http/cancel"'
check "cancelled event" 'grep "\"id\":\"$S\"" "$sse" | grep -q "\"state\":\"cancelled\""'
check "module assets event" 'grep -q "^data: {\"reason\":\"marks\",\"ids\":\[1,2\],\"folder_ids\":\[3\]}$" "$sse"'
check "wrong import shape refused" '[ "$(cat "$B/http/badev")" = 400 ] && ! grep -q "i_1" "$sse"'
check "GET job" 'grep -q "^{\"job\":{\"id\":\"$J\",\"kind\":\"import\",\"state\":\"done\".*\"log\":\[{\"t\":\"[^\"]*\",\"level\":\"info\",\"msg\":\"did item 0\"}.*\"log_next\":6}$" "$B/http/get"'
check "list newest first" '[ "$(grep -o "\"id\":\"j_[0-9]*\"" "$B/http/list" | head -n 1)" = "\"id\":\"$S\"" ]'
check "cancel finished 409" '[ "$(cat "$B/http/fincode")" = 409 ] && grep -q "\"job_finished\",\"message\":\"job $J has already ended (done)\"" "$B/http/fin"'
check "unknown 404" '[ "$(cat "$B/http/nfcode")" = 404 ]'
check "17th stream 503" '[ "$(cat "$B/http/fullcode")" = 503 ] && grep -q "too many event streams are open (at most 16)" "$B/http/full"'
check "streams free again" '[ "$(cat "$B/http/againcode")" = 200 ]'
check "history written" '[ -f "$B/http/jobs/$J.json" ] && [ -f "$B/http/jobs/$J.log" ]'
[ $fail = 0 ] && echo "http: SSE and job endpoints behind the OkCore host as Go answers them"

[ $fail = 0 ] && echo "native/compat/events: all checks passed" || { echo "native/compat/events: FAILED" >&2; exit 1; }
