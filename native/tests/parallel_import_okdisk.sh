#!/usr/bin/env bash
# native/tests/parallel_import_okdisk.sh - tests bounded parallelism for native C import
# (scan + Go-layout import + native-layout import) and storage/OKDisk publication:
#   1. Real OKDisk concurrency counters (transfers_per_root=1 vs 4): verifies real parallel puts
#      (max_inflight_put >= 2), strict adherence to per-root cap (no oversubscription), persistent
#      keep-alive TCP reuse, 5s marker cache TTL, coalesced mkdir cache, and measurable speedup.
#   2. Real import & scan worker concurrency (HOOKS_BIN + OKPHOTOS_TEST_IMPORT_STATS) plus
#      deterministic dedup, collision suffixing (-2/-3), RAW+JPEG stacking, empty damaged handling,
#      byte-for-byte OKDisk integrity, cached renditions, and catalog integrity.
#   3. Parallel promote batch (working -> picked, both okdisk://) with phase-2 release barrier.
#   4. Mid-batch OKDisk root offline -> blocked (never failed) -> re-online complete drain.
#   5. Parallel crash recovery (OKPHOTOS_IMPORT_KILL_AT=handed:3 under transfers_per_root=4) +
#      native-layout (--root) parallel import worker concurrency & integrity.
#
# Strict local loopback (127.0.0.1) only; no network, SSH, remote storage, or external deps.
set -uo pipefail
. "$(dirname "$0")/lib/compat.sh"

BIN=${BIN:-build/okphotos-native}
CTL=${CTL:-build/okphotoctl}
HOOKS_BIN=${HOOKS_BIN:-}
[ -x "$BIN" ] || { echo "parallel_import_okdisk.sh: $BIN not found" >&2; exit 2; }
[ -x "$CTL" ] || { echo "parallel_import_okdisk.sh: $CTL not found" >&2; exit 2; }
command -v python3 >/dev/null || { echo "parallel_import_okdisk.sh: python3 required" >&2; exit 2; }
command -v jq >/dev/null || { echo "parallel_import_okdisk.sh: jq required" >&2; exit 2; }
command -v sqlite3 >/dev/null || { echo "parallel_import_okdisk.sh: sqlite3 required" >&2; exit 2; }

RAW_S=$(mktemp -d "${TMPDIR:-/tmp}/okp-par.XXXXXX")
S=$(cd "$RAW_S" && pwd -P)
SERVER=
MOCK_PID=
cleanup() {
  [ -n "${SERVER:-}" ] && { kill -TERM "$SERVER" 2>/dev/null; wait "$SERVER" 2>/dev/null; }
  [ -n "${MOCK_PID:-}" ] && { kill -TERM "$MOCK_PID" 2>/dev/null; wait "$MOCK_PID" 2>/dev/null; }
  rm -rf "$S"
}
trap cleanup EXIT

PASS=0
FAIL=0
pass() { PASS=$((PASS + 1)); }
fail() { echo "FAIL: $*" >&2; FAIL=$((FAIL + 1)); }
eq() {
  if [ "$2" = "$3" ]; then pass
  else fail "$1: got [$2] want [$3]"
  fi
}
ok() {
  if eval "$2"; then pass
  else fail "$1"
  fi
}

export HOME="$S/home" XDG_DATA_HOME= XDG_CACHE_HOME= OKPHOTOS_STATE= OKPHOTOS_CACHE= OKPHOTOS_TEMP=
export OKPHOTOS_IMPORT_KILL_AT= OKPHOTOS_STORAGE_KILL_AT= OKPHOTOS_TEST_IMPORT_STATS=
mkdir -p "$HOME"

# ---- 0. Start loopback simulated-latency OKDisk v1 server with real concurrency counters ----
cat >"$S/mock_okdisk.py" <<'PY'
import hashlib, json, os, shutil, sys, threading, time
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from urllib.parse import parse_qs, urlparse

ROOT_DIR = sys.argv[1]
OP_DELAY = float(sys.argv[2]) / 1000.0
PUT_DELAY = float(sys.argv[3]) / 1000.0
HASH_DELAY = float(sys.argv[4]) / 1000.0

LOCK = threading.Lock()
STATE = {
    "inflight_all": 0, "max_inflight_all": 0,
    "inflight_put": 0, "max_inflight_put": 0,
    "inflight_transfer": 0, "max_inflight_transfer": 0,
    "inflight_by_root": {}, "max_inflight_by_root": {},
    "inflight_put_by_root": {}, "max_inflight_put_by_root": {},
    "op_counts": {},
    "marker_reads": 0,
    "tcp_ports": set(),
    "violations": [],
    "offline_roots": set(),
    "offline_after_puts": {},
    "puts_by_root": {},
}

def reset_stats():
    with LOCK:
        STATE["inflight_all"] = STATE["max_inflight_all"] = 0
        STATE["inflight_put"] = STATE["max_inflight_put"] = 0
        STATE["inflight_transfer"] = STATE["max_inflight_transfer"] = 0
        STATE["inflight_by_root"].clear()
        STATE["max_inflight_by_root"].clear()
        STATE["inflight_put_by_root"].clear()
        STATE["max_inflight_put_by_root"].clear()
        STATE["op_counts"].clear()
        STATE["marker_reads"] = 0
        STATE["tcp_ports"].clear()
        STATE["violations"].clear()
        STATE["puts_by_root"].clear()

def safe_path(root, rel):
    base = os.path.realpath(os.path.join(ROOT_DIR, root))
    os.makedirs(base, exist_ok=True)
    if not rel:
        return base
    parts = rel.split("/")
    if any(p in ("", ".", "..") for p in parts):
        return None
    full = os.path.realpath(os.path.join(base, *parts))
    if full != base and not full.startswith(base + os.sep):
        return None
    return full

class H(BaseHTTPRequestHandler):
    protocol_version = "HTTP/1.1"
    def log_message(self, fmt, *args):
        pass

    def send_json(self, code, obj, extra=None):
        body = json.dumps(obj).encode()
        self.send_response(code)
        self.send_header("X-OKDisk-API", "1")
        self.send_header("Content-Type", "application/json")
        self.send_header("Content-Length", str(len(body)))
        if extra:
            for k, v in extra.items():
                self.send_header(k, v)
        self.end_headers()
        self.wfile.write(body)

    def send_empty(self, code):
        self.send_response(code)
        self.send_header("X-OKDisk-API", "1")
        self.send_header("Content-Length", "0")
        self.end_headers()

    def send_err(self, code, err):
        self.send_json(code, {"error": err})

    def check_identity(self, op, root, rel, q):
        if op == "init" or (op == "stat" and rel == "") or (op == "file" and rel == ".okphotos/root.json"):
            return True
        lib = q.get("library", [""])[0]
        role = q.get("role", [""])[0]
        mp = safe_path(root, ".okphotos/root.json")
        if not mp or not os.path.isfile(mp):
            self.send_err(409, "offline")
            return False
        try:
            with open(mp, "rb") as f:
                m = json.load(f)
        except Exception:
            self.send_err(409, "offline")
            return False
        if m.get("library_id") != lib or m.get("role") != role:
            self.send_err(409, "offline")
            return False
        return True

    def handle_admin(self, parsed, q):
        p = parsed.path
        if p == "/_admin/reset":
            reset_stats()
            self.send_json(200, {"ok": True})
        elif p == "/_admin/stats":
            with LOCK:
                snap = {
                    "max_inflight_all": STATE["max_inflight_all"],
                    "max_inflight_put": STATE["max_inflight_put"],
                    "max_inflight_transfer": STATE["max_inflight_transfer"],
                    "max_inflight_by_root": dict(STATE["max_inflight_by_root"]),
                    "max_inflight_put_by_root": dict(STATE["max_inflight_put_by_root"]),
                    "op_counts": dict(STATE["op_counts"]),
                    "marker_reads": STATE["marker_reads"],
                    "unique_tcp_ports": len(STATE["tcp_ports"]),
                    "violations": list(STATE["violations"]),
                }
            self.send_json(200, snap)
        elif p == "/_admin/offline":
            r = q.get("root", [""])[0]
            after = int(q.get("after_puts", ["0"])[0])
            with LOCK:
                if after <= 0:
                    STATE["offline_roots"].add(r)
                    STATE["offline_after_puts"].pop(r, None)
                else:
                    STATE["offline_after_puts"][r] = after
                    STATE["puts_by_root"][r] = 0
            self.send_json(200, {"ok": True})
        elif p == "/_admin/online":
            r = q.get("root", [""])[0]
            with LOCK:
                STATE["offline_roots"].discard(r)
                STATE["offline_after_puts"].pop(r, None)
            self.send_json(200, {"ok": True})
        else:
            self.send_err(404, "missing")

    def dispatch(self, method):
        parsed = urlparse(self.path)
        q = parse_qs(parsed.query, keep_blank_values=True)
        if parsed.path.startswith("/_admin/"):
            self.handle_admin(parsed, q)
            return
        if not parsed.path.startswith("/_okdisk/v1/"):
            self.send_err(404, "missing")
            return
        op = parsed.path[len("/_okdisk/v1/"):]
        root = q.get("root", [""])[0]
        rel = q.get("path", [""])[0]
        to = q.get("to", [""])[0]
        is_marker = (op == "file" and rel == ".okphotos/root.json")
        is_transfer = (op in ("put", "hash") or (op == "file" and not is_marker))

        with LOCK:
            STATE["tcp_ports"].add(self.client_address[1])
            STATE["op_counts"][op] = STATE["op_counts"].get(op, 0) + 1
            if is_marker:
                STATE["marker_reads"] += 1
            if ".part-" in rel or rel.endswith(".part"):
                STATE["violations"].append(f"part_name:{op}:{rel}")
            STATE["inflight_all"] += 1
            if STATE["inflight_all"] > STATE["max_inflight_all"]:
                STATE["max_inflight_all"] = STATE["inflight_all"]
            if root:
                cur = STATE["inflight_by_root"].get(root, 0) + 1
                STATE["inflight_by_root"][root] = cur
                if cur > STATE["max_inflight_by_root"].get(root, 0):
                    STATE["max_inflight_by_root"][root] = cur
            if op == "put":
                STATE["inflight_put"] += 1
                if STATE["inflight_put"] > STATE["max_inflight_put"]:
                    STATE["max_inflight_put"] = STATE["inflight_put"]
                if root:
                    cp = STATE["inflight_put_by_root"].get(root, 0) + 1
                    STATE["inflight_put_by_root"][root] = cp
                    if cp > STATE["max_inflight_put_by_root"].get(root, 0):
                        STATE["max_inflight_put_by_root"][root] = cp
            if is_transfer:
                STATE["inflight_transfer"] += 1
                if STATE["inflight_transfer"] > STATE["max_inflight_transfer"]:
                    STATE["max_inflight_transfer"] = STATE["inflight_transfer"]
            is_offline = root in STATE["offline_roots"]

        try:
            # Read request body BEFORE error response so HTTP/1.1 keep-alive stays clean
            body = b""
            if method == "POST":
                cl = int(self.headers.get("Content-Length", "0"))
                rem = cl
                chunks = []
                while rem > 0:
                    c = self.rfile.read(min(rem, 65536))
                    if not c:
                        break
                    chunks.append(c)
                    rem -= len(c)
                body = b"".join(chunks)

            if is_offline:
                self.send_err(503, "offline")
                return

            if op == "put":
                if PUT_DELAY > 0: time.sleep(PUT_DELAY)
            elif op == "hash":
                if HASH_DELAY > 0: time.sleep(HASH_DELAY)
            else:
                if OP_DELAY > 0: time.sleep(OP_DELAY)

            if not self.check_identity(op, root, rel, q):
                return

            if op == "init":
                mp = safe_path(root, ".okphotos/root.json")
                os.makedirs(os.path.dirname(mp), exist_ok=True)
                with open(mp, "wb") as f:
                    f.write(body)
                self.send_empty(204)
            elif op == "mkdir":
                p = safe_path(root, rel)
                if not p:
                    self.send_err(400, "invalid"); return
                os.makedirs(p, exist_ok=True)
                self.send_empty(204)
            elif op == "stat":
                p = safe_path(root, rel)
                if not p:
                    self.send_err(400, "invalid"); return
                if not os.path.exists(p):
                    self.send_err(404, "missing"); return
                st = os.stat(p)
                self.send_json(200, {
                    "size": 0 if os.path.isdir(p) else st.st_size,
                    "mtime": int(st.st_mtime),
                    "dir": os.path.isdir(p),
                })
            elif op == "file":
                p = safe_path(root, rel)
                if not p or not os.path.isfile(p):
                    self.send_err(404, "missing"); return
                with open(p, "rb") as f:
                    data = f.read()
                digest = hashlib.sha256(data).hexdigest()
                self.send_response(200)
                self.send_header("X-OKDisk-API", "1")
                self.send_header("Content-Type", "application/octet-stream")
                self.send_header("Content-Length", str(len(data)))
                self.send_header("X-Content-SHA256", digest)
                self.end_headers()
                self.wfile.write(data)
            elif op == "put":
                p = safe_path(root, rel)
                if not p:
                    self.send_err(400, "invalid"); return
                parent = os.path.dirname(p)
                if not os.path.isdir(parent):
                    self.send_err(404, "missing"); return
                if os.path.exists(p):
                    self.send_err(409, "exists"); return
                tmp = f"{p}.tmp.{threading.get_ident()}.{time.time_ns()}"
                with open(tmp, "wb") as f:
                    f.write(body)
                try:
                    os.link(tmp, p)
                except FileExistsError:
                    os.unlink(tmp)
                    self.send_err(409, "exists"); return
                os.unlink(tmp)
                with LOCK:
                    cnt = STATE["puts_by_root"].get(root, 0) + 1
                    STATE["puts_by_root"][root] = cnt
                    lim = STATE["offline_after_puts"].get(root)
                    if lim and cnt >= lim:
                        STATE["offline_roots"].add(root)
                self.send_empty(204)
            elif op == "hash":
                p = safe_path(root, rel)
                if not p or not os.path.isfile(p):
                    self.send_err(404, "missing"); return
                h = hashlib.sha256()
                sz = 0
                with open(p, "rb") as f:
                    while True:
                        b = f.read(65536)
                        if not b: break
                        h.update(b)
                        sz += len(b)
                self.send_json(200, {"sha256": h.hexdigest(), "size": sz})
            elif op == "remove":
                p = safe_path(root, rel)
                if not p:
                    self.send_err(400, "invalid"); return
                if os.path.isfile(p):
                    os.unlink(p)
                self.send_empty(204)
            elif op == "rmdir":
                p = safe_path(root, rel)
                if not p:
                    self.send_err(400, "invalid"); return
                if os.path.isdir(p):
                    try: os.rmdir(p)
                    except OSError: self.send_err(500, "io"); return
                self.send_empty(204)
            elif op == "rename":
                p1 = safe_path(root, rel)
                p2 = safe_path(root, to)
                if not p1 or not p2:
                    self.send_err(400, "invalid"); return
                if not os.path.exists(p1):
                    self.send_err(404, "missing"); return
                if os.path.exists(p2):
                    self.send_err(409, "exists"); return
                os.makedirs(os.path.dirname(p2), exist_ok=True)
                os.rename(p1, p2)
                self.send_empty(204)
            elif op == "walk":
                base = safe_path(root, rel)
                if not base or not os.path.isdir(base):
                    self.send_err(404, "missing"); return
                lines = []
                rbase = safe_path(root, "")
                for dp, dns, fns in os.walk(base):
                    dns[:] = sorted(d for d in dns if d != ".okphotos")
                    for fn in sorted(fns):
                        fp = os.path.join(dp, fn)
                        rp = os.path.relpath(fp, rbase).replace(os.sep, "/")
                        st = os.stat(fp)
                        lines.append(json.dumps({"path": rp, "size": st.st_size, "mtime": int(st.st_mtime)}))
                data = ("\n".join(lines) + ("\n" if lines else "")).encode()
                self.send_response(200)
                self.send_header("X-OKDisk-API", "1")
                self.send_header("Content-Type", "application/x-ndjson")
                self.send_header("Content-Length", str(len(data)))
                self.end_headers()
                self.wfile.write(data)
            else:
                self.send_err(404, "missing")
        finally:
            with LOCK:
                STATE["inflight_all"] -= 1
                if root:
                    STATE["inflight_by_root"][root] -= 1
                if op == "put":
                    STATE["inflight_put"] -= 1
                    if root:
                        STATE["inflight_put_by_root"][root] -= 1
                if is_transfer:
                    STATE["inflight_transfer"] -= 1

    def do_GET(self): self.dispatch("GET")
    def do_POST(self): self.dispatch("POST")

srv = ThreadingHTTPServer(("127.0.0.1", 0), H)
srv.daemon_threads = True
print(f"http://127.0.0.1:{srv.server_address[1]}", flush=True)
srv.serve_forever()
PY

MOCK_ROOT="$S/okd_store"
mkdir -p "$MOCK_ROOT"
python3 "$S/mock_okdisk.py" "$MOCK_ROOT" 20 80 35 >"$S/mock.out" 2>"$S/mock.err" &
MOCK_PID=$!
MOCK_URL=
for _ in $(seq 100); do
  MOCK_URL=$(head -n1 "$S/mock.out" 2>/dev/null)
  case "$MOCK_URL" in http://127.0.0.1:*) break ;; esac
  sleep 0.05
done
[ -n "$MOCK_URL" ] || { echo "FAIL: mock okdisk failed to start: $(cat "$S/mock.err")" >&2; exit 1; }
OKD_HOST=${MOCK_URL#http://}

okd_marker() { # SHARE ROLE LIB
  local body
  body=$(printf '{"format":"okphotos-root","version":1,"library_id":"%s","role":"%s","created_at":"2026-12-17T00:00:00Z"}\n' "$3" "$2")
  curl -sf -X POST -H 'X-OKDisk-API: 1' --data-binary "$body" "${MOCK_URL}/_okdisk/v1/init?path=&root=$1" >/dev/null
}
okd_reset() { curl -sf "${MOCK_URL}/_admin/reset" >/dev/null; }
okd_stats() { curl -sf "${MOCK_URL}/_admin/stats"; }
okd_offline() { curl -sf "${MOCK_URL}/_admin/offline?root=$1&after_puts=${2:-0}" >/dev/null; }
okd_online() { curl -sf "${MOCK_URL}/_admin/online?root=$1" >/dev/null; }

# ---- 1. Build representative JPEG + DNG fixtures ----
IMG="$S/img"
mkdir -p "$IMG"
cc -std=c11 -O1 -Icore/tests -o "$S/mkdng" native/tests/mkdng.c || { echo "cannot build mkdng" >&2; exit 1; }
# Create 1 base 1600x1200 JPEG and 1 base DNG preview, then fast unique variants via JPEG comment/trailing marker or distinct seeds
"$CTL" export "synthetic:1600x1200" --out "$IMG/base.jpg" --quality 90 --metadata none --no-icc >/dev/null
"$CTL" export "synthetic:1536x1024" --out "$IMG/prev.jpg" --quality 85 --metadata none --no-icc >/dev/null
python3 - "$IMG/base.jpg" "$IMG" <<'PY'
import sys
base = open(sys.argv[1], "rb").read()
out = sys.argv[2]
# Inject unique JPEG COM segment right after SOI (FFD8) so every JPEG is valid, distinct, and 1600x1200
assert base[:2] == b"\xff\xd8"
for i in range(1, 13):
    tag = f"okp-fixture-jpeg-{i:03d}".encode()
    com = b"\xff\xfe" + len(tag + b"\x00\x00").to_bytes(2, "big") + tag
    with open(f"{out}/j{i:02d}.jpg", "wb") as f:
        f.write(base[:2] + com + base[2:])
PY
for i in 1 2 3 4; do
  "$S/mkdng" 256 192 "$i" "$IMG/r$i.dng" "$IMG/prev.jpg" >/dev/null
done

# Helper: create a Go-layout library pointing working/picked at OKDisk shares
LIB="0123456789abcdef0123456789abcdef"
# Template DB initialized once via `init --root` (migrated schema + library_id)
TPL="$S/tpl"
"$BIN" init --root "$TPL" >/dev/null
LIB=$(sed -n 's/^library_id //p' "$TPL/OKPHOTOS-NATIVE-v1")
[ "${#LIB}" = 32 ] || { echo "FAIL: bad template library_id [$LIB]" >&2; exit 1; }

mkgo_okd() { # DIR WORK_SHARE PICK_SHARE TPR
  local d=$1 ws=$2 ps=$3 tpr=$4
  (umask 077 && mkdir -p "$d/state/catalog" "$d/state/inbox" "$d/state/jobs" "$d/state/snapshots" \
    "$d/cache/thumbs" "$d/cache/previews" "$d/cache/embedded" "$d/cache/originals" "$d/cache/proxies" "$d/cache/tmp" \
    "$d/backup")
  (umask 077 && : >"$d/state/lock")
  cp "$TPL/state/catalog/okphotos.db" "$d/state/catalog/okphotos.db"
  chmod 600 "$d/state/catalog/okphotos.db"
  okd_marker "$ws" working "$LIB"
  okd_marker "$ps" picked "$LIB"
  mkdir -p "$d/backup/.okphotos"
  printf '{"format":"okphotos-root","version":1,"library_id":"%s","role":"backup","created_at":"2026-12-17T00:00:00Z"}\n' "$LIB" >"$d/backup/.okphotos/root.json"
  cat >"$d/state/config.json" <<EOF
{
  "version": 1,
  "roots": {
    "working": "okdisk://${OKD_HOST}/${ws}",
    "picked": "okdisk://${OKD_HOST}/${ps}",
    "backup": "${d}/backup"
  },
  "settings": {
    "apply": { "policy": "manual", "at": "02:00", "idle_minutes": 15 },
    "auto_demote": false,
    "verify": "hash",
    "transfers_per_root": ${tpr},
    "watchdog_seconds": 30,
    "cache": {
      "originals_cap_bytes": 0,
      "previews_cap_bytes": 1000000000,
      "embedded_cap_bytes": 1000000000,
      "proxies_cap_bytes": 1000000000,
      "inbox_min_free_bytes": 1073741824
    },
    "backup": {
      "schedule": { "mode": "daily", "at": "03:00", "interval_minutes": null, "after_apply": false },
      "retention": { "daily": 7, "weekly": 4, "monthly": 12 }
    },
    "deep_verify": { "mode": "off", "at": "01:00", "slice_minutes": 60 }
  }
}
EOF
  chmod 600 "$d/state/config.json"
}

URL=
start_daemon() { # [ENV=VAL...] -- ARGS...
  local envs=()
  while [ $# -gt 0 ] && [ "$1" != -- ]; do envs+=("$1"); shift; done
  shift
  : >"$S/d.out"
  env ${envs[@]+"${envs[@]}"} "${DAEMON:-$BIN}" "$@" --port 0 >"$S/d.out" 2>>"$S/d.err" </dev/null &
  SERVER=$!
  URL=
  for _ in $(seq 150); do
    URL=$(head -n1 "$S/d.out" 2>/dev/null)
    case "$URL" in http://127.0.0.1:*/) return 0 ;; esac
    kill -0 "$SERVER" 2>/dev/null || break
    sleep 0.05
  done
  fail "start_daemon $*: $(tail -5 "$S/d.err")"
  exit 1
}
stop_daemon() {
  [ -n "${SERVER:-}" ] || return 0
  kill -TERM "$SERVER" 2>/dev/null
  wait "$SERVER"
  eq "stop exit 0" "$?" 0
  SERVER=
}
req() { # METHOD PATH [BODY]
  local args=(-s -o "$S/body" -w '%{http_code}' -X "$1")
  [ "$1" != GET ] && args+=(-H 'X-OKPhotos: 1')
  [ -n "${3-}" ] && [ "$1" != GET ] && args+=(-H 'Content-Type: application/json' --data-binary "$3")
  ST=$(curl -s --path-as-is "${args[@]}" "${URL}${2#/}") || ST=000
}
wait_job() { # JOB_ID
  JSTATE=timeout
  for _ in $(seq 400); do
    req GET "/api/jobs/$1"
    local st
    st=$(jq -r '.job.state // empty' "$S/body")
    case "$st" in done | failed | cancelled) JSTATE=$st; break ;; esac
    sleep 0.05
  done
  jq -c '.job.result // ((.job.message // .job.progress.message // "") | fromjson? // null)' "$S/body" >"$S/result"
}
wait_stored() { # DB WANT_COUNT
  local db=$1 want=$2
  for _ in $(seq 400); do
    local n
    n=$(sqlite3 -batch "$db" "SELECT count(*) FROM assets WHERE tier = 'working'" 2>/dev/null || echo 0)
    local live
    live=$(sqlite3 -batch "$db" "SELECT count(*) FROM ops WHERE state IN ('queued','running','retrying')" 2>/dev/null || echo 1)
    if [ "$n" = "$want" ] && [ "$live" = "0" ]; then return 0; fi
    sleep 0.05
  done
  return 1
}
now_ms() { python3 -c 'import time; print(int(time.time()*1000))'; }
check_integrity() { # LABEL DB
  eq "$1: PRAGMA integrity_check" "$(sqlite3 -batch "$2" 'PRAGMA integrity_check')" ok
  eq "$1: PRAGMA foreign_key_check" "$(sqlite3 -batch "$2" 'PRAGMA foreign_key_check')" ""
}
verify_okd_hashes() { # LABEL DB SHARE [TIER]
  local label=$1 db=$2 share=$3 tier=${4:-working}
  local bad=0 checked=0
  while IFS='|' read -r hex sp; do
    [ -n "$hex" ] || continue
    checked=$((checked + 1))
    local fp="$MOCK_ROOT/$share/$sp"
    if [ ! -f "$fp" ]; then
      fail "$label: missing $share/$sp"
      bad=$((bad + 1))
      continue
    fi
    local got
    got=$(sha256sum "$fp" | cut -c1-64)
    if [ "$got" != "$hex" ]; then
      fail "$label: sha mismatch for $sp ($got != $hex)"
      bad=$((bad + 1))
    fi
  done < <(sqlite3 -batch "$db" "SELECT lower(hex(coalesce(file_sha256, sha256))), stored_path FROM assets WHERE tier = '$tier' ORDER BY id")
  ok "$label: verified >=1 file ($checked)" "[ '$checked' -gt 0 ]"
  eq "$label: byte-for-byte SHA-256 verified ($checked files)" "$bad" 0
}

# ---- Test 1: Bounded OKDisk Concurrency (tpr=1 vs tpr=4) & Speedup ----
SRC1="$S/src1"
mkdir -p "$SRC1/day1" "$SRC1/day2"
for i in 1 2 3 4; do cp "$IMG/j0$i.jpg" "$SRC1/day1/p0$i.jpg"; done
cp "$IMG/r1.dng" "$SRC1/day1/raw1.dng"
cp "$IMG/r2.dng" "$SRC1/day1/raw2.dng"
for i in 5 6 7 8; do cp "$IMG/j0$i.jpg" "$SRC1/day2/p0$i.jpg"; done
cp "$IMG/r3.dng" "$SRC1/day2/raw3.dng"
cp "$IMG/r4.dng" "$SRC1/day2/raw4.dng"

run_tpr_case() { # NAME WS PS TPR
  local name=$1 ws=$2 ps=$3 tpr=$4
  local tdir="$S/t_$name"
  mkgo_okd "$tdir" "$ws" "$ps" "$tpr"
  start_daemon -- --state "$tdir/state" --cache "$tdir/cache" --okdisk "okdisk://${OKD_HOST}/${ws}" --okdisk "okdisk://${OKD_HOST}/${ps}"
  req POST /api/import/scan "{\"source\":\"$SRC1\",\"dest_folder\":\"Trip\"}"
  wait_job "$(jq -r .job_id "$S/body")"
  eq "$name: scan done" "$JSTATE" done
  local sid
  sid=$(jq -r .scan_id "$S/result")
  okd_reset
  local t0 t1
  t0=$(now_ms)
  req POST /api/import "{\"scan_id\":\"$sid\"}"
  wait_job "$(jq -r .job_id "$S/body")"
  eq "$name: import done" "$JSTATE" done
  ok "$name: all 12 stored" "wait_stored '$tdir/state/catalog/okphotos.db' 12"
  t1=$(now_ms)
  ELAPSED=$((t1 - t0))
  okd_stats >"$S/stats_${name}.json"
  stop_daemon
  verify_okd_hashes "$name" "$tdir/state/catalog/okphotos.db" "$ws"
  eq "$name: inbox drained" "$(find "$tdir/state/inbox" -type f | wc -l)" 0
  check_integrity "$name" "$tdir/state/catalog/okphotos.db"
}

run_tpr_case tpr1 W_TPR1 P_TPR1 1
T_TPR1=$ELAPSED
run_tpr_case tpr4 W_TPR4 P_TPR4 4
T_TPR4=$ELAPSED

echo "parallel_import_okdisk.sh: 12 photos (8 JPEG + 4 DNG) -> OKDisk (op=20ms put=80ms hash=35ms): tpr=1 ${T_TPR1}ms vs tpr=4 ${T_TPR4}ms"
echo "  tpr=1 stats: $(cat "$S/stats_tpr1.json")"
echo "  tpr=4 stats: $(cat "$S/stats_tpr4.json")"

eq "tpr=1: max_inflight_put == 1" "$(jq -r .max_inflight_put "$S/stats_tpr1.json")" 1
eq "tpr=1: max_inflight_transfer == 1" "$(jq -r .max_inflight_transfer "$S/stats_tpr1.json")" 1
eq "tpr=1: no protocol violations" "$(jq -r '.violations | length' "$S/stats_tpr1.json")" 0
ok "tpr=1: marker cache TTL worked (<= 4 reads)" "[ $(jq -r .marker_reads "$S/stats_tpr1.json") -le 4 ]"
ok "tpr=1: mkdir cache worked (== 2)" "[ $(jq -r '.op_counts.mkdir // 0' "$S/stats_tpr1.json") -eq 2 ]"

ok "tpr=4: real parallel puts (>= 2)" "[ $(jq -r .max_inflight_put "$S/stats_tpr4.json") -ge 2 ]"
ok "tpr=4: never exceeds per-root cap (<= 4)" "[ $(jq -r '.max_inflight_by_root.W_TPR4 // 0' "$S/stats_tpr4.json") -le 4 ]"
ok "tpr=4: max_inflight_transfer <= 4" "[ $(jq -r .max_inflight_transfer "$S/stats_tpr4.json") -le 4 ]"
eq "tpr=4: no protocol violations" "$(jq -r '.violations | length' "$S/stats_tpr4.json")" 0
ok "tpr=4: marker cache TTL worked (<= 4 reads)" "[ $(jq -r .marker_reads "$S/stats_tpr4.json") -le 4 ]"
eq "tpr=4: coalesced mkdir cache (2 dirs -> 2 mkdirs)" "$(jq -r '.op_counts.mkdir // 0' "$S/stats_tpr4.json")" 2
ok "tpr=4: persistent keep-alive TCP reuse (<= 10 ports)" "[ $(jq -r .unique_tcp_ports "$S/stats_tpr4.json") -le 10 ]"
ok "tpr=4 faster than tpr=1 (${T_TPR4}ms < ${T_TPR1}ms * 0.70)" "python3 -c 'import sys; sys.exit(0 if int(sys.argv[1]) * 100 < int(sys.argv[2]) * 70 else 1)' '$T_TPR4' '$T_TPR1'"

# ---- Test 2: Deterministic Dedup, Collisions, Stacking + Import Worker Concurrency ----
SRC2="$S/src2"
mkdir -p "$SRC2/a"
cp "$IMG/j01.jpg" "$SRC2/a/01_orig.jpg"
cp "$IMG/j01.jpg" "$SRC2/a/99_dup_of_01.jpg"       # intra-scan duplicate of 01_orig.jpg
cp "$IMG/r1.dng"  "$SRC2/a/IMG_0001.DNG"          # RAW+JPEG stack pair
cp "$IMG/j02.jpg" "$SRC2/a/IMG_0001.JPG"
cp "$IMG/r1.dng"  "$SRC2/a/ZZ_dup_raw.dng"        # intra-scan duplicate of IMG_0001.DNG
cp "$IMG/j03.jpg" "$SRC2/a/clash.jpg"             # will exist in first import
cp "$IMG/j04.jpg" "$SRC2/a/04.jpg"
cp "$IMG/j05.jpg" "$SRC2/a/05.jpg"
cp "$IMG/j06.jpg" "$SRC2/a/06.jpg"
cp "$IMG/r2.dng"  "$SRC2/a/07.dng"
cp "$IMG/r3.dng"  "$SRC2/a/08.dng"
: >"$SRC2/a/empty.jpg"                            # empty damaged

SRC2B="$S/src2b"
mkdir -p "$SRC2B/a"
cp "$IMG/j07.jpg" "$SRC2B/a/CLASH.JPG"            # case-folded collision -> CLASH-2.JPG
cp "$IMG/j08.jpg" "$SRC2B/a/clash-2.jpg"          # collides with CLASH-2.JPG -> clash-2-2.jpg
SRC2C="$S/src2c"
mkdir -p "$SRC2C/a"
cp "$IMG/j09.jpg" "$SRC2C/a/Clash.jpg"            # second case-folded collision -> Clash-3.jpg

T2="$S/t_det"
mkgo_okd "$T2" W_DET P_DET 3
okd_reset
ISTATS="$S/import_stats.log"
if [ -n "$HOOKS_BIN" ]; then
  DAEMON=$HOOKS_BIN start_daemon OKPHOTOS_TEST_IMPORT_STATS="$ISTATS" -- --state "$T2/state" --cache "$T2/cache" --okdisk "okdisk://${OKD_HOST}/W_DET" --okdisk "okdisk://${OKD_HOST}/P_DET"
else
  start_daemon -- --state "$T2/state" --cache "$T2/cache" --okdisk "okdisk://${OKD_HOST}/W_DET" --okdisk "okdisk://${OKD_HOST}/P_DET"
fi
req POST /api/import/scan "{\"source\":\"$SRC2\",\"dest_folder\":\"Det\"}"
wait_job "$(jq -r .job_id "$S/body")"
eq "det1: scan done" "$JSTATE" done
eq "det1: deterministic scan counts" "$(jq -c '[.counts.new, .counts.duplicate, .counts.damaged]' "$S/result")" '[9,2,1]'
req POST /api/import "{\"scan_id\":\"$(jq -r .scan_id "$S/result")\"}"
wait_job "$(jq -r .job_id "$S/body")"
eq "det1: import done" "$JSTATE" done
eq "det1: imported/duplicates" "$(jq -c '[.imported, .duplicates, (.damaged | length)]' "$S/result")" '[9,2,1]'
ok "det1: all 9 stored on OKDisk" "wait_stored '$T2/state/catalog/okphotos.db' 9"

# Second & third imports testing deterministic collision suffixes (-2, -2-2, -3)
req POST /api/import/scan "{\"source\":\"$SRC2B\",\"dest_folder\":\"Det\"}"
wait_job "$(jq -r .job_id "$S/body")"
eq "det2: scan done" "$JSTATE" done
req POST /api/import "{\"scan_id\":\"$(jq -r .scan_id "$S/result")\"}"
wait_job "$(jq -r .job_id "$S/body")"
eq "det2: import done" "$JSTATE" done
ok "det2: all 11 stored on OKDisk" "wait_stored '$T2/state/catalog/okphotos.db' 11"

req POST /api/import/scan "{\"source\":\"$SRC2C\",\"dest_folder\":\"Det\"}"
wait_job "$(jq -r .job_id "$S/body")"
eq "det3: scan done" "$JSTATE" done
req POST /api/import "{\"scan_id\":\"$(jq -r .scan_id "$S/result")\"}"
wait_job "$(jq -r .job_id "$S/body")"
eq "det3: import done" "$JSTATE" done
ok "det3: all 12 stored on OKDisk" "wait_stored '$T2/state/catalog/okphotos.db' 12"

# Check deterministic names, dedup pointers, stacking, and renditions
DB2="$T2/state/catalog/okphotos.db"
eq "det: collision names deterministic" \
  "$(sqlite3 -batch "$DB2" "SELECT group_concat(name, ',') FROM (SELECT name FROM assets WHERE lower(name) LIKE 'clash%' ORDER BY id)")" \
  "clash.jpg,CLASH-2.JPG,clash-2-2.jpg,Clash-3.jpg"
eq "det: RAW+JPEG stacked with RAW on top" \
  "$(sqlite3 -batch "$DB2" "SELECT count(*), sum(CASE WHEN kind='raw' AND stack_top=1 THEN 1 ELSE 0 END) FROM assets WHERE stack_id IS NOT NULL")" \
  "2|1"
eq "det: intra-scan duplicates recorded" \
  "$(sqlite3 -batch "$DB2" "SELECT count(*) FROM import_files WHERE state = 'duplicate'")" 2
# Re-scanning SRC2 detects all 11 non-empty files as library duplicates with dup_of resolved
req POST /api/import/scan "{\"source\":\"$SRC2\",\"dest_folder\":\"Det\"}"
wait_job "$(jq -r .job_id "$S/body")"
eq "det re-scan: all 11 library duplicates + 1 empty damaged" "$(jq -c '[.counts.new, .counts.duplicate, .counts.damaged]' "$S/result")" '[0,11,1]'
eq "det: 12 thumbs cached" "$(find "$T2/cache/thumbs" -name '*-0.jpg' | wc -l)" 12
eq "det: 12 previews cached" "$(find "$T2/cache/previews" -name '*-0.jpg' | wc -l)" 12

# Verify real import & scan worker concurrency on multi-core hosts
if [ -n "$HOOKS_BIN" ]; then
  CPUS=$(python3 -c 'import os; print(os.cpu_count() or 1)')
  if [ "$CPUS" -ge 2 ]; then
    SCAN_PEAK=$(awk '/^scan / { sub(/peak=/,"",$2); if ($2+0 > m) m=$2+0 } END { print m+0 }' "$ISTATS")
    IMP_PEAK=$(awk '/^go_import / { sub(/peak=/,"",$2); if ($2+0 > m) m=$2+0 } END { print m+0 }' "$ISTATS")
    echo "  import worker stats: scan_peak=${SCAN_PEAK} go_import_peak=${IMP_PEAK} (cpus=${CPUS})"
    ok "scan real concurrency (peak >= 2)" "[ '$SCAN_PEAK' -ge 2 ]"
    ok "go_import real concurrency (peak >= 2)" "[ '$IMP_PEAK' -ge 2 ]"
  fi
fi

# ---- Test 3: Parallel Promote Batch (working -> picked, both okdisk://) + Phase-2 Barrier ----
okd_reset
IDS=$(sqlite3 -batch "$DB2" "SELECT group_concat(id, ',') FROM (SELECT id FROM assets ORDER BY id LIMIT 6)")
req POST /api/assets/marks "{\"ids\":[$IDS],\"flag\":\"pick\"}"
eq "promote: marks set" "$ST" 200
req GET /api/storage/plan
eq "promote: plan ok" "$ST" 200
PID_PLAN=$(jq -r .plan_id "$S/body")
req POST /api/storage/apply "{\"plan_id\":\"$PID_PLAN\"}"
eq "promote: apply accepted" "$ST" 202
wait_job "$(jq -r .job_id "$S/body")"
eq "promote: batch done" "$JSTATE" done
okd_stats >"$S/stats_promote.json"
echo "  promote (6 photos okdisk->okdisk tpr=3) stats: $(cat "$S/stats_promote.json")"
ok "promote: real parallel puts to picked (>= 2)" "[ $(jq -r '.max_inflight_put_by_root.P_DET // 0' "$S/stats_promote.json") -ge 2 ]"
ok "promote: never exceeds per-root cap (<= 3)" "[ $(jq -r '.max_inflight_by_root.P_DET // 0' "$S/stats_promote.json") -le 3 ]"
eq "promote: 6 in picked, 6 in working" "$(sqlite3 -batch "$DB2" "SELECT sum(tier='picked'), sum(tier='working') FROM assets")" "6|6"
eq "promote: 6 sidecars on picked" "$(find "$MOCK_ROOT/P_DET" -name '*.okp' | wc -l)" 6
eq "promote: phase-2 released all 6 from working" "$(find "$MOCK_ROOT/W_DET/Det" -type f | wc -l)" 6
stop_daemon
verify_okd_hashes "det+promote working" "$DB2" W_DET working
verify_okd_hashes "det+promote picked" "$DB2" P_DET picked
check_integrity "det+promote" "$DB2"

# ---- Test 4: Mid-Batch OKDisk Offline -> Blocked -> Re-Online Drain ----
SRC4="$S/src4"
mkdir -p "$SRC4/o"
for i in 1 2 3 4 5 6 7 8; do cp "$IMG/j0$i.jpg" "$SRC4/o/f0$i.jpg"; done
T4="$S/t_off"
mkgo_okd "$T4" W_OFF P_OFF 4
okd_reset
okd_offline W_OFF 2  # go offline right after 2 puts succeed!
start_daemon -- --state "$T4/state" --cache "$T4/cache" --okdisk "okdisk://${OKD_HOST}/W_OFF" --okdisk "okdisk://${OKD_HOST}/P_OFF"
req POST /api/import/scan "{\"source\":\"$SRC4\",\"dest_folder\":\"Off\"}"
wait_job "$(jq -r .job_id "$S/body")"
req POST /api/import "{\"scan_id\":\"$(jq -r .scan_id "$S/result")\"}"
wait_job "$(jq -r .job_id "$S/body")"
eq "offline: import finished to inbox" "$JSTATE" done
# Wait until all live ops settle to blocked (none queued/running)
DB4="$T4/state/catalog/okphotos.db"
for _ in $(seq 200); do
  rem=$(sqlite3 -batch "$DB4" "SELECT count(*) FROM ops WHERE state IN ('queued','running','retrying')")
  [ "$rem" = "0" ] && break
  sleep 0.05
done
BLK=$(sqlite3 -batch "$DB4" "SELECT count(*) FROM ops WHERE state = 'blocked'")
FLD=$(sqlite3 -batch "$DB4" "SELECT count(*) FROM ops WHERE state = 'failed'")
ok "offline mid-batch: some ops blocked (>0, got $BLK)" "[ '$BLK' -gt 0 ]"
eq "offline mid-batch: zero failed ops" "$FLD" 0
# Bring OKDisk back online and wake blocked ops via GET /api/storage/ops (storage_kick)
okd_online W_OFF
req GET /api/storage/ops
eq "re-online: GET /api/storage/ops ok" "$ST" 200
ok "re-online: all 8 stored cleanly" "wait_stored '$DB4' 8"
stop_daemon
verify_okd_hashes "re-online" "$DB4" W_OFF
eq "re-online: inbox drained" "$(find "$T4/state/inbox" -type f | wc -l)" 0
check_integrity "re-online" "$DB4"

# ---- Test 5: Parallel Crash Recovery + Native-Layout Parallel Import ----
if [ -n "$HOOKS_BIN" ]; then
  T5="$S/t_crash"
  mkgo_okd "$T5" W_CRASH P_CRASH 4
  okd_reset
  DAEMON=$HOOKS_BIN start_daemon OKPHOTOS_IMPORT_KILL_AT="handed:3" -- --state "$T5/state" --cache "$T5/cache" --okdisk "okdisk://${OKD_HOST}/W_CRASH" --okdisk "okdisk://${OKD_HOST}/P_CRASH"
  req POST /api/import/scan "{\"source\":\"$SRC4\",\"dest_folder\":\"Crash\"}"
  wait_job "$(jq -r .job_id "$S/body")"
  req POST /api/import "{\"scan_id\":\"$(jq -r .scan_id "$S/result")\"}"
  for _ in $(seq 200); do kill -0 "$SERVER" 2>/dev/null || break; sleep 0.05; done
  { wait "$SERVER"; KST=$?; } 2>/dev/null
  SERVER=
  eq "parallel crash: killed at handed:3 (SIGKILL)" "$KST" 137
  # Restart normal binary and verify complete recovery + full OKDisk drain
  start_daemon -- --state "$T5/state" --cache "$T5/cache" --okdisk "okdisk://${OKD_HOST}/W_CRASH" --okdisk "okdisk://${OKD_HOST}/P_CRASH"
  DB5="$T5/state/catalog/okphotos.db"
  for _ in $(seq 300); do
    [ "$(sqlite3 -batch "$DB5" "SELECT state FROM imports LIMIT 1")" = "done" ] && break
    sleep 0.05
  done
  eq "parallel crash: import resumed and done" "$(sqlite3 -batch "$DB5" "SELECT state FROM imports LIMIT 1")" done
  ok "parallel crash: all 8 stored on OKDisk" "wait_stored '$DB5' 8"
  stop_daemon
  eq "parallel crash: 8 unique assets" "$(sqlite3 -batch "$DB5" "SELECT count(*), count(DISTINCT sha256) FROM assets")" "8|8"
  eq "parallel crash: inbox drained" "$(find "$T5/state/inbox" -type f | wc -l)" 0
  verify_okd_hashes "parallel crash" "$DB5" W_CRASH
  check_integrity "parallel crash" "$DB5"

  # Native-layout (--root) parallel import worker concurrency & integrity
  NR="$S/natroot"
  "$BIN" init --root "$NR" >/dev/null
  mkdir -p "$NR/originals/working" "$NR/originals/picked" "$NR/backup" "$NR/inbox/src"
  for i in 1 2 3 4 5 6 7 8; do cp "$IMG/j0$i.jpg" "$NR/inbox/src/n0$i.jpg"; done
  NSTATS="$S/native_stats.log"
  DAEMON=$HOOKS_BIN start_daemon OKPHOTOS_TEST_IMPORT_STATS="$NSTATS" -- --root "$NR"
  req PUT /api/storage/roots "{\"working\":\"$NR/originals/working\",\"picked\":\"$NR/originals/picked\",\"backup\":\"$NR/backup\",\"create_markers\":true}"
  eq "native: roots set" "$ST" 200
  req POST /api/import/scan "{\"source\":\"$NR/inbox/src\",\"dest_folder\":\"Nat\"}"
  wait_job "$(jq -r .job_id "$S/body")"
  eq "native: scan done" "$JSTATE" done
  req POST /api/import "{\"scan_id\":\"$(jq -r .scan_id "$S/result")\"}"
  wait_job "$(jq -r .job_id "$S/body")"
  eq "native: import done" "$JSTATE" done
  stop_daemon
  eq "native: 8 assets stored" "$(sqlite3 -batch "$NR/state/catalog/okphotos.db" "SELECT count(*) FROM assets")" 8
  eq "native: 8 thumbs" "$(find "$NR/cache/thumbs" -name '*-0.jpg' | wc -l)" 8
  eq "native: 8 previews" "$(find "$NR/cache/previews" -name '*-0.jpg' | wc -l)" 8
  check_integrity "native" "$NR/state/catalog/okphotos.db"
  CPUS=$(python3 -c 'import os; print(os.cpu_count() or 1)')
  if [ "$CPUS" -ge 2 ]; then
    NPEAK=$(awk '/^native_import / { sub(/peak=/,"",$2); if ($2+0 > m) m=$2+0 } END { print m+0 }' "$NSTATS")
    echo "  native_import worker peak=${NPEAK} (cpus=${CPUS})"
    ok "native_import real concurrency (peak >= 2)" "[ '$NPEAK' -ge 2 ]"
  fi
fi

echo "parallel_import_okdisk.sh: $PASS passed, $FAIL failed"
[ "$FAIL" -eq 0 ]
