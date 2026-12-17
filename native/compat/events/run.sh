#!/bin/sh
# native/compat/events/run.sh - standalone C unit and HTTP/SSE checks of the native wire layer
# (native/wire_json.c, wire_events.c, wire_jobs.c) on the real OkCore SDK. No Go required.
#
#   sh native/compat/events/run.sh
#
# Environment: NATIVE_SDK / OKCORE_SDK (default in-tree third_party/okcore/<os>-<arch>/),
# WIRE_BUILD (default build/wire-compat, git-ignored), SAN=1 (ASan + UBSan build), CC.
#
# 1. unit: hub policies, memory/registry on the real OkCore runner, crash and restart of job history;
# 2. HTTP: the wire behind the real OkCore host on 127.0.0.1 (curl): SSE framing, job events
#    through a job's life, GET/list/cancel bodies, the stream limit, module events.
set -eu

SDK=$(sh third_party/okcore/resolve-sdk.sh --path)
B=${WIRE_BUILD:-build/wire-compat}
CC=${CC:-cc}

[ -f "$SDK/include/ok/jobs.h" ] || { echo "run.sh: no OkCore SDK at $SDK (set NATIVE_SDK=... or OKCORE_SDK=...)" >&2; exit 1; }
[ -d native ] && [ -f native/wire_events.c ] || { echo "run.sh: run from the repository root" >&2; exit 1; }
mkdir -p "$B"
chmod 700 "$B"

if [ "$(uname -s)" = Darwin ]; then
  PLAT_FLAGS="-D_DARWIN_C_SOURCE"
else
  PLAT_FLAGS="-D_GNU_SOURCE -D_FILE_OFFSET_BITS=64"
fi
FLAGS="-std=c11 $PLAT_FLAGS -Wall -Wextra -Wpedantic -Wshadow -Werror -O1 -g -pthread"
[ "${SAN:-0}" = 1 ] && FLAGS="$FLAGS -fsanitize=address,undefined -fno-omit-frame-pointer -fno-sanitize-recover=all"
SRC="native/wire_json.c native/wire_events.c native/wire_jobs.c"
for p in unit host; do
  # shellcheck disable=SC2086
  $CC $FLAGS -I"$SDK/include" -Inative $SRC "native/compat/events/$p.c" "$SDK/lib/libokcore.a" -o "$B/$p"
done
echo "built $B/{unit,host}${SAN:+ (SAN=$SAN)}"

fail=0

# ---- 1. unit ---------------------------------------------------------------------------------
"$B/unit" hub x || fail=1
"$B/unit" memory x || fail=1
rm -rf "$B/hist"
mkdir -m 700 "$B/hist"
"$B/unit" persist1 "$B/hist/jobs" || fail=1 # ends with a "crash" while jobs run
"$B/unit" persist2 "$B/hist/jobs" || fail=1

# ---- 2. HTTP / SSE behind the real host -------------------------------------------------------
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
[ $fail = 0 ] && echo "http: SSE and job endpoints behind the OkCore host passed"

[ $fail = 0 ] && echo "native/compat/events: all checks passed" || { echo "native/compat/events: FAILED" >&2; exit 1; }
