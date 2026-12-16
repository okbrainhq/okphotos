#!/usr/bin/env python3
"""Wire compatibility runner: the Go okphotosd (reference) against the native C okphotos-native.

Run by run.sh with python3 -I (stdlib only). Every request of cases.py is sent to both daemons,
each serving its own fresh tree on its own numeric 127.0.0.1 port. Raw responses are recorded
first; the comparison runs after the whole sequence, once the evidence for every normalisation
class is known (see README.md "Normalisation"). Output: a compact JSON gap report.
"""
import argparse
import hashlib
import http.client
import importlib.util
import json
import os
import re
import socket
import sys
import threading
import time

METHODS = ("GET", "POST", "PUT", "DELETE", "PATCH")

# --------------------------------------------------------------------------------------------
# Routes: every explicit route of the Go reference, parsed from its source.


def parse_routes(src):
    """Every method+pattern the Go daemon routes, with where it was declared.

    - internal/server/routes.go `planned`: the endpoint index (501 until registered);
    - every srv.Handle/s.Handle("M", "/p", ...) call and every {"M", "/p", handler} route table
      (libraryapi, storageapi, develop) outside _test.go files: the registered handlers;
    - serveStatic: GET / and GET /static/{file} (server.go answers them before the router).
    HEAD is answered by the GET route (router.go) and is not a separate route."""
    routes = {}

    def add(m, p, how, f):
        r = routes.setdefault((m, p), {"method": m, "pattern": p, "declared": set(), "files": set()})
        r["declared"].add(how)
        r["files"].add(os.path.relpath(f, src))

    planned_re = re.compile(r'\{\s*"(%s)",\s*"(/[^"]*)",\s*"([A-Za-z0-9-]+)",\s*(true|false)\s*\}' % "|".join(METHODS))
    handle_re = re.compile(r'\.Handle\(\s*"(%s)",\s*"(/[^"]*)"' % "|".join(METHODS))
    table_re = re.compile(r'\{\s*"(%s)",\s*"(/[^"]*)",\s*[A-Za-z_][A-Za-z0-9_.]*(?:\([^()]*\))?\s*\}' % "|".join(METHODS))
    owners = {}
    for top in ("internal", "cmd"):
        for d, dirs, files in os.walk(os.path.join(src, top)):
            dirs[:] = [x for x in dirs if x not in ("static", "testdata")]
            for fn in files:
                if not fn.endswith(".go") or fn.endswith("_test.go"):
                    continue
                f = os.path.join(d, fn)
                text = open(f, encoding="utf-8").read()
                # comments are not routes ("//	s.Handle(...)" examples in doc comments)
                code = "\n".join(l for l in text.split("\n") if not l.lstrip().startswith("//"))
                for m in planned_re.finditer(code):
                    add(m.group(1), m.group(2), "planned", f)
                    owners[(m.group(1), m.group(2))] = (m.group(3), m.group(4) == "true")
                for m in handle_re.finditer(code):
                    add(m.group(1), m.group(2), "handle", f)
                for m in table_re.finditer(code):
                    add(m.group(1), m.group(2), "table", f)
    static = os.path.join(src, "internal/server/static.go")
    if os.path.exists(static) and "func (s *Server) serveStatic" in open(static, encoding="utf-8").read():
        add("GET", "/", "static", static)
        add("GET", "/static/{file...}", "static", static)
    out = []
    for (m, p), r in sorted(routes.items(), key=lambda kv: (kv[0][1], kv[0][0])):
        owner, needs = owners.get((m, p), (None, None))
        registered = bool(r["declared"] & {"handle", "table", "static"})
        out.append({"method": m, "pattern": p, "owner": owner, "needs_library": needs,
                    "registered": registered, "declared": sorted(r["declared"]), "files": sorted(r["files"])})
    return out


def route_of(routes, method, path):
    """The route Go's router.find would pick (literal segments win, also across methods)."""
    path = path.split("?", 1)[0]
    if method == "HEAD":
        method = "GET"
    if method == "GET" and (path == "/" or path == "/index.html"):
        return "GET /"
    if method == "GET" and path.startswith("/static/"):
        return "GET /static/{file...}"
    parts = path.split("/")
    best, best_lit, best_any, known = None, -1, -1, False
    for r in routes:
        if r["pattern"].startswith("/static/") or r["pattern"] == "/":
            continue
        rp = r["pattern"].split("/")
        if len(rp) != len(parts):
            continue
        ok, params = True, 0
        for want, got in zip(rp, parts):
            if want.startswith("{") and want.endswith("}"):
                if got == "":
                    ok = False
                    break
                params += 1
            elif want != got:
                ok = False
                break
        if not ok:
            continue
        known = True
        lit = len(rp) - params
        best_any = max(best_any, lit)
        if r["method"] == method and lit > best_lit:
            best, best_lit = r, lit
    if best is not None and best_lit >= best_any:
        return best["method"] + " " + best["pattern"]
    return "(unknown path)" if not known else "(405 on known path)"


# --------------------------------------------------------------------------------------------
# HTTP on numeric loopback only.


class Side:
    def __init__(self, name, url, pid, tree):
        m = re.fullmatch(r"http://127\.0\.0\.1:(\d+)/?", url.strip())
        if not m:
            raise SystemExit("wire: %s URL %r is not http://127.0.0.1:PORT/" % (name, url))
        self.name, self.port, self.pid = name, int(m.group(1)), int(pid)
        self.tree = os.path.realpath(tree)
        self.vars = {"T": self.tree}
        self.records = []
        self.library_id = None
        self.started_at = None
        self.sse = {}
        self.derived = {}    # class -> {case id: [values]} (derived:<class> normalisation)

    def request(self, method, path, headers=None, body=None, timeout=120, host=None):
        hdr = {"Host": host if host is not None else "127.0.0.1:%d" % self.port}
        if method not in ("GET", "HEAD"):
            hdr["X-OKPhotos"] = "1"
        if body is not None:
            if not isinstance(body, (bytes, bytearray)):
                body = json.dumps(body, separators=(",", ":"), ensure_ascii=False).encode()
            hdr["Content-Type"] = "application/json"
        for k, v in (headers or {}).items():
            if v is None:
                hdr.pop(k, None)
            else:
                hdr[k] = v
        c = http.client.HTTPConnection("127.0.0.1", self.port, timeout=timeout)
        t0 = time.monotonic()
        try:
            c.putrequest(method, path, skip_host=True, skip_accept_encoding=True)
            for k, v in hdr.items():
                c.putheader(k, v)
            if body is not None:
                c.putheader("Content-Length", str(len(body)))
            elif method in ("POST", "PUT", "DELETE", "PATCH"):
                c.putheader("Content-Length", "0")
            try:
                c.endheaders(body)
            except (BrokenPipeError, ConnectionResetError) as e:
                # The server answered (and closed) before the body was sent: read that answer.
                sent_error = "%s while sending" % type(e).__name__
            else:
                sent_error = None
            r = c.getresponse()
            data = r.read() if method != "HEAD" else b""
            res = {"status": r.status, "headers": [(k, v) for k, v in r.getheaders()], "body": data}
            if sent_error:
                res["early_answer"] = sent_error
        except (OSError, http.client.HTTPException) as e:
            res = {"status": 0, "headers": [], "body": b"", "transport_error": "%s: %s" % (type(e).__name__, e)}
        finally:
            c.close()
        res["ms"] = round((time.monotonic() - t0) * 1000, 1)
        return res

    def raw_request(self, data, timeout=10):
        """Bytes as is (for framing cases a client library refuses to send)."""
        s = socket.create_connection(("127.0.0.1", self.port), timeout=timeout)
        out = b""
        try:
            s.sendall(data)
            while True:
                b = s.recv(65536)
                if not b:
                    break
                out += b
        except OSError:
            pass
        finally:
            s.close()
        head, _, body = out.partition(b"\r\n\r\n")
        lines = head.decode("latin-1").split("\r\n")
        m = re.match(r"HTTP/1\.[01] (\d{3})", lines[0] if lines else "")
        hdrs = [tuple(x.split(":", 1)) for x in lines[1:] if ":" in x]
        return {"status": int(m.group(1)) if m else 0, "headers": [(k, v.strip()) for k, v in hdrs], "body": body}


class SSE(threading.Thread):
    """GET /api/events, frames collected until stop()."""

    def __init__(self, side, path="/api/events"):
        super().__init__(daemon=True)
        self.side, self.path = side, path
        self.frames, self.status, self.headers, self.error = [], 0, [], None
        self.ready = threading.Event()
        self.sock = None

    def run(self):
        try:
            s = socket.create_connection(("127.0.0.1", self.side.port), timeout=60)
            self.sock = s
            s.sendall(("GET %s HTTP/1.1\r\nHost: 127.0.0.1:%d\r\nAccept: text/event-stream\r\n\r\n"
                       % (self.path, self.side.port)).encode())
            buf = b""
            while b"\r\n\r\n" not in buf:
                b = s.recv(65536)
                if not b:
                    raise OSError("closed before headers")
                buf += b
            head, _, buf = buf.partition(b"\r\n\r\n")
            lines = head.decode("latin-1").split("\r\n")
            self.status = int(lines[0].split()[1])
            self.headers = [(k, v.strip()) for k, v in (x.split(":", 1) for x in lines[1:] if ":" in x)]
            chunked = any(k.lower() == "transfer-encoding" and "chunked" in v.lower() for k, v in self.headers)
            self.ready.set()
            raw, text = buf, b""
            while True:
                if chunked:
                    while True:
                        i = raw.find(b"\r\n")
                        if i < 0:
                            break
                        n = int(raw[:i].split(b";")[0] or b"0", 16)
                        if len(raw) < i + 2 + n + 2:
                            break
                        text += raw[i + 2:i + 2 + n]
                        raw = raw[i + 2 + n + 2:]
                        if n == 0:
                            return
                else:
                    text, raw = text + raw, b""
                while b"\n\n" in text:
                    f, _, text = text.partition(b"\n\n")
                    self.frames.append(f.decode("utf-8", "replace"))
                b = s.recv(65536)
                if not b:
                    return
                raw += b
        except OSError as e:
            if not self.ready.is_set() or self.sock is not None:
                self.error = "%s: %s" % (type(e).__name__, e)
        finally:
            self.ready.set()

    def stop(self):
        s, self.sock = self.sock, None
        if s:
            try:
                s.shutdown(socket.SHUT_RDWR)
            except OSError:
                pass
            s.close()
        self.join(5)


def parse_frame(f):
    ev = {"event": None, "data": [], "id": None, "comment": False}
    for line in f.split("\n"):
        if line.startswith(":"):
            ev["comment"] = True
            continue
        k, _, v = line.partition(":")
        v = v[1:] if v.startswith(" ") else v
        if k == "event":
            ev["event"] = v
        elif k == "data":
            ev["data"].append(v)
        elif k == "id":
            ev["id"] = v
    d = "\n".join(ev["data"])
    try:
        ev["json"] = json.loads(d) if d else None
    except ValueError:
        ev["json"] = None
    ev["data"] = d
    return ev


# --------------------------------------------------------------------------------------------
# Running the cases (both sides, raw responses kept).


def jget(obj, path):
    if ".*." in path or path.endswith(".*"):
        head, _, rest = path.partition(".*")
        items = jget(obj, head)
        if not isinstance(items, list):
            return []
        return [jget(x, rest[1:]) if rest else x for x in items]
    cur = obj
    for p in path.split("."):
        if cur is None:
            return None
        if isinstance(cur, list):
            try:
                cur = cur[int(p)]
            except (ValueError, IndexError):
                return None
        elif isinstance(cur, dict):
            cur = cur.get(p)
        else:
            return None
    return cur


def subst(v, side):
    """{name} in strings from the side's variables; a string "$name" is the captured value as is."""
    if isinstance(v, str):
        if v.startswith("$") and v[1:] in side.vars:
            return side.vars[v[1:]]
        return re.sub(r"\{([A-Za-z_][A-Za-z0-9_]*)\}", lambda m: str(side.vars.get(m.group(1), m.group(0))), v)
    if isinstance(v, list):
        return [subst(x, side) for x in v]
    if isinstance(v, dict):
        return {k: subst(x, side) for k, x in v.items()}
    return v


def body_json(res):
    ct = dict((k.lower(), v) for k, v in res["headers"]).get("content-type", "")
    if "json" not in ct:
        return None
    try:
        return json.loads(res["body"])
    except ValueError:
        return None


def wait_job(side, job_id, limit=180):
    t0 = time.monotonic()
    last = None
    while time.monotonic() - t0 < limit:
        r = side.request("GET", "/api/jobs/" + job_id)
        last = body_json(r)
        st = jget(last, "job.state")
        if r["status"] != 200 or st in ("done", "failed", "cancelled"):
            return st, last
        time.sleep(0.05)
    return "timeout", last


def wait_idle(side, limit=120):
    """True once no job is queued or running (GET /api/jobs), else the active jobs."""
    t0, active = time.monotonic(), None
    while time.monotonic() - t0 < limit:
        js = body_json(side.request("GET", "/api/jobs?limit=200")) or {}
        active = [(j.get("id"), j.get("kind"), j.get("state")) for j in js.get("jobs") or []
                  if j.get("state") in ("queued", "running")]
        if not active:
            return True
        time.sleep(0.05)
    return active


def run_case(case, side):
    if "skip_if" in case and case["skip_if"](side):
        return {"skipped": True}
    m = case["m"]
    path = subst(case["p"], side)
    body = case.get("body")
    if callable(body):
        body = body(side)
    elif body is not None and not isinstance(body, (bytes, bytearray)):
        body = subst(body, side)
    if case.get("raw"):
        res = side.raw_request(subst(case["raw"], side).replace("{PORT}", str(side.port)).encode())
    else:
        hdr = dict(case.get("h") or {})
        for k, v in list(hdr.items()):
            if isinstance(v, str):
                hdr[k] = v.replace("{PORT}", str(side.port))
        host = case.get("host")
        if host is not None:
            host = host.replace("{PORT}", str(side.port))
        res = side.request(m, path, headers=hdr, body=body, host=host)
    res["path"] = path
    js = body_json(res)
    for name, p in (case.get("cap") or {}).items():
        v = jget(js, p)
        if v is not None:
            side.vars[name] = v
    if case.get("wait") and res["status"] == 202 and jget(js, "job_id"):
        st, job = wait_job(side, js["job_id"])
        res["job"] = {"state": st, "body": job}
        for name, p in (case.get("cap_job") or {}).items():
            v = jget(job, p)
            if v is not None:
                side.vars[name] = v
    if case.get("after"):
        case["after"](side, res)
    return res


# --------------------------------------------------------------------------------------------
# Normalisation (README.md): applied only for classes with recorded evidence.

TIME_RE = re.compile(r"\d{4}-\d\d-\d\dT\d\d:\d\d:\d\d(?:\.\d+)?(?:Z|[+-]\d\d:\d\d)")
HTTP_DATE_RE = re.compile(r"[A-Z][a-z]{2}, \d\d [A-Z][a-z]{2} \d{4} \d\d:\d\d:\d\d GMT")
# Allocated identifiers. Each class is normalised (renamed by order of first appearance, per
# side) only when the run showed that repeating the same request on the same daemon gives a new
# value (evidence "repeat"), never by assumption.
TOKENS = {
    "job": re.compile(r"\bj_\d{5,}\b"),
    "session": re.compile(r"\bs_[0-9a-f]{4,}\b"),
    "scan": re.compile(r"\bsc_\d{4,}\b"),
    "import": re.compile(r"\bi_\d{5,}\b"),
    "plan": re.compile(r"\bp_[0-9a-f]{16}\b"),
    "repair_plan": re.compile(r"\br_\d{8}T\d{6}Z_\d+\b"),
    "rebuild": re.compile(r"\brb_\d{8}T\d{6}(?:\.\d+)?Z\b"),
}


class Evidence:
    def __init__(self):
        self.classes = {}    # class -> {"demonstrated": bool, "how": text}
        self.notes = []
        self.per_side = {}   # token class -> {side: how}, demonstrated once both sides showed it

    def note(self, cls, how):
        c = self.classes.setdefault(cls, {"demonstrated": False, "how": []})
        c["demonstrated"] = True
        if how not in c["how"] and len(c["how"]) < 3:
            c["how"].append(how)

    def repeat(self, side, req, first, again):
        """An evidence case repeats an earlier request with nothing changed in between that the
        token depends on: a class is shown nondeterministic on a side when its value changed."""
        for cls, rx in TOKENS.items():
            a, b = rx.findall(first), rx.findall(again)
            if a and b and a[0] != b[0]:
                k = self.per_side.setdefault(cls, {})
                k[side] = "%s: %s gave %s, repeated gave %s" % (side, req, a[0], b[0])
                if len(k) == 2:
                    self.note("token:" + cls, k["go"])
                    self.note("token:" + cls, k["c"])

    def ok(self, cls):
        return self.classes.get(cls, {}).get("demonstrated", False)


class Norm:
    """Per-side substitutions (instance values, demonstrated token classes, clock values)."""

    def __init__(self, side, ev):
        self.side, self.ev, self.names, self.counts = side, ev, {}, {}

    def token(self, cls, v):
        key = (cls, v)
        if key not in self.names:
            n = sum(1 for k in self.names if k[0] == cls) + 1
            self.names[key] = "<%s#%d>" % (cls, n)
        self.counts[cls] = self.counts.get(cls, 0) + 1
        return self.names[key]

    def text(self, s):
        sd = self.side
        if self.ev.ok("instance:tree") and sd.tree in s:
            s = s.replace(sd.tree, "<TREE>")
            self.counts["tree"] = self.counts.get("tree", 0) + 1
        if self.ev.ok("instance:port") and re.search(r"(?:127\.0\.0\.1|localhost):%d\b" % sd.port, s):
            s = re.sub(r"((?:127\.0\.0\.1|localhost):)%d\b" % sd.port, r"\1<PORT>", s)
            self.counts["port"] = self.counts.get("port", 0) + 1
        if self.ev.ok("instance:library_id") and sd.library_id and sd.library_id in s:
            s = s.replace(sd.library_id, "<LIBRARY_ID>")
            self.counts["library_id"] = self.counts.get("library_id", 0) + 1
        for cls, per_case in sd.derived.items():
            if self.ev.ok("derived:" + cls):
                for vals in per_case.values():
                    for v in vals:
                        if isinstance(v, str) and v in s:
                            s = s.replace(v, self.token(cls, v))
        for cls, rx in TOKENS.items():
            if self.ev.ok("token:" + cls):
                s = rx.sub(lambda m, c=cls: self.token(c, m.group(0)), s)
        if self.ev.ok("clock"):
            def tm(m):
                self.counts["time"] = self.counts.get("time", 0) + 1
                frac = re.search(r"\.(\d+)", m.group(0))
                return "<TIME%s%s>" % ("." + str(len(frac.group(1))) if frac else "", m.group(0)[-1] if m.group(0)[-1] == "Z" else "+zone")
            s = TIME_RE.sub(tm, s)
        return s

    def json(self, v, key=None):
        sd = self.side
        if isinstance(v, dict):
            return {k: self.json(x, k) for k, x in v.items()}
        if isinstance(v, list):
            return [self.json(x, key) for x in v]
        if isinstance(v, str):
            return self.text(v)
        if isinstance(v, bool) or not isinstance(v, int):
            return v
        if key == "port" and v == sd.port and self.ev.ok("instance:port"):
            return "<PORT>"
        if key == "pid" and v == sd.pid and self.ev.ok("instance:pid"):
            return "<PID>"
        if key in DURATION_KEYS and self.ev.ok("derived:duration_ms"):
            self.counts["duration_ms"] = self.counts.get("duration_ms", 0) + 1
            return "<MS>"
        if key in FS_FREE_KEYS and self.ev.ok("fs_free"):
            self.counts["fs_free"] = self.counts.get("fs_free", 0) + 1
            return "<FREE_BYTES>"
        return v

    def raw(self, b):
        s = b.decode("utf-8", "surrogateescape")
        s = self.text(s)
        if self.ev.ok("instance:port"):
            s = re.sub(r'"port":%d\b' % self.side.port, '"port":"<PORT>"', s)
        if self.ev.ok("instance:pid"):
            s = re.sub(r'"pid":%d\b' % self.side.pid, '"pid":"<PID>"', s)
        if self.ev.ok("fs_free"):
            s = re.sub(r'"(%s)":\d+' % "|".join(FS_FREE_KEYS), r'"\1":"<FREE_BYTES>"', s)
        if self.ev.ok("derived:duration_ms"):
            s = re.sub(r'"(%s)":\d+' % "|".join(DURATION_KEYS), r'"\1":"<MS>"', s)
        return s.encode("utf-8", "surrogateescape")


FS_FREE_KEYS = ("free_bytes", "free_bytes_hint", "free", "available_bytes", "inbox_free")
DURATION_KEYS = ("ms",)


# --------------------------------------------------------------------------------------------
# Comparison.

HEADER_FRAMING = {"date", "content-length", "transfer-encoding"}


def shape(v):
    if isinstance(v, dict):
        return {k: shape(x) for k, x in v.items()}
    if isinstance(v, list):
        kinds = []
        for x in v:
            s = shape(x)
            if s not in kinds:
                kinds.append(s)
        return kinds
    if v is None:
        return "null"
    if isinstance(v, bool):
        return "bool"
    if isinstance(v, (int, float)):
        return "number"
    return "string"


def json_diffs(a, b, path="$", out=None, limit=12, keyorder=None):
    """Value differences, reference (Go) first."""
    out = [] if out is None else out
    if len(out) >= limit:
        return out
    if type(a) is not type(b) and not (isinstance(a, (int, float)) and isinstance(b, (int, float))
                                       and not isinstance(a, bool) and not isinstance(b, bool)):
        out.append({"at": path, "go": clip(a), "c": clip(b), "kind": "type"})
    elif isinstance(a, dict):
        for k in a:
            if k not in b:
                out.append({"at": path + "." + k, "kind": "missing_in_c", "go": clip(a[k])})
        for k in b:
            if k not in a:
                out.append({"at": path + "." + k, "kind": "extra_in_c", "c": clip(b[k])})
        for k in a:
            if k in b:
                json_diffs(a[k], b[k], path + "." + k, out, limit, keyorder)
        if list(a) != list(b) and set(a) == set(b) and keyorder is not None:
            keyorder.append({"at": path, "go": list(a), "c": list(b)})
    elif isinstance(a, list):
        if len(a) != len(b):
            out.append({"at": path, "kind": "length", "go": len(a), "c": len(b)})
        for i, (x, y) in enumerate(zip(a, b)):
            json_diffs(x, y, "%s[%d]" % (path, i), out, limit, keyorder)
    elif a != b:
        out.append({"at": path, "kind": "value", "go": clip(a), "c": clip(b)})
    return out[:limit]


def clip(v, n=160):
    s = json.dumps(v, ensure_ascii=False) if not isinstance(v, str) else v
    return s if len(s) <= n else s[:n] + "…(%d)" % len(s)


def hdict(res, norm):
    out = {}
    for k, v in res["headers"]:
        k = k.lower()
        if k in ("date", "last-modified") and HTTP_DATE_RE.fullmatch(v) and norm.ev.ok("clock"):
            v = "<HTTP-DATE>"
        out.setdefault(k, []).append(v)
    return {k: ", ".join(v) for k, v in out.items()}


def compare(case, rg, rc, ng, nc):
    diffs = []
    if rg.get("transport_error") or rc.get("transport_error"):
        diffs.append({"what": "transport", "go": rg.get("transport_error"), "c": rc.get("transport_error")})
    if rg["status"] != rc["status"]:
        diffs.append({"what": "status", "go": rg["status"], "c": rc["status"]})
    hg, hc = hdict(rg, ng), hdict(rc, nc)
    for k in sorted(set(hg) | set(hc)):
        if k in HEADER_FRAMING and k != "date":
            continue
        a, b = hg.get(k), hc.get(k)
        if a is None or b is None:
            diffs.append({"what": "header", "name": k, "go": a, "c": b})
        elif ng.text(a) != nc.text(b):
            diffs.append({"what": "header", "name": k, "go": a, "c": b})
    jg, jc = body_json(rg), body_json(rc)
    if jg is not None and jc is not None:
        eg, ec = (jg.get("error") if isinstance(jg, dict) else None), (jc.get("error") if isinstance(jc, dict) else None)
        if eg != ec:
            diffs.append({"what": "error_code", "go": eg, "c": ec})
        if shape(jg) != shape(jc):
            diffs.append({"what": "shape", "detail": json_diffs(shape(jg), shape(jc))[:8]})
        ko = []
        vd = json_diffs(ng.json(jg), nc.json(jc), keyorder=ko)
        if vd:
            diffs.append({"what": "json", "detail": vd})
        if ko:
            diffs.append({"what": "key_order", "detail": ko[:6]})
        if ng.raw(rg["body"]) != nc.raw(rc["body"]) and not vd and not ko:
            diffs.append({"what": "bytes", "detail": "same JSON values, different bytes",
                          "go": clip(ng.raw(rg["body"]).decode("utf-8", "replace"), 240),
                          "c": clip(nc.raw(rc["body"]).decode("utf-8", "replace"), 240)})
    elif (jg is None) != (jc is None):
        diffs.append({"what": "body_kind", "go": "json" if jg is not None else "bytes(%d)" % len(rg["body"]),
                      "c": "json" if jc is not None else "bytes(%d)" % len(rc["body"]),
                      "go_head": clip(rg["body"][:120].decode("utf-8", "replace")),
                      "c_head": clip(rc["body"][:120].decode("utf-8", "replace"))})
    else:
        if ng.raw(rg["body"]) != nc.raw(rc["body"]):
            diffs.append({"what": "bytes", "go": {"len": len(rg["body"]), "sha256": hashlib.sha256(rg["body"]).hexdigest()[:16]},
                          "c": {"len": len(rc["body"]), "sha256": hashlib.sha256(rc["body"]).hexdigest()[:16]}})
    if "job" in rg or "job" in rc:
        a, b = rg.get("job") or {}, rc.get("job") or {}
        if a.get("state") != b.get("state"):
            diffs.append({"what": "job_state", "go": a.get("state"), "c": b.get("state")})
        ja, jb = jget(a.get("body"), "job"), jget(b.get("body"), "job")
        if ja is not None and jb is not None:
            vd = json_diffs(ng.json(ja), nc.json(jb))
            if vd:
                diffs.append({"what": "job", "detail": vd})
    return diffs


def compare_sse(name, sg, sc, ng, nc):
    diffs = []
    if sg.status != sc.status:
        diffs.append({"what": "status", "go": sg.status, "c": sc.status})
    hg = {k.lower(): v for k, v in sg.headers}
    hc = {k.lower(): v for k, v in sc.headers}
    for k in sorted(set(hg) | set(hc)):
        if k in HEADER_FRAMING:
            continue
        if hg.get(k) != hc.get(k):
            diffs.append({"what": "header", "name": k, "go": hg.get(k), "c": hc.get(k)})
    fg = [parse_frame(f) for f in sg.frames]
    fc = [parse_frame(f) for f in sc.frames]
    eg = [e for e in fg if e["event"]]
    ec = [e for e in fc if e["event"]]
    sig = lambda e: e["event"] + (":" + str(jget(e["json"], "reason")) if isinstance(e["json"], dict) and "reason" in e["json"] else "")
    lg, lc = [sig(e) for e in eg], [sig(e) for e in ec]
    if lg != lc:
        diffs.append({"what": "event_sequence", "go": lg[:40], "c": lc[:40]})
    idg, idc = [e["id"] for e in eg], [e["id"] for e in ec]
    if [i is None for i in idg] != [i is None for i in idc] and lg == lc:
        diffs.append({"what": "event_ids", "go": idg[:20], "c": idc[:20]})
    for a, b in zip(eg, ec):
        if a["event"] != b["event"]:
            break
        if a["json"] is not None and b["json"] is not None:
            vd = json_diffs(ng.json(a["json"]), nc.json(b["json"]), "$" + a["event"])
            if vd:
                diffs.append({"what": "event_data", "event": a["event"], "detail": vd})
        elif ng.text(a["data"]) != nc.text(b["data"]):
            diffs.append({"what": "event_data", "event": a["event"], "go": clip(a["data"]), "c": clip(b["data"])})
    for s, lab in ((sg, "go"), (sc, "c")):
        if s.error:
            diffs.append({"what": "transport", lab: s.error})
    return diffs, lg, lc


# --------------------------------------------------------------------------------------------


def load_cases(path):
    spec = importlib.util.spec_from_file_location("wire_cases", path)
    mod = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(mod)
    return mod


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--go-src", required=True)
    ap.add_argument("--go", required=True, help="URL,PID,TREE")
    ap.add_argument("--c", required=True, help="URL,PID,TREE")
    ap.add_argument("--cases", required=True)
    ap.add_argument("--ref", default="")
    ap.add_argument("--out", required=True)
    a = ap.parse_args()

    routes = parse_routes(a.go_src)
    go = Side("go", *a.go.split(",", 2))
    cn = Side("c", *a.c.split(",", 2))
    cases_mod = load_cases(a.cases)
    ev = Evidence()

    # Instance evidence: values that belong to each fresh tree/process, shown to differ.
    if go.tree != cn.tree:
        ev.note("instance:tree", "trees %s vs %s" % (go.tree, cn.tree))
    if go.port != cn.port:
        ev.note("instance:port", "ports %d vs %d (both from the daemons' first stdout line)" % (go.port, cn.port))
    if go.pid != cn.pid:
        ev.note("instance:pid", "pids %d vs %d (from the launcher)" % (go.pid, cn.pid))
    # Clock: the same request one second apart gives a new Date on each daemon.
    for s in (go, cn):
        d1 = dict((k.lower(), v) for k, v in s.request("GET", "/api/status")["headers"]).get("date")
        time.sleep(1.1)
        d2 = dict((k.lower(), v) for k, v in s.request("GET", "/api/status")["headers"]).get("date")
        if d1 and d2 and d1 != d2:
            ev.note("clock", "%s: Date %s then %s" % (s.name, d1, d2))
        elif not d1 or not d2:
            ev.notes.append("%s sends no Date header (shown as a header drift); its JSON timestamps use the same "
                            "host clock" % s.name)
    st0 = os.statvfs(go.tree)

    results, sse_results = [], []
    t_start = time.monotonic()
    for case in cases_mod.CASES:
        if case.get("sse_start"):
            for s in (go, cn):
                th = SSE(s, case.get("p", "/api/events"))
                th.start()
                th.ready.wait(10)
                s.sse[case["sse_start"]] = th
            time.sleep(0.5)
            continue
        if case.get("sse_stop"):
            time.sleep(case.get("settle", 1.5))
            sg, sc = go.sse.pop(case["sse_stop"]), cn.sse.pop(case["sse_stop"])
            sg.stop()
            sc.stop()
            sse_results.append((case, sg, sc))
            continue
        if case.get("sleep"):
            time.sleep(case["sleep"])
            continue
        if case.get("poll"):  # uncompared helper: repeat a request until a value is reached
            for s in (go, cn):
                t0, got = time.monotonic(), None
                while time.monotonic() - t0 < case.get("limit", 60):
                    got = jget(body_json(s.request(case["m"], subst(case["p"], s), body=subst(case.get("body"), s))),
                               case["poll"])
                    if got == case["until"]:
                        break
                    time.sleep(0.05)
                if got != case["until"]:
                    ev.notes.append("%s: %s: %s stayed %r" % (s.name, case["id"], case["poll"], got))
            continue
        if case.get("idle"):
            for s in (go, cn):
                waited = wait_idle(s)
                if waited is not True:
                    ev.notes.append("%s: jobs still active after %s: %s" % (s.name, case["id"], waited))
            continue
        rg = run_case(case, go)
        rc = run_case(case, cn)
        if rg.get("skipped") or rc.get("skipped"):
            continue
        for cls, p in (case.get("derived") or {}).items():
            for s, r in ((go, rg), (cn, rc)):
                v = jget((r.get("job") or {}).get("body"), p[4:]) if p.startswith("job:") else jget(body_json(r), p)
                vals = [x for x in (v if isinstance(v, list) else [v])
                        if (isinstance(x, str) and x) or (isinstance(x, int) and not isinstance(x, bool))]
                s.derived.setdefault(cls, {})[case["id"]] = vals
        if case.get("evidence"):
            for cls in case.get("derived") or {}:
                shown = {}
                for s in (go, cn):
                    a0 = s.derived.get(cls, {}).get(case["evidence"], [])
                    b0 = s.derived.get(cls, {}).get(case["id"], [])
                    if a0 and b0 and a0 != b0 and len(a0) == len(b0):
                        shown[s.name] = "%s: %s gave %s, repeated gave %s" % (s.name, case["id"], a0[0], b0[0])
                if len(shown) == 2:
                    ev.note("derived:" + cls, shown["go"])
                    ev.note("derived:" + cls, shown["c"])
            prev = [x for x in results if x[0]["id"] == case["evidence"]][-1]
            for s, r, p in (("go", rg, prev[1]), ("c", rc, prev[2])):
                ev.repeat(s, "%s %s" % (case["m"], case["p"]), p["body"].decode("utf-8", "replace"),
                          r["body"].decode("utf-8", "replace"))
        results.append((case, rg, rc))
        if case.get("library_id_from"):
            for s, r in ((go, rg), (cn, rc)):
                v = jget(body_json(r), case["library_id_from"])
                if isinstance(v, str) and re.fullmatch(r"[0-9a-f]{32}", v):
                    s.library_id = v
            if go.library_id and cn.library_id and go.library_id != cn.library_id:
                ev.note("instance:library_id", "random 128-bit ids %s vs %s" % (go.library_id, cn.library_id))
    st1 = os.statvfs(go.tree)
    if st0.f_bavail != st1.f_bavail:
        ev.note("fs_free", "statvfs(f_bavail) of the shared filesystem changed during the run: %d -> %d blocks"
                % (st0.f_bavail, st1.f_bavail))

    # Compare, now that all the evidence is in.
    ng, nc = Norm(go, ev), Norm(cn, ev)
    raw_cases = []
    for case, rg, rc in results:
        ng.names, nc.names = {}, {}  # allocated ids are named by first appearance within each case
        d = compare(case, rg, rc, ng, nc)
        rt = case.get("route") or route_of(routes, case["m"], rg["path"])
        kind = "success" if 200 <= rg["status"] < 300 else "rejected" if rg["status"] >= 400 else "other"
        raw_cases.append(({"id": case["id"], "family": case.get("fam", "?"),
                           "req": "%s %s" % (case["m"], ng.text(rg["path"])), "route": rt,
                           "go": rg["status"], "c": rc["status"], "kind": kind}, d))
    for case, sg, sc in sse_results:
        ng.names, nc.names = {}, {}
        d, lg, lc = compare_sse(case["sse_stop"], sg, sc, ng, nc)
        raw_cases.append(({"id": case["id"], "family": "sse", "req": "GET /api/events (stream %s)" % case["sse_stop"],
                           "route": "GET /api/events", "go": sg.status, "c": sc.status,
                           "kind": "success" if sg.status == 200 else "rejected", "events_go": lg[:30]}, d))

    # Systemic: one identical header difference in at least 80% of all cases (shown once in the
    # summary, still drift; a case whose only differences are systemic gets verdict "systemic").
    hcount = {}
    for _, d in raw_cases:
        for x in d:
            if x["what"] == "header":
                k = (x["name"], x.get("go"), x.get("c"))
                hcount[k] = hcount.get(k, 0) + 1
    systemic = {k for k, n in hcount.items() if n >= 0.8 * len(raw_cases)}
    RANK = {"match": 0, "systemic": 1, "bytes": 2, "drift": 3}

    def verdict(d):
        v = "match"
        for x in d:
            if x["what"] == "header" and (x["name"], x.get("go"), x.get("c")) in systemic:
                w = "systemic"
            elif x["what"] in ("key_order", "bytes") and not isinstance(x.get("go"), dict):
                w = "bytes"  # the same JSON values; only key order or encoding differ
            else:
                w = "drift"
            v = w if RANK[w] > RANK[v] else v
        return v

    out_cases, cov = [], {}
    for e, d in raw_cases:
        e["verdict"] = verdict(d)
        if d:
            e["diffs"] = [x for x in d if not (x["what"] == "header" and (x["name"], x.get("go"), x.get("c")) in systemic)]
        out_cases.append(e)
        c = cov.setdefault(e["route"], {"success": [], "rejected": [], "other": []})
        c[e["kind"]].append(e["verdict"])

    route_rows, counts = [], {}
    for r in routes:
        key = r["method"] + " " + r["pattern"]
        c = cov.get(key)
        row = {"route": key, "registered": r["registered"], "owner": r["owner"]}
        if not c:
            row["status"] = "missing"
        else:
            allv = c["success"] + c["rejected"] + c["other"]
            worst = max(allv, key=lambda v: RANK[v])
            for k in ("success", "rejected"):
                row[k] = "%d/%d" % (sum(1 for v in c[k] if RANK[v] <= 1), len(c[k]))
            both = bool(c["success"]) and bool(c["rejected"])
            if worst == "drift":
                row["status"] = "drift"
            else:
                row["status"] = {"match": "verified", "systemic": "verified_systemic",
                                 "bytes": "verified_semantic"}[worst] + ("" if both else "_partial")
        counts[row["status"]] = counts.get(row["status"], 0) + 1
        route_rows.append(row)
    known = {r["method"] + " " + r["pattern"] for r in routes}
    unrouted = sorted(k for k in cov if k not in known)
    missing = [r["route"] for r in route_rows if r["status"] == "missing"]
    drift_routes = [r["route"] for r in route_rows if r["status"] == "drift"]

    by_what, by_verdict = {}, {}
    for e in out_cases:
        by_verdict[e["verdict"]] = by_verdict.get(e["verdict"], 0) + 1
        for x in e.get("diffs", []):
            by_what[x["what"]] = by_what.get(x["what"], 0) + 1
    summary = {
        "routes_total": len(routes), "routes_registered": sum(1 for r in routes if r["registered"]),
        "routes_by_status": dict(sorted(counts.items())),
        "routes_exercised": len(routes) - len(missing), "routes_missing": len(missing),
        "cases": len(out_cases), "cases_by_verdict": dict(sorted(by_verdict.items())),
        "diff_kinds": dict(sorted(by_what.items())),
        "systemic": [{"header": k[0], "go": k[1], "c": k[2], "cases": hcount[k]} for k in sorted(systemic, key=str)],
    }
    norm = {"classes": ev.classes, "notes": ev.notes, "applied": {"go": ng.counts, "c": nc.counts},
            "exact": "status, error codes, header values, JSON shape, values and key order, body bytes"}
    report = {"schema": "okphotos-wire-compat/1", "ref": a.ref, "reference": "go okphotosd",
              "candidate": "c okphotos-native", "elapsed_s": round(time.monotonic() - t_start, 1),
              "summary": summary, "normalisation": norm, "routes": route_rows, "missing_routes": missing,
              "drift_routes": drift_routes, "unrouted_requests": unrouted, "cases": out_cases}
    os.makedirs(a.out, exist_ok=True)
    with open(os.path.join(a.out, "report.json"), "w", encoding="utf-8") as f:
        json.dump(report, f, ensure_ascii=False, separators=(",", ":"))
        f.write("\n")
    gaps = {"schema": "okphotos-wire-gaps/1", "ref": a.ref, "summary": summary,
            "normalised": sorted(k for k, v in ev.classes.items() if v["demonstrated"]),
            "routes": {r["route"]: r["status"] + (" s%s r%s" % (r["success"], r["rejected"]) if "success" in r else "")
                       for r in route_rows},
            "drift": [{"id": e["id"], "req": e["req"], "st": [e["go"], e["c"]],
                       "what": sorted({x["what"] + (":" + x["name"] if x["what"] == "header" else "") for x in e["diffs"]}),
                       "first": clip(e["diffs"][0], 200)}
                      for e in out_cases if e["verdict"] == "drift"]}
    with open(os.path.join(a.out, "gaps.json"), "w", encoding="utf-8") as f:
        json.dump(gaps, f, ensure_ascii=False, separators=(",", ":"))
        f.write("\n")
    with open(os.path.join(a.out, "routes.json"), "w", encoding="utf-8") as f:
        json.dump(routes, f, separators=(",", ":"))
        f.write("\n")
    print("wire: ref %s: %d routes (%d registered, %d exercised, %d missing) %s" % (
        a.ref[:12], len(routes), summary["routes_registered"], summary["routes_exercised"], len(missing),
        json.dumps(summary["routes_by_status"])))
    print("wire: %d cases %s; diff kinds %s" % (len(out_cases), json.dumps(summary["cases_by_verdict"]),
                                              json.dumps(summary["diff_kinds"])))
    strict = all(e["verdict"] == "match" for e in out_cases)
    return 0 if strict and not missing else 3


if __name__ == "__main__":
    sys.exit(main())
