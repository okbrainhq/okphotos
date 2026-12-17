#!/bin/bash
# native/tests/develop_prefetch_proxy.sh - regression tests for native Develop fast preview,
# .okpx SSD proxies, and bounded non-blocking latest-wins background prefetch (including
# OKDisk-backed working roots with originals_cap_bytes=0).
#
#   BIN=/abs/build/okphotos-native bash native/tests/develop_prefetch_proxy.sh
#
# Isolated scratch under TMPDIR with private HOME, generated synthetic DNGs (mkdng.c), and a
# private loopback-only OKDisk v1 fixture on 127.0.0.1. No real storage, prod data or external
# network. Needs cc, curl, jq, sqlite3, sha256sum, python3.
set -u
. "$(dirname "$0")/lib/compat.sh"

BIN=${BIN:?set BIN to the absolute path of okphotos-native}
[ -x "$BIN" ] || { echo "develop_prefetch_proxy.sh: $BIN is not executable" >&2; exit 1; }
for t in cc curl jq sqlite3 sha256sum python3; do
  command -v "$t" >/dev/null || { echo "develop_prefetch_proxy.sh: $t not found" >&2; exit 1; }
done
[ -f native/tests/mkdng.c ] || { echo "develop_prefetch_proxy.sh: run from the repository root" >&2; exit 1; }

S=$(mktemp -d "${TMPDIR:-/tmp}/okp-dev-pf.XXXXXX") || exit 1
S=$(cd "$S" && pwd -P)
chmod 700 "$S"
cleanup() {
  chmod -R u+rwx "$S" 2>/dev/null
  if [ "${KEEP:-0}" = 1 ]; then echo "kept $S"; else rm -rf "$S"; fi
}
trap cleanup EXIT
trap 'exit 1' INT TERM

cat >"$S/run.py" <<'PYEOF'
import hashlib
import http.client
import http.server
import json
import os
import shutil
import socketserver
import sqlite3
import subprocess
import sys
import threading
import time
import urllib.parse

BIN = sys.argv[1]
WORK = sys.argv[2]

ENV = os.environ.copy()
ENV.update({
    "HOME": os.path.join(WORK, "home"),
    "XDG_DATA_HOME": "",
    "XDG_CACHE_HOME": "",
    "OKPHOTOS_STATE": "",
    "OKPHOTOS_CACHE": "",
    "OKPHOTOS_TEMP": "",
    "no_proxy": "*",
    "NO_PROXY": "*",
    "http_proxy": "",
    "HTTP_PROXY": "",
    "all_proxy": "",
    "ALL_PROXY": "",
})
os.makedirs(ENV["HOME"], exist_ok=True)

PASS = 0
FAIL = 0


def check(name, cond, detail=""):
    global PASS, FAIL
    if cond:
        PASS += 1
    else:
        FAIL += 1
        print(f"FAIL: {name}" + (f": {detail}" if detail else ""), file=sys.stderr)


def sha256_bytes(b: bytes) -> str:
    return hashlib.sha256(b).hexdigest()


class OKDiskFixture:
    def __init__(self, lib_id: str):
        self.lib_id = lib_id
        self.lock = threading.Lock()
        self.files = {}
        self.events = []
        self.completed_rels = []
        self.aborted_rels = []
        self.rtt_s = 0.0
        self.mbps = 0.0
        self.slow_rels = {}  # rel -> mbps override
        self.active = 0
        self.max_concurrent = 0
        self.server = None
        self.port = 0

    def put_marker(self, share: str, role: str):
        m = json.dumps({
            "format": "okphotos-root",
            "version": 1,
            "library_id": self.lib_id,
            "role": role,
            "created_at": "2026-12-16T10:00:00Z",
        }).encode()
        with self.lock:
            self.files[(share, ".okphotos/root.json")] = m

    def drop_marker(self, share: str):
        with self.lock:
            self.files.pop((share, ".okphotos/root.json"), None)

    def put_file(self, share: str, rel: str, data: bytes):
        with self.lock:
            self.files[(share, rel)] = data

    def reset_stats(self):
        with self.lock:
            self.events.clear()
            self.completed_rels.clear()
            self.aborted_rels.clear()
            self.max_concurrent = 0

    def stats(self):
        with self.lock:
            return {
                "marker_reads": sum(1 for e in self.events if e["op"] == "file" and e["rel"] == ".okphotos/root.json"),
                "file_rels": [e["rel"] for e in self.events if e["op"] == "file" and e["rel"] != ".okphotos/root.json"],
                "completed_rels": list(self.completed_rels),
                "aborted_rels": list(self.aborted_rels),
                "max_concurrent": self.max_concurrent,
            }

    def start(self):
        fx = self

        class Handler(http.server.BaseHTTPRequestHandler):
            protocol_version = "HTTP/1.1"

            def log_message(self, fmt, *args):
                pass

            def handle_one_request(self):
                try:
                    super().handle_one_request()
                except (ConnectionResetError, BrokenPipeError, OSError):
                    self.close_connection = True

            def send_raw(self, code, hdrs, body):
                try:
                    self.send_response(code)
                    self.send_header("X-OKDisk-API", "1")
                    for k, v in hdrs:
                        self.send_header(k, v)
                    self.end_headers()
                    if body:
                        self.wfile.write(body)
                        self.wfile.flush()
                except (BrokenPipeError, ConnectionResetError, OSError):
                    self.close_connection = True

            def do_GET(self):
                u = urllib.parse.urlsplit(self.path)
                op = u.path.removeprefix("/_okdisk/v1/")
                q = {k: v[0] for k, v in urllib.parse.parse_qs(u.query, keep_blank_values=True).items()}
                share = q.get("root", "")
                rel = q.get("path", "")
                with fx.lock:
                    fx.events.append({"t": time.monotonic(), "op": op, "share": share, "rel": rel})
                    data = fx.files.get((share, rel))
                    marker_b = fx.files.get((share, ".okphotos/root.json"))
                    rtt = fx.rtt_s
                    mbps = fx.slow_rels.get(rel, fx.mbps)
                if rtt > 0:
                    time.sleep(rtt)
                if op == "file" and rel != ".okphotos/root.json":
                    ok = False
                    if marker_b:
                        try:
                            m = json.loads(marker_b)
                            ok = m.get("library_id") == q.get("library") and m.get("role") == q.get("role")
                        except Exception:
                            ok = False
                    if not ok:
                        body = b'{"error":"offline"}'
                        self.send_raw(409, [("Content-Type", "application/json"), ("Content-Length", str(len(body)))], body)
                        return
                if op == "file":
                    if data is None:
                        body = b'{"error":"missing"}'
                        self.send_raw(404, [("Content-Type", "application/json"), ("Content-Length", str(len(body)))], body)
                        return
                    h = sha256_bytes(data)
                    if rel == ".okphotos/root.json" or mbps <= 0:
                        self.send_raw(200, [("Content-Length", str(len(data))), ("X-Content-SHA256", h)], data)
                        if rel != ".okphotos/root.json":
                            with fx.lock:
                                fx.completed_rels.append(rel)
                        return
                    with fx.lock:
                        fx.active += 1
                        if fx.active > fx.max_concurrent:
                            fx.max_concurrent = fx.active
                    try:
                        self.send_response(200)
                        self.send_header("X-OKDisk-API", "1")
                        self.send_header("Content-Length", str(len(data)))
                        self.send_header("X-Content-SHA256", h)
                        self.end_headers()
                        chunk = 64 * 1024
                        rate = mbps * 1024 * 1024
                        sent = 0
                        t0 = time.monotonic()
                        while sent < len(data):
                            part = data[sent:sent + chunk]
                            try:
                                self.wfile.write(part)
                                self.wfile.flush()
                            except (BrokenPipeError, ConnectionResetError, OSError):
                                with fx.lock:
                                    fx.aborted_rels.append(rel)
                                self.close_connection = True
                                return
                            sent += len(part)
                            target = sent / rate
                            elapsed = time.monotonic() - t0
                            if target > elapsed:
                                time.sleep(target - elapsed)
                        with fx.lock:
                            fx.completed_rels.append(rel)
                    finally:
                        with fx.lock:
                            fx.active -= 1
                else:
                    body = b'{"error":"invalid"}'
                    self.send_raw(400, [("Content-Type", "application/json"), ("Content-Length", str(len(body)))], body)

        class ThreadedServer(socketserver.ThreadingMixIn, http.server.HTTPServer):
            daemon_threads = True
            allow_reuse_address = True

        self.server = ThreadedServer(("127.0.0.1", 0), Handler)
        self.port = self.server.server_address[1]
        threading.Thread(target=self.server.serve_forever, daemon=True).start()

    def stop(self):
        if self.server:
            self.server.shutdown()
            self.server.server_close()


def req(port: int, method: str, path: str, body=None, timeout=30.0):
    t0 = time.monotonic()
    conn = http.client.HTTPConnection("127.0.0.1", port, timeout=timeout)
    headers = {"X-OKPhotos": "1"}
    payload = None
    if body is not None:
        headers["Content-Type"] = "application/json"
        payload = json.dumps(body).encode()
    conn.request(method, path, body=payload, headers=headers)
    resp = conn.getresponse()
    raw = resp.read()
    hdrs = {k.lower(): v for k, v in resp.getheaders()}
    conn.close()
    return resp.status, hdrs, raw, (time.monotonic() - t0) * 1000.0


def open_ready(port: int, asset_id: int, timeout=20.0):
    t0 = time.monotonic()
    calls = 0
    while True:
        calls += 1
        st, _, raw, _ = req(port, "POST", "/api/develop/open", {"id": asset_id})
        if st != 200:
            return st, json.loads(raw) if raw else {}, calls, (time.monotonic() - t0) * 1000.0
        doc = json.loads(raw)
        bstate = (doc.get("base") or {}).get("state")
        if bstate in ("ready", "failed") or time.monotonic() - t0 > timeout:
            return st, doc, calls, (time.monotonic() - t0) * 1000.0
        time.sleep(0.05)


def render_fit(port: int, sid: str, seq: int, params=None, out_w=320, out_h=211):
    body = {
        "session": sid,
        "seq": seq,
        "view": {"x": 0, "y": 0, "w": 1, "h": 1, "out_w": out_w, "out_h": out_h, "flags": []},
        "fmt": "rgba8",
    }
    if params is not None:
        body["params"] = params
    return req(port, "POST", "/api/develop/render", body)


def render_1to1(port: int, sid: str, seq: int, params=None):
    body = {
        "session": sid,
        "seq": seq,
        "view": {"x": 0.25, "y": 0.25, "w": 0.1, "h": 0.1, "out_w": 420, "out_h": 280, "flags": []},
        "fmt": "rgba8",
    }
    if params is not None:
        body["params"] = params
    return req(port, "POST", "/api/develop/render", body)


def start_daemon(args, logbase):
    of = open(logbase + ".out", "w+b")
    ef = open(logbase + ".err", "w+b")
    proc = subprocess.Popen([BIN] + args + ["--port", "0"], stdout=of, stderr=ef, env=ENV)
    port = None
    for _ in range(200):
        of.seek(0)
        line = of.readline().decode(errors="ignore").strip()
        if line.startswith("http://127.0.0.1:"):
            port = int(line.split(":")[2].rstrip("/"))
            break
        if proc.poll() is not None:
            ef.seek(0)
            raise RuntimeError(f"daemon exited: {ef.read().decode(errors='ignore')}")
        time.sleep(0.05)
    if port is None:
        proc.kill()
        raise RuntimeError("daemon did not start")
    return proc, port, of, ef


def stop_daemon(proc, of, ef, logbase):
    proc.terminate()
    try:
        rc = proc.wait(timeout=10)
    except subprocess.TimeoutExpired:
        proc.kill()
        rc = proc.wait()
    of.close()
    ef.close()
    with open(logbase + ".err", "r", errors="ignore") as f:
        err = f.read()
    check(f"daemon clean stop ({os.path.basename(logbase)})", rc == 0, f"rc={rc}")
    check(f"no sanitizer report ({os.path.basename(logbase)})",
          "ERROR: AddressSanitizer" not in err and "WARNING: ThreadSanitizer" not in err and "runtime error:" not in err,
          err[-400:])


def proxy_path(cache_dir: str, sha: str) -> str:
    return os.path.join(cache_dir, "proxies", sha[:2], sha[2:4], f"{sha}.okpx")


def count_proxies(cache_dir: str):
    pdir = os.path.join(cache_dir, "proxies")
    out = []
    if not os.path.isdir(pdir):
        return out
    for dp, _, fns in os.walk(pdir):
        for fn in fns:
            if fn.endswith(".okpx") and not fn.startswith("."):
                out.append(os.path.join(dp, fn))
    return out


def wait_for(pred, timeout=10.0, step=0.05):
    end = time.monotonic() + timeout
    while time.monotonic() < end:
        if pred():
            return True
        time.sleep(step)
    return pred()


def main():
    # Build mkdng and generate 8 synthetic 4200x2800 DNGs (preview_scale=2 -> writes .okpx proxies).
    mkdng = os.path.join(WORK, "mkdng")
    subprocess.check_call(["cc", "-std=c11", "-O2", "-Icore/tests", "-o", mkdng, "native/tests/mkdng.c"])
    w, h = 4200, 2800
    dngs = []
    gdir = os.path.join(WORK, "gen")
    os.makedirs(gdir)
    for i in range(1, 9):
        p = os.path.join(gdir, f"R{i:04d}.DNG")
        subprocess.check_call([mkdng, str(w), str(h), str(i + 20), p])
        with open(p, "rb") as f:
            data = f.read()
        dngs.append({"id": i, "name": f"R{i:04d}.DNG", "data": data, "sha": sha256_bytes(data), "size": len(data)})

    tpl = os.path.join(WORK, "tpl")
    subprocess.check_call([BIN, "init", "--root", tpl], stdout=subprocess.DEVNULL)
    with open(os.path.join(tpl, "OKPHOTOS-NATIVE-v1")) as f:
        lib_id = [l.split()[1] for l in f if l.startswith("library_id ")][0]

    fx = OKDiskFixture(lib_id)
    fx.put_marker("W1", "working")
    for d in dngs:
        fx.put_file("W1", f"Trip/{d['name']}", d["data"])
    fx.start()

    try:
        okd_uri = f"okdisk://127.0.0.1:{fx.port}/W1"
        t = os.path.join(WORK, "go")
        for sub in [
            "state/catalog", "state/inbox", "state/jobs", "state/snapshots",
            "cache/thumbs", "cache/previews", "cache/embedded", "cache/originals", "cache/proxies", "cache/tmp",
            "backup",
        ]:
            os.makedirs(os.path.join(t, sub), mode=0o700, exist_ok=True)
        os.chmod(t, 0o700)
        open(os.path.join(t, "state/lock"), "wb").close()
        os.chmod(os.path.join(t, "state/lock"), 0o600)
        os.makedirs(os.path.join(t, "backup/.okphotos"), mode=0o700, exist_ok=True)
        with open(os.path.join(t, "backup/.okphotos/root.json"), "w") as f:
            json.dump({"format": "okphotos-root", "version": 1, "library_id": lib_id, "role": "backup", "created_at": "2026-12-16T10:00:00Z"}, f)
        db_path = os.path.join(t, "state/catalog/okphotos.db")
        shutil.copy2(os.path.join(tpl, "state/catalog/okphotos.db"), db_path)
        os.chmod(db_path, 0o600)
        con = sqlite3.connect(db_path)
        con.execute("INSERT INTO settings(key, value) VALUES('root.working', ?), ('root.backup', ?)", (okd_uri, os.path.join(t, "backup")))
        con.execute("INSERT INTO folders(id, parent_id, name, name_fold, path, path_fold, created_at) VALUES(1, NULL, 'Trip', 'trip', 'Trip', 'trip', '2026-12-16T10:00:00Z')")
        for d in dngs:
            con.execute(
                "INSERT INTO assets(id, sha256, size, kind, folder_id, name, name_fold, captured_at, imported_at, width, height, orientation, want_path, tier, want_tier, stored_path, local_state, flag) "
                "VALUES(?, ?, ?, 'raw', 1, ?, ?, '', '2026-12-16T10:00:00Z', ?, ?, 1, ?, 'working', 'working', ?, 'none', 'none')",
                (d["id"], bytes.fromhex(d["sha"]), d["size"], d["name"], d["name"].lower(), w, h, f"Trip/{d['name']}", f"Trip/{d['name']}"),
            )
        con.commit()
        con.execute("PRAGMA wal_checkpoint(TRUNCATE)")
        con.close()

        def write_cfg(proxies_cap):
            cfg = {
                "version": 1,
                "roots": {"working": okd_uri, "picked": None, "backup": os.path.join(t, "backup"), "previews": None},
                "settings": {
                    "apply": {"policy": "manual", "at": "02:00", "idle_minutes": 15},
                    "auto_demote": False,
                    "verify": "hash",
                    "transfers_per_root": 2,
                    "watchdog_seconds": 30,
                    "cache": {
                        "originals_cap_bytes": 0,
                        "previews_cap_bytes": 1000000000,
                        "embedded_cap_bytes": 0,
                        "proxies_cap_bytes": proxies_cap,
                        "inbox_min_free_bytes": 20000000000,
                    },
                    "backup": {"schedule": {"mode": "daily", "at": "03:00", "interval_minutes": None, "after_apply": False}, "retention": {"daily": 7, "weekly": 4, "monthly": 12}},
                    "deep_verify": {"mode": "off", "at": "01:00", "slice_minutes": 60},
                },
            }
            cfg_p = os.path.join(t, "state/config.json")
            with open(cfg_p, "w") as f:
                json.dump(cfg, f)
            os.chmod(cfg_p, 0o600)

        state_dir = os.path.join(t, "state")
        cache_dir = os.path.join(t, "cache")
        write_cfg(1000000000)

        # ---- Phase 1: Cold open, non-blocking prefetch, hot prefetched opens, edit correctness ----
        fx.rtt_s = 0.04
        fx.mbps = 80.0
        log1 = os.path.join(WORK, "d1")
        proc, port, of, ef = start_daemon(["--state", state_dir, "--cache", cache_dir, "--okdisk", okd_uri], log1)
        try:
            # Validation checks on /api/develop/prefetch
            for desc, payload in [
                ("empty", {"asset_ids": []}),
                ("too many (4)", {"asset_ids": [1, 2, 3, 4]}),
                ("duplicate", {"asset_ids": [1, 1]}),
                ("zero", {"asset_ids": [0]}),
            ]:
                st, _, raw, _ = req(port, "POST", "/api/develop/prefetch", payload)
                check(f"prefetch invalid ({desc}) -> 400", st == 400 and json.loads(raw).get("param") == "asset_ids", f"{st} {raw}")

            # 1a. Cold open of A1 over OKDisk (must not do redundant marker read on file GET)
            fx.reset_stats()
            st, doc1, _, _ = open_ready(port, 1)
            s1 = fx.stats()
            check("cold open A1 ok", st == 200 and doc1["base"]["state"] == "ready" and doc1["base"]["scale"] == 2, str(doc1))
            check("cold open A1: 0 redundant OKDisk marker reads", s1["marker_reads"] == 0, str(s1))
            check("cold open A1: 1 OKDisk file GET", s1["file_rels"] == ["Trip/R0001.DNG"], str(s1))
            rst, rh, rraw, _ = render_fit(port, doc1["session"], 1)
            check("cold render A1 ok", rst == 200 and rh.get("x-okphotos-scale") == "2" and len(rraw) == 320 * 211 * 4, f"{rst} {len(rraw)}")

            # 1b. Non-blocking prefetch [2, 3]
            fx.reset_stats()
            pst, ph, praw, pms = req(port, "POST", "/api/develop/prefetch", {"asset_ids": [2, 3]})
            check("prefetch returns 204 empty non-blocking", pst == 204 and len(praw) == 0 and "content-type" not in ph and pms < 100.0,
                  f"st={pst} ms={pms:.1f} hdrs={ph}")
            ok_warm = wait_for(lambda: set(fx.stats()["completed_rels"]) >= {"Trip/R0002.DNG", "Trip/R0003.DNG"}, timeout=8.0)
            check("background prefetch fetched A2 and A3", ok_warm, str(fx.stats()))
            time.sleep(0.8)  # allow scale-2 base build to complete (incl. sanitizer runs)

            # Unused prefetched assets MUST NOT have .okpx proxies written (API.md 6.2), while selected A1 DOES.
            check("selected A1 wrote .okpx proxy", wait_for(lambda: os.path.isfile(proxy_path(cache_dir, dngs[0]["sha"])), timeout=5.0))
            check("unselected prefetched A2 has no .okpx proxy", not os.path.exists(proxy_path(cache_dir, dngs[1]["sha"])))
            check("unselected prefetched A3 has no .okpx proxy", not os.path.exists(proxy_path(cache_dir, dngs[2]["sha"])))

            # 1c. Edit prefetched A2 BEFORE opening -> cache correctness (new edit must take effect!)
            est, _, eraw, _ = req(port, "PUT", "/api/assets/2/edit", {"params": {"v": 1, "exposure": 2.0}})
            check("edit prefetched A2 succeeds", est == 200 and json.loads(eraw)["edit_rev"] == 1, f"{est} {eraw}")

            # 1d. Click prefetched A2 -> instant hot hit, 0 OKDisk requests, reflects exposure=2.0!
            req(port, "POST", "/api/develop/close", {"session": doc1["session"]})
            fx.reset_stats()
            st, doc2, calls2, ms2 = open_ready(port, 2)
            s2 = fx.stats()
            check("prefetched A2 opens ready in 1 call", st == 200 and calls2 == 1 and doc2["base"]["state"] == "ready" and doc2["edit_rev"] == 1,
                  f"calls={calls2} ms={ms2:.1f} state={doc2.get('base')}")
            check("prefetched A2: 0 OKDisk calls on open", s2["file_rels"] == [] and s2["marker_reads"] == 0, str(s2))
            rst_hi, _, raw_hi, _ = render_fit(port, doc2["session"], 1)
            rst_lo, _, raw_lo, _ = render_fit(port, doc2["session"], 2, params={"v": 1, "exposure": -2.0})
            mean_hi = sum(raw_hi) / len(raw_hi)
            mean_lo = sum(raw_lo) / len(raw_lo)
            check("prefetched A2 renders fresh edit brighter than -2 EV", rst_hi == 200 and rst_lo == 200 and mean_hi > mean_lo + 20,
                  f"hi={mean_hi:.1f} lo={mean_lo:.1f}")
            # Superseded seq check still works
            sst, _, sraw, _ = render_fit(port, doc2["session"], 1)
            check("render older seq -> 409 superseded", sst == 409 and json.loads(sraw).get("error") == "superseded", f"{sst} {sraw}")

            # 1e. Click prefetched A3 -> instant hot hit, 0 OKDisk calls!
            req(port, "POST", "/api/develop/close", {"session": doc2["session"]})
            fx.reset_stats()
            st, doc3, calls3, _ = open_ready(port, 3)
            s3 = fx.stats()
            check("prefetched A3 opens ready in 1 call with 0 OKDisk calls",
                  st == 200 and calls3 == 1 and doc3["base"]["state"] == "ready" and s3["file_rels"] == [], str(s3))
            req(port, "POST", "/api/develop/close", {"session": doc3["session"]})

            # ---- Phase 2: Foreground joins in-flight prefetch download (no duplicate fetch!) ----
            fx.reset_stats()
            fx.slow_rels = {"Trip/R0004.DNG": 15.0}  # ~1.5s stream
            pst, _, _, _ = req(port, "POST", "/api/develop/prefetch", {"asset_ids": [4]})
            check("prefetch A4 queued", pst == 204)
            check("A4 download started", wait_for(lambda: "Trip/R0004.DNG" in fx.stats()["file_rels"], timeout=5.0))
            time.sleep(0.15)  # mid-download
            st, doc4, _, _ = open_ready(port, 4)
            s4 = fx.stats()
            check("open A4 mid-prefetch succeeds", st == 200 and doc4["base"]["state"] == "ready")
            check("open A4 shared in-flight prefetch (exactly 1 OKDisk GET, 0 aborts)",
                  s4["file_rels"] == ["Trip/R0004.DNG"] and "Trip/R0004.DNG" not in s4["aborted_rels"], str(s4))
            req(port, "POST", "/api/develop/close", {"session": doc4["session"]})

            # ---- Phase 3: Preemption & latest-navigation-wins cancellation ----
            fx.reset_stats()
            fx.slow_rels = {"Trip/R0005.DNG": 6.0, "Trip/R0006.DNG": 6.0, "Trip/R0007.DNG": 100.0}
            req(port, "POST", "/api/develop/prefetch", {"asset_ids": [5, 6]})
            check("prefetch A5 started", wait_for(lambda: "Trip/R0005.DNG" in fx.stats()["file_rels"], timeout=5.0))
            time.sleep(0.1)
            # Foreground clicks uncached A7 -> must abort A5 immediately and NOT block A7!
            st, doc7, _, ms7 = open_ready(port, 7)
            s7 = fx.stats()
            check("foreground open A7 preempted A5 and succeeded fast", st == 200 and doc7["base"]["state"] == "ready" and ms7 < 2000.0,
                  f"st={st} ms={ms7:.1f}")
            check("A5 speculative OKDisk download aborted on preemption", "Trip/R0005.DNG" in s7["aborted_rels"], str(s7))
            check("A6 was not fetched during A7 preemption", "Trip/R0006.DNG" not in s7["file_rels"], str(s7))
            # While A7 is open, replace prefetch queue with [8] (latest-wins prefetch)
            req(port, "POST", "/api/develop/close", {"session": doc7["session"]})
            fx.reset_stats()
            fx.slow_rels = {"Trip/R0005.DNG": 5.0, "Trip/R0008.DNG": 100.0}
            req(port, "POST", "/api/develop/prefetch", {"asset_ids": [5]})
            check("stale prefetch A5 started", wait_for(lambda: "Trip/R0005.DNG" in fx.stats()["file_rels"], timeout=5.0))
            time.sleep(0.1)
            req(port, "POST", "/api/develop/prefetch", {"asset_ids": [8]})
            check("latest prefetch [8] aborted stale A5", wait_for(lambda: "Trip/R0005.DNG" in fx.stats()["aborted_rels"], timeout=5.0), str(fx.stats()))
            check("latest prefetch [8] warmed A8", wait_for(lambda: "Trip/R0008.DNG" in fx.stats()["completed_rels"], timeout=5.0), str(fx.stats()))
            time.sleep(0.8)  # allow scale-2 base build to complete (incl. sanitizer runs)
            fx.reset_stats()
            st, doc8, calls8, _ = open_ready(port, 8)
            check("A8 opens ready with 0 OKDisk calls after latest prefetch",
                  st == 200 and calls8 == 1 and doc8["base"]["state"] == "ready" and fx.stats()["file_rels"] == [], str(fx.stats()))
            req(port, "POST", "/api/develop/close", {"session": doc8["session"]})

            # Rapid open -> close -> open: closing a fetching session aborts its OKDisk download
            fx.reset_stats()
            fx.slow_rels = {"Trip/R0005.DNG": 4.0, "Trip/R0006.DNG": 100.0}
            st5, _, doc5, _ = req(port, "POST", "/api/develop/open", {"id": 5})
            d5 = json.loads(doc5)
            check("rapid open A5 returns fetching session", st5 == 200 and d5.get("session"), f"{st5} {doc5[:200]}")
            check("rapid open A5 started OKDisk download", wait_for(lambda: "Trip/R0005.DNG" in fx.stats()["file_rels"], timeout=5.0))
            req(port, "POST", "/api/develop/close", {"session": d5["session"]})
            check("closing fetching session A5 aborted OKDisk download",
                  wait_for(lambda: "Trip/R0005.DNG" in fx.stats()["aborted_rels"], timeout=5.0), str(fx.stats()))
            st6r, doc6r, _, _ = open_ready(port, 6)
            check("rapid nav landed cleanly on A6", st6r == 200 and doc6r["base"]["state"] == "ready")

            # Slider renders during prefetch do not stall or interfere, and prefetch finishes after quiet
            fx.reset_stats()
            fx.slow_rels = {}
            req(port, "POST", "/api/develop/prefetch", {"asset_ids": [5]})
            render_ok_all = True
            max_render_ms = 0.0
            for seq_i in range(1, 6):
                rst_s, _, _, rms = render_fit(port, doc6r["session"], seq_i, params={"v": 1, "exposure": -1.0 + 0.4 * seq_i})
                if rst_s != 200:
                    render_ok_all = False
                if rms > max_render_ms:
                    max_render_ms = rms
            check("interactive slider renders during prefetch all succeed fast", render_ok_all and max_render_ms < 500.0,
                  f"ok={render_ok_all} max_ms={max_render_ms:.1f}")
            check("prefetch resumes after slider quiet and warms A5",
                  wait_for(lambda: "Trip/R0005.DNG" in fx.stats()["file_rels"], timeout=6.0), str(fx.stats()))
            req(port, "POST", "/api/develop/close", {"session": doc6r["session"]})

            # Wait for A1's proxy to be present on disk before restart
            check("A1 proxy exists before restart", wait_for(lambda: os.path.isfile(proxy_path(cache_dir, dngs[0]["sha"])), timeout=5.0))
        finally:
            stop_daemon(proc, of, ef, log1)

        # ---- Phase 4: Offline Develop via .okpx proxy + on-demand original when online again ----
        fx.slow_rels = {}
        fx.rtt_s = 0.01
        fx.mbps = 0.0
        fx.drop_marker("W1")  # working OKDisk root is now OFFLINE
        log2 = os.path.join(WORK, "d2")
        proc, port, of, ef = start_daemon(["--state", state_dir, "--cache", cache_dir, "--okdisk", okd_uri], log2)
        try:
            fx.reset_stats()
            # A1 has a .okpx proxy -> opens ready while offline with full_res:false and 0 file GETs!
            st, doc1, calls1, ms1 = open_ready(port, 1)
            s_off = fx.stats()
            check("offline open A1 from proxy -> ready, full_res=false in 1 call",
                  st == 200 and calls1 == 1 and doc1["base"]["state"] == "ready" and doc1["capabilities"]["full_res"] is False,
                  f"st={st} calls={calls1} ms={ms1:.1f} doc={doc1}")
            check("offline open A1 from proxy: 0 OKDisk file GETs", s_off["file_rels"] == [], str(s_off))

            # Fit render, edit, histogram, wb-pick all work from proxy while offline
            rst, rh, _, _ = render_fit(port, doc1["session"], 1, params={"v": 1, "exposure": 1.0})
            check("offline fit render from proxy -> 200 scale=2", rst == 200 and rh.get("x-okphotos-scale") == "2", f"{rst} {rh}")
            hst, _, hraw, _ = req(port, "POST", "/api/develop/histogram", {"session": doc1["session"], "seq": 1, "params": {"v": 1, "exposure": 1.0}})
            check("offline histogram from proxy -> 200", hst == 200 and json.loads(hraw)["pixels"] > 0, f"{hst}")
            wst, _, _, _ = req(port, "POST", "/api/develop/wb-pick", {"session": doc1["session"], "params": {"v": 1}, "x": 0.5, "y": 0.5})
            check("offline wb-pick from proxy -> 200", wst == 200, f"{wst}")

            # 1:1 zoom while offline -> 503 root_offline
            zst, _, zraw, _ = render_1to1(port, doc1["session"], 2)
            check("offline 1:1 render -> 503 root_offline", zst == 503 and json.loads(zraw).get("error") == "root_offline" and json.loads(zraw).get("root") == "working",
                  f"{zst} {zraw}")

            # Unproxied A6 while offline -> 503 root_offline
            st6, doc6, _, _ = open_ready(port, 6)
            check("offline open unproxied A6 -> 503 root_offline", st6 == 503 and doc6.get("error") == "root_offline", f"{st6} {doc6}")

            # Bring OKDisk working root back online -> 1:1 render fetches original on demand!
            fx.put_marker("W1", "working")
            fx.reset_stats()
            zst2, zh2, _, _ = render_1to1(port, doc1["session"], 3)
            check("online 1:1 render on proxy session -> 200 scale=1", zst2 == 200 and zh2.get("x-okphotos-scale") == "1", f"{zst2} {zh2}")
            check("online 1:1 fetched A1 original once", fx.stats()["file_rels"] == ["Trip/R0001.DNG"], str(fx.stats()))
            req(port, "POST", "/api/develop/close", {"session": doc1["session"]})
        finally:
            stop_daemon(proc, of, ef, log2)

        # ---- Phase 4b: Online proxy open emits develop SSE event with full_res:true ----
        log2b = os.path.join(WORK, "d2b")
        proc, port, of, ef = start_daemon(["--state", state_dir, "--cache", cache_dir, "--okdisk", okd_uri], log2b)
        try:
            ev_lines = []
            ev_stop = threading.Event()
            def read_sse():
                try:
                    c = http.client.HTTPConnection("127.0.0.1", port, timeout=5.0)
                    c.request("GET", "/api/events")
                    r = c.getresponse()
                    while not ev_stop.is_set():
                        line = r.fp.readline()
                        if not line:
                            break
                        ev_lines.append(line.decode(errors="ignore"))
                    c.close()
                except Exception:
                    pass
            ev_t = threading.Thread(target=read_sse, daemon=True)
            ev_t.start()
            time.sleep(0.2)
            fx.reset_stats()
            st, doc1, calls1, _ = open_ready(port, 1)
            check("online reopen A1 from proxy -> ready in 1 call, 0 file GETs",
                  st == 200 and calls1 == 1 and doc1["base"]["state"] == "ready" and fx.stats()["file_rels"] == [], str(fx.stats()))
            sid1 = doc1["session"]
            got_full_ev = wait_for(
                lambda: any(sid1 in l and '"full_res":true' in l for l in list(ev_lines)),
                timeout=5.0,
            )
            check("online proxy reopen background probe publishes develop event with full_res:true", got_full_ev, "".join(ev_lines[-10:]))
            ev_stop.set()
            req(port, "POST", "/api/develop/close", {"session": sid1})
        finally:
            stop_daemon(proc, of, ef, log2b)

        # ---- Phase 5: Corrupt .okpx proxy self-heals & falls back to original ----
        p1 = proxy_path(cache_dir, dngs[0]["sha"])
        with open(p1, "r+b") as f:
            f.seek(0)
            f.write(b"CORRUPT_PROXY_BYTES")
        log3 = os.path.join(WORK, "d3")
        proc, port, of, ef = start_daemon(["--state", state_dir, "--cache", cache_dir, "--okdisk", okd_uri], log3)
        try:
            fx.reset_stats()
            st, doc1, _, _ = open_ready(port, 1)
            check("corrupt proxy falls back to original and opens ready",
                  st == 200 and doc1["base"]["state"] == "ready" and fx.stats()["file_rels"] == ["Trip/R0001.DNG"], str(fx.stats()))
            # Wait for background proxy writer to rewrite a valid proxy (starts with 0x89 OKPX)
            def valid_okpx():
                if not os.path.isfile(p1):
                    return False
                with open(p1, "rb") as f:
                    return f.read(5) == b"\x89OKPX"
            check("corrupt proxy rewritten validly in background", wait_for(valid_okpx, timeout=5.0))
            req(port, "POST", "/api/develop/close", {"session": doc1["session"]})
        finally:
            stop_daemon(proc, of, ef, log3)

        # ---- Phase 6: proxies_cap_bytes=0 writes nothing; tight cap evicts LRU proxy ----
        shutil.rmtree(os.path.join(cache_dir, "proxies"), ignore_errors=True)
        os.makedirs(os.path.join(cache_dir, "proxies"), mode=0o700)
        write_cfg(0)
        log4 = os.path.join(WORK, "d4")
        proc, port, of, ef = start_daemon(["--state", state_dir, "--cache", cache_dir, "--okdisk", okd_uri], log4)
        try:
            st, doc1, _, _ = open_ready(port, 1)
            check("open with proxies_cap=0 ok", st == 200 and doc1["base"]["state"] == "ready")
            req(port, "POST", "/api/develop/close", {"session": doc1["session"]})
            time.sleep(0.5)
            check("proxies_cap=0 writes zero .okpx files", len(count_proxies(cache_dir)) == 0, str(count_proxies(cache_dir)))
        finally:
            stop_daemon(proc, of, ef, log4)

        # Tight cap: ~45 MiB holds 1 proxy (2100*1400*12 = ~35.3 MiB), evicts older when 2nd is written
        write_cfg(45 * 1024 * 1024)
        log5 = os.path.join(WORK, "d5")
        proc, port, of, ef = start_daemon(["--state", state_dir, "--cache", cache_dir, "--okdisk", okd_uri], log5)
        try:
            st, d1, _, _ = open_ready(port, 1)
            req(port, "POST", "/api/develop/close", {"session": d1["session"]})
            check("tight cap: proxy 1 written", wait_for(lambda: os.path.isfile(proxy_path(cache_dir, dngs[0]["sha"])), timeout=5.0))
            time.sleep(1.1)  # distinct mtime second for LRU ordering
            st, d2, _, _ = open_ready(port, 2)
            req(port, "POST", "/api/develop/close", {"session": d2["session"]})
            check("tight cap: proxy 2 written and LRU evicted proxy 1",
                  wait_for(lambda: os.path.isfile(proxy_path(cache_dir, dngs[1]["sha"])) and len(count_proxies(cache_dir)) == 1, timeout=5.0),
                  str(count_proxies(cache_dir)))
            tot_bytes = sum(os.path.getsize(p) for p in count_proxies(cache_dir))
            check("tight cap: CACHE/proxies <= cap", tot_bytes <= 45 * 1024 * 1024, f"bytes={tot_bytes}")
        finally:
            stop_daemon(proc, of, ef, log5)

    finally:
        fx.stop()

    print(f"develop_prefetch_proxy.sh: {PASS} passed, {FAIL} failed")
    sys.exit(0 if FAIL == 0 else 1)


if __name__ == "__main__":
    main()
PYEOF

python3 -I "$S/run.py" "$BIN" "$S"
