#!/bin/sh
# native/tests/okdisk_client.sh - the OKDisk v1 C client (native/od_*.c, native/OKDISK.md).
#
#   sh native/tests/okdisk_client.sh          (from the repository root; BIN is not used)
#
# Generates, under build/okdisk-client-test/ (removed at the end; KEEP=1 keeps it), an isolated
# OKDisk v1 protocol fixture (python3 -I, stdlib only, in-memory shares, numeric 127.0.0.1 and
# an ephemeral port) and a C driver compiled with the client sources against the system libcurl
# (pkg-config) under ASan/UBSan when the compiler has them. The driver covers URI and path rules,
# Go-compatible escaping, marker inspection and init, identity guarding, stat/get/put/hash/
# verify/mkdir/rmdir/rename/remove, walk, batch (chunking, fallback, multipart faults), replace,
# error mapping, redirects, proxies from the environment, stall and cancel. The fixture logs
# every request; the script then checks for protocol violations, one reused connection, chunk
# sizes and that no redirect was followed. Synthetic data only; nothing leaves 127.0.0.1.
set -u
. "$(dirname "$0")/lib/compat.sh"

here=$(cd "$(dirname "$0")/../.." && pwd) || exit 2
cd "$here" || exit 2
die() { echo "okdisk_client.sh: $*" >&2; exit 2; }
for t in python3 "${CC:-cc}"; do command -v "$t" >/dev/null || die "$t not found"; done
if command -v pkg-config >/dev/null 2>&1 && pkg-config --exists libcurl 2>/dev/null; then
  CURL_CFLAGS=$(pkg-config --cflags libcurl) CURL_LIBS=$(pkg-config --libs libcurl)
elif [ "$(uname -s)" = Darwin ] && command -v curl-config >/dev/null 2>&1; then
  CURL_CFLAGS=$(curl-config --cflags) CURL_LIBS=$(curl-config --libs)
else
  die "libcurl development files not found (pkg-config libcurl / curl-config)"
fi

mkdir -p build || exit 2
W=$(mktemp -d "$here/build/okdisk-client-test.XXXXXX") || exit 2
FIX=
cleanup() {
  [ -n "$FIX" ] && kill "$FIX" 2>/dev/null && wait "$FIX" 2>/dev/null
  if [ -n "${KEEP:-}" ]; then echo "kept $W" >&2; else rm -rf "$W"; fi
}
trap cleanup EXIT
trap 'exit 130' INT TERM HUP

# ---- the fixture -------------------------------------------------------------------------------
cat > "$W/fixture.py" <<'PYEOF'
import hashlib, http.server, json, os, select, socket, socketserver, sys, threading, time, urllib.parse

LOG = open(sys.argv[1], "a", buffering=1)
LOCK = threading.RLock()
MARKER = ".okphotos/root.json"
BIG = os.urandom(4 << 20)
OTHER_LIB = "f" * 32

def log(**kw):
    with LOCK:
        LOG.write(json.dumps(kw) + "\n")

def sha(b):
    return hashlib.sha256(b).hexdigest()

def pesc(s):  # url.PathEscape
    return urllib.parse.quote(s, safe="$&+:=@")

class Share:
    def __init__(self):
        self.files, self.dirs = {}, {""}

SHARES = {}
def share(name):
    with LOCK:
        if name not in SHARES:
            s = Share()
            if name == "Foreign":
                s.dirs.add(".okphotos")
                s.files[MARKER] = json.dumps({"format": "okphotos-root", "version": 1, "library_id": OTHER_LIB,
                                              "role": "working", "created_at": "2026-01-02T03:04:05Z"}).encode()
            elif name == "BadMarker":
                s.dirs.add(".okphotos"); s.files[MARKER] = b"not json"
            elif name == "BadTime":
                s.dirs.add(".okphotos")
                s.files[MARKER] = b'{"format":"okphotos-root","version":1,"library_id":"x","role":"working","created_at":"2026-13-01T00:00:00Z"}'
            elif name == "BigMarker":
                s.dirs.add(".okphotos"); s.files[MARKER] = b" " * 70000
            SHARES[name] = s
        return SHARES[name]

def fold(p):
    return p.casefold()

class H(http.server.BaseHTTPRequestHandler):
    protocol_version = "HTTP/1.1"
    def log_message(self, *a): pass

    def viol(self, what):
        log(violation=what, path=self.path)

    def raw(self, status, headers=(), body=b"", api=True, close=False):
        lines = ["HTTP/1.1 %d X" % status]
        if api:
            lines.append("X-OKDisk-API: 1")
        names = [k.lower() for k, _ in headers]
        lines += ["%s: %s" % kv for kv in headers]
        if "content-length" not in names and "transfer-encoding" not in names:
            lines.append("Content-Length: %d" % len(body))
        if close:
            lines.append("Connection: close")
            self.close_connection = True
        self.wfile.write(("\r\n".join(lines) + "\r\n\r\n").encode("latin-1") + body)

    def fail(self, status, code):
        self.raw(status, [("Content-Type", "application/json")], json.dumps({"error": code}).encode())

    def ok204(self):
        self.raw(204, body=b"")

    def json200(self, obj):
        self.raw(200, [("Content-Type", "application/json")], json.dumps(obj).encode())

    def start_chunked(self, ctype, api=True):
        self.raw(200, [("Content-Type", ctype), ("Transfer-Encoding", "chunked")], b"", api=api)

    def chunk(self, b):
        if b:
            self.wfile.write(b"%x\r\n" % len(b) + b + b"\r\n")

    def end_chunked(self):
        self.wfile.write(b"0\r\n\r\n")

    def stall(self, tag):
        end = time.time() + 20
        while time.time() < end:
            r, _, _ = select.select([self.connection], [], [], 0.05)
            if r:
                try:
                    if self.connection.recv(1, socket.MSG_PEEK) == b"":
                        log(event="closed", tag=tag)
                        break
                except OSError:
                    log(event="closed", tag=tag)
                    break
        self.close_connection = True

    def body(self):
        n = int(self.headers.get("Content-Length", "0"))
        b = b""
        while len(b) < n:
            try:
                part = self.rfile.read(n - len(b))
            except OSError:
                part = b""
            if not part:
                return None
            b += part
        return b

    def handle(self):
        try:
            super().handle()
        except (ConnectionResetError, BrokenPipeError):
            log(event="reset")

    def do_GET(self): self.handle_op("GET")
    def do_POST(self): self.handle_op("POST")

    def handle_op(self, method):
        u = urllib.parse.urlsplit(self.path)
        if not u.path.startswith("/_okdisk/v1/"):
            self.viol("path " + u.path)
            return self.raw(404, api=False, close=True)
        op = u.path[len("/_okdisk/v1/"):]
        pairs = urllib.parse.parse_qsl(u.query, keep_blank_values=True)
        q = dict(pairs)
        keys = [k for k, _ in pairs]
        rel = q.get("path", "")
        sname = q.get("root", "")
        log(op=op, method=method, share=sname, rel=rel, port=self.client_address[1], query=u.query,
            ctype=self.headers.get("Content-Type"), length=self.headers.get("Content-Length"))
        if keys != sorted(keys) or len(keys) != len(set(keys)):
            self.viol("query keys %r" % keys)
        if self.headers.get("X-OKDisk-API") != "1":
            self.viol("no X-OKDisk-API")
        for h in ("Expect", "Transfer-Encoding", "Proxy-Connection", "Proxy-Authorization", "Accept-Encoding", "Cookie", "Authorization"):
            if h in self.headers:
                self.viol("request header " + h)
        if self.headers.get("Host") != "127.0.0.1:%d" % self.server.server_address[1]:
            self.viol("host " + str(self.headers.get("Host")))
        want = "GET" if op in ("stat", "file", "hash", "walk") else "POST"
        if method != want:
            self.viol("method %s for %s" % (method, op))
        if (op == "batch") == ("path" in q):
            self.viol("path parameter on " + op)
        ctype = self.headers.get("Content-Type")
        if (op == "batch") != (ctype == "application/json"):
            self.viol("content type %r on %s" % (ctype, op))
        inspection = op == "init" or (op == "stat" and rel == "") or (op == "file" and rel == MARKER)
        if inspection and ("library" in q or "role" in q):
            self.viol("identity on inspection " + op)
        if not inspection and ("library" not in q or "role" not in q):
            self.viol("no identity on " + op)
        data = None
        if method == "POST":
            data = self.body()
            if data is None:
                log(event="short-body", op=op, rel=rel)
                self.close_connection = True
                return
        if sname == "Faults" and self.fault(op, rel, q, data):
            return
        if sname == "Missing":
            return self.fail(404, "missing")
        if sname == "File" and op == "stat" and rel == "":
            return self.json200({"size": 3, "mtime": 1, "dir": False})
        s = share(sname)
        if not inspection and sname not in ("Faults", "RO"):
            try:
                m = json.loads(s.files[MARKER])
                ok = m["library_id"] == q.get("library") and m["role"] == q.get("role")
            except Exception:
                ok = False
            if not ok:
                return self.fail(409, "offline")
        if sname == "RO" and method == "POST":
            return self.fail(409, "readonly")
        self.store_op(s, sname, op, rel, q, data)

    def store_op(self, s, sname, op, rel, q, data):
        with LOCK:
            isdir = rel in s.dirs
            isfile = rel in s.files
            if op == "stat":
                if isdir:
                    return self.json200({"size": 0, "mtime": 1700000000, "dir": True})
                if isfile:
                    return self.json200({"size": len(s.files[rel]), "mtime": 1700000001, "dir": False})
                return self.fail(404, "missing")
            if op in ("file", "hash"):
                if isdir:
                    return self.fail(400, "invalid")
                if not isfile:
                    return self.fail(404, "missing")
                b = s.files[rel]
                if op == "hash":
                    return self.json200({"size": len(b), "sha256": sha(b)})
                return self.raw(200, [("Content-Length", str(len(b))), ("X-Content-SHA256", sha(b))], b)
            if op == "walk":
                if not isdir:
                    return self.fail(404, "missing")
                items = sorted(p for p in s.files if rel == "" or p.startswith(rel + "/"))
                lines = [(json.dumps({"path": p, "size": len(s.files[p]), "mtime": 1700000002}) + "\n").encode() for p in items]
            elif op == "batch":
                return self.batch(s, sname, data)
            else:
                return self.mutate(s, op, rel, q, data)
        self.start_chunked("application/x-ndjson")
        for l in lines:
            self.chunk(l)
        self.chunk(b'{"done":true}\n')
        self.end_chunked()

    def exists_fold(self, s, rel, skip=None):
        f = fold(rel)
        return any(fold(p) == f and p != skip for p in list(s.files) + list(s.dirs))

    def mutate(self, s, op, rel, q, data):
        parent = rel.rsplit("/", 1)[0] if "/" in rel else ""
        if op == "init":
            if rel != MARKER:
                return self.fail(400, "invalid")
            if MARKER in s.files:
                return self.fail(409, "exists")
            s.dirs.add(".okphotos"); s.files[MARKER] = data
            return self.ok204()
        if op in ("put", "replace"):
            if op == "replace" and q.get("role") != "previews":
                return self.fail(400, "invalid")
            if parent not in s.dirs:
                return self.fail(404, "missing")
            if op == "put" and self.exists_fold(s, rel):
                return self.fail(409, "exists")
            if rel in s.dirs:
                return self.fail(400, "invalid")
            s.files[rel] = data
            return self.ok204()
        if op == "mkdir":
            cur = ""
            for seg in rel.split("/"):
                cur = seg if not cur else cur + "/" + seg
                if cur in s.files:
                    return self.fail(409, "exists")
                s.dirs.add(cur)
            return self.ok204()
        if op == "rmdir":
            if rel not in s.dirs:
                return self.fail(404, "missing")
            if any(p.startswith(rel + "/") for p in list(s.files) + list(s.dirs)):
                return self.fail(409, "io")
            s.dirs.discard(rel)
            return self.ok204()
        if op == "remove":
            if rel in s.dirs:
                return self.fail(400, "invalid")
            if rel not in s.files:
                return self.fail(404, "missing")
            del s.files[rel]
            return self.ok204()
        if op == "rename":
            to = q.get("to", "")
            tparent = to.rsplit("/", 1)[0] if "/" in to else ""
            if rel not in s.files or tparent not in s.dirs:
                return self.fail(404, "missing")
            if self.exists_fold(s, to, skip=rel):
                return self.fail(409, "exists")
            s.files[to] = s.files.pop(rel)
            return self.ok204()
        self.viol("unknown op " + op)
        return self.fail(400, "invalid")

    def batch(self, s, sname, data):
        try:
            req = json.loads(data)
        except Exception:
            self.viol("batch body")
            return self.fail(400, "invalid")
        if sname == "Old":
            return self.fail(400, "invalid")
        if "paths" in req:
            rels, form = req["paths"], "paths"
        else:
            rels, form = [req["directory"] + "/" + n for n in req["names"]], "directory"
        log(event="batch", share=sname, size=len(rels), form=form)
        if not 1 <= len(rels) <= 128:
            self.viol("batch size %d" % len(rels))
        parts = []
        for i in reversed(range(len(rels))):
            r = rels[i]
            if r in s.files:
                b = s.files[r]
                parts.append(("X-OKDisk-Index: %d\r\nX-OKDisk-Path: %s\r\nContent-Length: %d\r\nX-Content-SHA256: %s\r\n" % (i, pesc(r), len(b), sha(b)), b))
            else:
                parts.append(("X-OKDisk-Index: %d\r\nX-OKDisk-Path: %s\r\nContent-Length: 0\r\nX-OKDisk-Error: missing\r\n" % (i, pesc(r)), b""))
        self.lock_free_multipart("okb" + os.urandom(8).hex(), parts)

    def lock_free_multipart(self, bnd, parts, close=True, ctype=None, api=True):
        self.start_chunked(ctype or "multipart/mixed; boundary=" + bnd, api=api)
        self.chunk(("--%s\r\n" % bnd).encode())
        for n, (h, b) in enumerate(parts):
            self.chunk(h.encode("latin-1") + b"\r\n" + b)
            last = n == len(parts) - 1
            if last and not close:
                break
            self.chunk(("\r\n--%s%s\r\n" % (bnd, "--" if last else "")).encode())
        self.end_chunked()

    # ---- faults (share "Faults": no identity check) ----------------------------------------
    def fault(self, op, rel, q, data):
        G = op in ("file", "stat", "hash", "walk")
        if op == "file":
            if rel == "badsha":
                self.raw(200, [("Content-Length", "3"), ("X-Content-SHA256", "0" * 64)], b"abc"); return True
            if rel == "nosha":
                self.raw(200, [("Content-Length", "3")], b"abc"); return True
            if rel == "upsha":
                self.raw(200, [("Content-Length", "3"), ("X-Content-SHA256", sha(b"abc").upper())], b"abc"); return True
            if rel == "twosha":
                self.raw(200, [("Content-Length", "3"), ("X-Content-SHA256", sha(b"abc")), ("X-Content-SHA256", "0" * 64)], b"abc"); return True
            if rel == "chunked":
                self.raw(200, [("X-Content-SHA256", sha(b"abc")), ("Transfer-Encoding", "chunked")], b"3\r\nabc\r\n0\r\n\r\n"); return True
            if rel == "short":
                self.raw(200, [("Content-Length", "100"), ("X-Content-SHA256", "0" * 64)], b"0123456789", close=True); return True
            if rel == "noapi":
                self.raw(200, [("Content-Length", "3"), ("X-Content-SHA256", sha(b"abc"))], b"abc", api=False); return True
            if rel == "dupapi":
                self.raw(200, [("X-OKDisk-API", "1"), ("Content-Length", "3"), ("X-Content-SHA256", sha(b"abc"))], b"abc"); return True
            if rel in ("redirect", "redirect-noapi"):
                loc = "http://127.0.0.2:%d/redirected" % self.server.server_address[1]
                self.raw(302, [("Location", loc)], b"", api=rel == "redirect"); return True
            if rel == "created":
                self.raw(201, [("Content-Length", "3"), ("X-Content-SHA256", sha(b"abc"))], b"abc"); return True
            if rel == "badjson":
                self.raw(409, body=b"nope"); return True
            if rel == "weird":
                self.raw(409, body=b'{"error":"weird"}'); return True
            if rel == "bigerror":
                self.raw(409, body=b'{"error":"missing","pad":"' + b"x" * 70000 + b'"}'); return True
            if rel.startswith("code-"):
                code = rel[5:]
                if code == "upper":
                    self.raw(404, body=b'{"ERROR":"missing","other":[1,{"a":null}]}')
                else:
                    self.raw(409, body=json.dumps({"error": code}).encode())
                return True
            if rel == "close":
                self.close_connection = True; return True
            if rel == "big":
                self.raw(200, [("Content-Length", str(len(BIG))), ("X-Content-SHA256", sha(BIG))], BIG); return True
            if rel == "stall":
                self.stall("file-" + q.get("library", "")[:4]); return True
            if rel == "stallbody":
                self.wfile.write(b"HTTP/1.1 200 X\r\nX-OKDisk-API: 1\r\nContent-Length: 1000\r\nX-Content-SHA256: " + ("0" * 64).encode() + b"\r\n\r\n0123456789")
                self.stall("body"); return True
        if op == "stat":
            docs = {"stat-nodir": b'{"size":1,"mtime":1}', "stat-float": b'{"size":1.5,"mtime":1,"dir":false}',
                    "stat-neg": b'{"size":-1,"mtime":1,"dir":false}', "stat-dir": b'{"size":0,"mtime":5,"dir":true}',
                    "stat-caps": b'{"Size":7,"MTIME":9,"Dir":false}', "stat-trailing": b'{"size":1,"mtime":1,"dir":false} x',
                    "stat-null": b'{"size":1,"mtime":1,"dir":false,"size":null}', "stat-str": b'{"size":"1","mtime":1,"dir":false}',
                    "stat-esc": b'{"\\u0073ize":4,"mtime":-3,"dir":false,"x":[{"y":"\\ud83d\\ude00"}]}'}
            if rel in docs:
                self.raw(200, [("Content-Type", "application/json")], docs[rel]); return True
            if rel == "stall":
                self.stall("stat"); return True
        if op == "hash":
            docs = {"hash-ok": json.dumps({"size": 3, "sha256": sha(b"abc")}).encode(),
                    "hash-upper": json.dumps({"size": 3, "sha256": sha(b"abc").upper()}).encode(),
                    "hash-nosize": json.dumps({"sha256": sha(b"abc")}).encode()}
            if rel in docs:
                self.raw(200, [("Content-Type", "application/json")], docs[rel]); return True
        if op == "walk" and rel.startswith("walk-"):
            item = lambda p, n=1: (json.dumps({"path": p, "size": n, "mtime": 5}) + "\n").encode()
            lines = {
                "walk-partial": [item("walk-partial/a")],
                "walk-unsafe": [item("walk-unsafe/../x"), b'{"done":true}\n'],
                "walk-afterdone": [item("walk-afterdone/a"), b'{"done":true}\n', item("walk-afterdone/b")],
                "walk-outside": [item("other/x"), b'{"done":true}\n'],
                "walk-prefix": [item("walk-prefixed/x"), b'{"done":true}\n'],
                "walk-donepath": [b'{"done":true,"path":"x"}\n'],
                "walk-badutf8": [b'{"path":"walk-badutf8/\xff","size":1,"mtime":1}\n', b'{"done":true}\n'],
                "walk-ctrl": [item("walk-ctrl/a\u0001"), b'{"done":true}\n'],
                "walk-crlf": [item("walk-crlf/a").replace(b"\n", b"\r\n"), item("walk-crlf/b", 0), b'{"done":true,"size":null}'],
                "walk-long": [b'{"path":"walk-long/' + b"x" * 70000 + b'","size":1,"mtime":1}\n', b'{"done":true}\n'],
                "walk-neg": [item("walk-neg/a", -1), b'{"done":true}\n'],
                "walk-float": [b'{"path":"walk-float/a","size":1,"mtime":1.5}\n', b'{"done":true}\n'],
                "walk-marker": [item("walk-marker/.okphotos/root.json"), b'{"done":true}\n'],
                "walk-null": [b"null\n", b'{"done":true}\n'],
                "walk-stall": [item("walk-stall/a")],
            }[rel]
            self.start_chunked("application/x-ndjson")
            for l in lines:
                self.chunk(l)
            if rel == "walk-stall":
                self.stall("walk")
                return True
            self.end_chunked()
            return True
        if op == "put" and rel == "put-early":
            self.raw(409, body=b'{"error":"exists"}', close=True)
            return True
        if op == "rename" and rel == "rename-io":
            self.fail(500, "io"); return True
        if op == "batch":
            return self.batch_fault(data)
        return False

    def batch_fault(self, data):
        req = json.loads(data)
        rels = req["paths"] if "paths" in req else [req["directory"] + "/" + n for n in req["names"]]
        mode = rels[0].split("/")[0]
        b = b"abc"
        def part(i, rel=None, body=b, extra="", cl=None, sha_=None):
            rel = rels[i] if rel is None else rel
            h = "X-OKDisk-Index: %d\r\nX-OKDisk-Path: %s\r\nContent-Length: %d\r\n" % (i, pesc(rel), len(body) if cl is None else cl)
            if sha_ is not False:
                h += "X-Content-SHA256: %s\r\n" % (sha_ or sha(body))
            return (h + extra, body)
        bnd = "bb"
        if mode == "b-noapi":
            self.lock_free_multipart(bnd, [part(0), part(1)], ctype="multipart/mixed; boundary=bb", api=False); return True
        if mode == "b-ctype":
            self.lock_free_multipart(bnd, [part(0), part(1)], ctype="text/plain; boundary=bb"); return True
        if mode == "b-quoted":
            self.lock_free_multipart("a b:c", [part(1), part(0)], ctype='Multipart/Mixed ; Boundary="a b:c";'); return True
        if mode == "b-dup":
            self.lock_free_multipart(bnd, [part(0), part(0)]); return True
        if mode == "b-path":
            self.lock_free_multipart(bnd, [part(0, rel="b-path/other")]); return True
        if mode == "b-sha":
            self.lock_free_multipart(bnd, [part(0, sha_="0" * 64), part(1)]); return True
        if mode == "b-noclose":
            self.lock_free_multipart(bnd, [part(0), part(1)], close=False); return True
        if mode == "b-fewer":
            self.lock_free_multipart(bnd, [part(1)]); return True
        if mode == "b-errbody":
            self.lock_free_multipart(bnd, [part(0, sha_=False, extra="X-OKDisk-Error: missing\r\n"), part(1)]); return True
        if mode == "b-code":
            self.lock_free_multipart(bnd, [part(0, body=b"", sha_=False, extra="X-OKDisk-Error: gone_away\r\n"),
                                           part(1, body=b"", sha_=False, extra="X-OKDisk-Error: too_large\r\n")]); return True
        if mode == "b-badcode":
            self.lock_free_multipart(bnd, [part(0, body=b"", sha_=False, extra="X-OKDisk-Error: Bad Code\r\n"), part(1)]); return True
        if mode == "b-toolarge":
            self.lock_free_multipart(bnd, [part(0, cl=(16 << 20) + 1)]); return True
        if mode == "b-lower":
            self.start_chunked("multipart/mixed; boundary=bb")
            self.chunk(b"--bb  \r\n")
            for i in (1, 0):
                self.chunk(("x-okdisk-index:%d\r\nx-okdisk-path:  %s\t\r\ncontent-length: 3\r\nx-content-sha256: %s\r\nx-other: 1\r\n\r\nabc" % (i, pesc(rels[i]), sha(b))).encode())
                self.chunk(b"\r\n--bb--" if i == 0 else b"\r\n--bb\r\n")
            self.end_chunked(); return True
        if mode == "b-lf":
            self.start_chunked("multipart/mixed; boundary=bb")
            self.chunk(b"--bb\n"); self.end_chunked(); return True
        if mode == "b-extra":
            self.start_chunked("multipart/mixed; boundary=bb")
            h, body = part(0)
            self.chunk(b"--bb\r\n" + h.encode() + b"\r\n" + body + b"\r\n--bb--\r\nX")
            self.end_chunked(); return True
        if mode == "b-stall":
            self.start_chunked("multipart/mixed; boundary=bb")
            h, body = part(0)
            self.chunk(b"--bb\r\n" + h.encode() + b"\r\n" + body + b"\r\n--bb\r\n")
            self.stall("batch"); return True
        if mode == "b-empty":
            self.lock_free_multipart(bnd, [part(1, body=b""), part(0, body=b"")]); return True
        self.viol("unknown batch fault " + mode)
        self.fail(400, "invalid")
        return True

class S(socketserver.ThreadingMixIn, http.server.HTTPServer):
    daemon_threads = True
    allow_reuse_address = False

srv = S(("127.0.0.1", 0), H)
print(srv.server_address[1], flush=True)
srv.serve_forever()
PYEOF

# ---- the driver --------------------------------------------------------------------------------
cat > "$W/driver.c" <<'CEOF'
#include "od_client.h"

#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

static int fails, checks, port;
static const char *dir;
static const char *LIB = "0123456789abcdef0123456789abcdef";
static const char *LIB2 = "fedcba9876543210fedcba9876543210";

#define CHECK(cond, ...) do { checks++; if (!(cond)) { fails++; fprintf(stderr, "FAIL line %d: %s: ", __LINE__, #cond); \
    fprintf(stderr, __VA_ARGS__); fprintf(stderr, "\n"); } } while (0)
#define EQ(expr, want) do { od_err e_ = (expr); checks++; if (e_ != (want)) { fails++; \
    fprintf(stderr, "FAIL line %d: %s = %s, want %s\n", __LINE__, #expr, od_strerror(e_), od_strerror(want)); } } while (0)

static long long now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec * 1000LL + ts.tv_nsec / 1000000;
}

static od_client *mk(const char *share, const char *lib, const char *role, unsigned stall)
{
    char uri[512];
    snprintf(uri, sizeof uri, "okdisk://127.0.0.1:%d/%s", port, share);
    od_config cfg = {uri, lib, role, stall, 0, 1};
    od_client *c = NULL;
    od_err e = od_open(&cfg, &c);
    if (e) {
        fprintf(stderr, "open %s: %s\n", uri, od_strerror(e));
        exit(2);
    }
    return c;
}

static int count_cb(void *arg, const char *rel, int64_t size, int64_t mtime)
{
    (void)rel, (void)size, (void)mtime;
    (*(int *)arg)++;
    return 0;
}

typedef struct {
    const char *want;
    int64_t size;
    int n, bad;
} walk_want;

static int walk_cb(void *arg, const char *rel, int64_t size, int64_t mtime)
{
    walk_want *w = arg;
    w->n++;
    if (strcmp(rel, w->want) || size != w->size || mtime != 1700000002)
        w->bad++;
    return 0;
}

typedef struct {
    int n, err_n, bad;
    od_err errs[256];
    size_t lens[256];
    int got[256];
    const char *const *rels;
    od_client *c;
    int stop_after;
} batch_rec;

static int batch_cb(void *arg, size_t i, const void *data, size_t len, od_err e)
{
    batch_rec *b = arg;
    b->n++;
    if (i >= 256 || b->got[i]++)
        b->bad++;
    else {
        b->errs[i] = e;
        b->lens[i] = len;
    }
    if (e)
        b->err_n++;
    if (!e && b->rels) { /* content is "data:" + rel */
        char want[300];
        snprintf(want, sizeof want, "data:%s", b->rels[i]);
        if (len != strlen(want) || memcmp(data, want, len))
            b->bad++;
    }
    if (e && data)
        b->bad++;
    return b->stop_after && b->n >= b->stop_after;
}

static void put_s(od_client *c, const char *rel, const char *s) { EQ(od_put_mem(c, rel, s, strlen(s)), OD_OK); }

/* ---- pure helpers ------------------------------------------------------------------------- */
static void test_rules(void)
{
    static const char *bad[] = {"host", "host/", "host:/a", ":8773/Photos", "me@host/Photos", "host:65536/P", "host:0/P",
                                "host/P/", "host/P//a", "host/P/..", "host/P/%2e", "host/P%2Fa", "host/P%5ca", "host/P%00",
                                "host/P?", "host/P#", "host/P/%ff", "host/P/%xz", "host/P/\\x", "host./P", "-h/P",
                                "h_x/P", "[::1/P", "[]/P", "[127.0.0.1]/P", "[::1]x/P", "a:b:1/P", "h%41/P", "host:+1/P",
                                "host:1x/P", "host/P/\x01", "host/P%09"};
    for (size_t i = 0; i < sizeof bad / sizeof *bad; i++) {
        char u[256];
        snprintf(u, sizeof u, "okdisk://%s", bad[i]);
        CHECK(od_uri_parse(u, NULL) < 0, "accepted %s", u);
    }
    CHECK(od_uri_parse("http://h/P", NULL) < 0, "scheme");
    od_uri u;
    CHECK(!od_uri_parse("okdisk://NAS/Photos/A%20B", &u) && !strcmp(u.host, "nas") && u.port == 8773 &&
          !strcmp(u.share, "Photos/A B") && !u.numeric, "nas");
    CHECK(!od_uri_parse("okdisk://nas:08773/Photos/A B", &u) && u.port == 8773 && !strcmp(u.share, "Photos/A B"), "spaces");
    CHECK(!od_uri_parse("okdisk://[::1]/Photos", &u) && !strcmp(u.host, "::1") && u.numeric, "v6");
    CHECK(!od_uri_parse("okdisk://[0:0::1]:9/P", &u) && !strcmp(u.host, "::1") && u.port == 9, "v6 canon");
    CHECK(!od_uri_parse("okdisk://[::ffff:127.0.0.1]:1/x", &u) && !strcmp(u.host, "127.0.0.1"), "v4 mapped");
    CHECK(!od_uri_parse("okdisk://127.0.0.1:65535/Photos/A%20%2B%20B", &u) && u.numeric && u.port == 65535 &&
          !strcmp(u.share, "Photos/A + B"), "numeric");
    CHECK(!od_uri_parse("okdisk://h/%C3%A9+", &u) && !strcmp(u.share, "\xc3\xa9+"), "utf8 share");

    od_client *c = NULL;
    od_config cfg = {"okdisk://nas/x", NULL, NULL, 0, 0, 1};
    EQ(od_open(&cfg, &c), OD_EINVAL);
    CHECK(c == NULL, "null on error");
    cfg.numeric_host_only = 0;
    EQ(od_open(&cfg, &c), OD_OK); /* no I/O, no DNS */
    EQ(od_online(c), OD_EINVAL);  /* no identity */
    od_close(c);
    cfg.library_id = "ABC";
    cfg.role = "working";
    EQ(od_open(&cfg, &c), OD_EINVAL);
    cfg.library_id = LIB;
    cfg.role = "other";
    EQ(od_open(&cfg, &c), OD_EINVAL);
    cfg.role = NULL;
    EQ(od_open(&cfg, &c), OD_EINVAL);

    static const char *good[] = {"a", "a/b c/d.DNG", ".okphotos/trash", ".okphotos/trash/2026-01-01/x", ".okphotos/probe-1",
                                 "\xc3\xa9t\xc3\xa9", "a+&;,/b", "..a", "a.."};
    static const char *badrel[] = {"", "/a", "a/", "a//b", "./a", "a/./b", "a/../b", "..", ".", ".okphotos",
                                   ".okphotos/root.json", ".okphotos/other", "a\\b", "a\x01", "a\x7f", "a\xc2\x85",
                                   "\xff", "\xc0\xaf", "\xed\xa0\x80"};
    for (size_t i = 0; i < sizeof good / sizeof *good; i++)
        CHECK(od_rel_valid(good[i]), "refused %s", good[i]);
    for (size_t i = 0; i < sizeof badrel / sizeof *badrel; i++)
        CHECK(!od_rel_valid(badrel[i]), "accepted rel #%zu", i);
    CHECK(od_is_part_name(".a.part-42") && od_is_part_name("d/.a.b.part-x0123abcd") && od_is_part_name(".a.part-0"),
          "part");
    CHECK(!od_is_part_name(".a.part-042") && !od_is_part_name("a.part-1") && !od_is_part_name("..part-1") &&
          !od_is_part_name(".a.part-") && !od_is_part_name(".a.part-xABCDEF01") && !od_is_part_name(".a.part--1") &&
          !od_is_part_name(".a.part-9223372036854775808"), "not part");

    uint8_t s[32];
    char hx[65];
    od_sha256("abc", 3, s);
    od_hex(s, hx);
    CHECK(!strcmp(hx, "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad"), "sha abc %s", hx);
    char *m = malloc(1000000);
    memset(m, 'a', 1000000);
    od_sha256(m, 1000000, s);
    od_hex(s, hx);
    CHECK(!strcmp(hx, "cdc76e5c9914fb9281a1c7e284d73e67f1809a48a497200e046d39ccc7112cd0"), "sha million %s", hx);
    free(m);
    CHECK(od_err_class(OD_EPROTO) == OD_CLASS_OFFLINE && od_err_class(OD_ESTALLED) == OD_CLASS_OFFLINE &&
          od_err_class(OD_EIO) == OD_CLASS_RETRYABLE && od_err_class(OD_ERENAME) == OD_CLASS_PERMANENT &&
          od_err_class(OD_OK) == OD_CLASS_NONE, "classes");
}

static void checkpoint(void)
{
    od_client *k = mk("Checkpoint", NULL, NULL, 0);
    EQ(od_check_dir(k), OD_OK);
    od_close(k);
}

/* ---- the fsx exerciseDisk sequence on one client, then identity and fd I/O --------------- */
static void test_main(void)
{
    od_client *c = mk("Photos/A%20%2B%20B", LIB, "working", 0);
    od_marker m;
    EQ(od_check_dir(c), OD_OK);
    EQ(od_online(c), OD_EMARKER_MISSING);
    EQ(od_marker_read(c, &m), OD_EMARKER_MISSING);
    EQ(od_init(c, &m), OD_OK);
    CHECK(!strcmp(m.library_id, LIB) && !strcmp(m.role, "working") && m.version == 1, "init marker");
    EQ(od_init(c, &m), OD_OK);
    CHECK(!strcmp(m.library_id, LIB) && strlen(m.created_at) == 20, "re-init marker %s", m.created_at);
    EQ(od_online(c), OD_OK);
    EQ(od_marker_read(c, &m), OD_OK);
    CHECK(!strcmp(m.format, "okphotos-root"), "format");

    const char *dir_ = "nested/sub", *file = "nested/sub/a + &.bin", *dest = "nested/sub/other.bin";
    EQ(od_mkdir(c, dir_), OD_OK);
    EQ(od_mkdir(c, dir_), OD_OK);
    size_t n = 320000;
    char *data = malloc(n);
    for (size_t i = 0; i < n; i++)
        data[i] = "12345"[i % 5];
    uint8_t want[32], got[32];
    od_sha256(data, n, want);
    EQ(od_put_mem(c, file, data, n), OD_OK);
    EQ(od_put_mem(c, file, "x", 1), OD_EEXIST);
    EQ(od_put_mem(c, "nested/sub/A + &.BIN", "x", 1), OD_EEXIST);
    EQ(od_put_mem(c, "nested/sub/.x.part-1", "x", 1), OD_EBADPATH);
    EQ(od_put_mem(c, "missing-dir/x", "x", 1), OD_ENOENT);
    EQ(od_put_mem(c, dest, NULL, 0), OD_OK);
    EQ(od_rename(c, file, dest), OD_EEXIST);
    EQ(od_rename(c, file, "nested/sub/.y.part-2"), OD_EBADPATH);
    EQ(od_remove(c, dest), OD_OK);
    EQ(od_remove(c, dest), OD_OK);
    EQ(od_remove(c, "nested"), OD_EBADPATH);

    char path[512];
    snprintf(path, sizeof path, "%s/get.bin", dir);
    int fd = open(path, O_RDWR | O_CREAT | O_TRUNC, 0600);
    int64_t size = 0;
    EQ(od_get_fd(c, file, fd, got, &size), OD_OK);
    CHECK(size == (int64_t)n && !memcmp(got, want, 32), "get_fd");
    char *back = malloc(n + 1);
    CHECK(pread(fd, back, n + 1, 0) == (ssize_t)n && !memcmp(back, data, n), "get_fd bytes");
    close(fd);
    void *mem = NULL;
    size_t mlen = 0;
    EQ(od_get_mem(c, file, n, &mem, &mlen, got), OD_OK);
    CHECK(mlen == n && !memcmp(mem, data, n) && !memcmp(got, want, 32), "get_mem");
    free(mem);
    EQ(od_get_mem(c, "nested/sub/none", 10, &mem, &mlen, NULL), OD_ENOENT);
    EQ(od_get_mem(c, "nested", 10, &mem, &mlen, NULL), OD_EBADPATH);
    EQ(od_get_mem(c, ".okphotos/root.json", 1 << 20, &mem, &mlen, NULL), OD_EBADPATH);
    EQ(od_hash(c, file, got, &size), OD_OK);
    CHECK(size == (int64_t)n && !memcmp(got, want, 32), "hash");
    EQ(od_verify(c, file, want, (int64_t)n), OD_OK);
    uint8_t zero[32] = {0};
    EQ(od_verify(c, file, zero, (int64_t)n), OD_EMISMATCH);
    EQ(od_verify(c, file, want, (int64_t)n + 1), OD_EMISMATCH);
    EQ(od_verify(c, "nested/sub/none", want, 1), OD_ENOENT);

    walk_want w = {file, (int64_t)n, 0, 0};
    EQ(od_walk(c, "", walk_cb, &w), OD_OK);
    CHECK(w.n == 1 && !w.bad, "walk root n=%d bad=%d", w.n, w.bad);
    w.n = w.bad = 0;
    EQ(od_walk(c, dir_, walk_cb, &w), OD_OK);
    CHECK(w.n == 1 && !w.bad, "walk dir");
    EQ(od_walk(c, "nested/none", walk_cb, &w), OD_ENOENT);
    EQ(od_walk(c, "../x", walk_cb, &w), OD_EBADPATH);

    int64_t sz = 0, mt = 0;
    od_stat_t st;
    EQ(od_stat_file(c, file, &sz, &mt), OD_OK);
    CHECK(sz == (int64_t)n && mt == 1700000001, "stat");
    EQ(od_stat(c, "nested", &st), OD_OK);
    CHECK(st.is_dir, "stat dir");
    EQ(od_stat_file(c, "nested", &sz, &mt), OD_EBADPATH);
    EQ(od_stat_file(c, "nested/zzz", &sz, &mt), OD_ENOENT);

    EQ(od_rename(c, file, dest), OD_OK);
    EQ(od_get_mem(c, file, n, &mem, &mlen, NULL), OD_ENOENT);
    EQ(od_rename(c, file, dest), OD_ENOENT);
    EQ(od_remove(c, dest), OD_OK);
    EQ(od_rmdir(c, dir_), OD_OK);
    EQ(od_rmdir(c, "nested"), OD_OK);
    checkpoint(); /* everything above ran on one reused connection */
    EQ(od_get_mem(c, "fd/none", 1, &mem, &mlen, NULL), OD_ENOENT);
    EQ(od_put_mem(c, "fd/none", "x", 1), OD_ENOENT);
    EQ(od_mkdir(c, "tl"), OD_OK);
    put_s(c, "tl/x", "0123456789");
    EQ(od_get_mem(c, "tl/x", 9, &mem, &mlen, NULL), OD_ETOOLARGE);
    CHECK(mem == NULL, "no buffer on error");

    /* fd uploads: exact size only, nothing published otherwise */
    EQ(od_mkdir(c, "fd"), OD_OK);
    snprintf(path, sizeof path, "%s/src.bin", dir);
    fd = open(path, O_RDWR | O_CREAT | O_TRUNC, 0600);
    for (size_t i = 0; i < n; i++)
        data[i] = (char)(i * 131 + (i >> 9));
    CHECK(write(fd, data, n) == (ssize_t)n, "write src");
    od_sha256(data, n, want);
    lseek(fd, 0, SEEK_SET);
    EQ(od_put_fd(c, "fd/a", fd, (int64_t)n), OD_OK);
    lseek(fd, 0, SEEK_SET);
    EQ(od_put_fd(c, "fd/long", fd, (int64_t)n + 1), OD_ESHORTWRITE);
    lseek(fd, 0, SEEK_SET);
    EQ(od_put_fd(c, "fd/short", fd, (int64_t)n - 1), OD_ESHORTWRITE);
    lseek(fd, 0, SEEK_SET);
    EQ(od_put_fd(c, "fd/zero", fd, 0), OD_ESHORTWRITE);
    lseek(fd, 0, SEEK_SET);
    EQ(od_put_fd(c, "fd/half", fd, 3), OD_ESHORTWRITE);
    EQ(od_put_fd(c, "fd/badfd", 9999, 3), OD_ELOCAL);
    CHECK(od_last_errno(c) == EBADF, "errno %d", od_last_errno(c));
    close(fd);
    EQ(od_stat_file(c, "fd/long", &sz, &mt), OD_ENOENT);
    EQ(od_stat_file(c, "fd/short", &sz, &mt), OD_ENOENT);
    EQ(od_stat_file(c, "fd/zero", &sz, &mt), OD_ENOENT);
    EQ(od_stat_file(c, "fd/half", &sz, &mt), OD_ENOENT);
    EQ(od_verify(c, "fd/a", want, (int64_t)n), OD_OK);
    EQ(od_get_fd(c, "fd/a", -1, NULL, NULL), OD_EINVAL);
    snprintf(path, sizeof path, "%s/ro.bin", dir);
    close(open(path, O_CREAT | O_WRONLY, 0600));
    fd = open(path, O_RDONLY);
    EQ(od_get_fd(c, "fd/a", fd, NULL, NULL), OD_ELOCAL);
    close(fd);

    /* batch: directory form, special names, a missing item, arrival order differs */
    EQ(od_mkdir(c, "b/x y"), OD_OK);
    const char *rels[] = {"b/x y/1.jpg", "b/x y/a + &;,\xc3\xa9.jpg", "b/x y/none.jpg", "b/x y/3$=@:.jpg", "b/x y/empty"};
    for (int i = 0; i < 5; i++)
        if (i != 2 && i != 4) {
            char v[300];
            snprintf(v, sizeof v, "data:%s", rels[i]);
            put_s(c, rels[i], v);
        }
    EQ(od_put_mem(c, rels[4], "", 0), OD_OK);
    batch_rec br;
    memset(&br, 0, sizeof br);
    EQ(od_batch(c, rels, 4, batch_cb, &br), OD_OK);
    br.rels = NULL;
    CHECK(br.n == 4 && br.err_n == 1 && br.errs[2] == OD_ENOENT && !br.bad && br.lens[0] == 5 + strlen(rels[0]),
          "batch n=%d err=%d bad=%d", br.n, br.err_n, br.bad);
    memset(&br, 0, sizeof br);
    br.rels = rels;
    const char *one[] = {rels[0]};
    EQ(od_batch(c, one, 1, batch_cb, &br), OD_OK);
    CHECK(br.n == 1 && !br.bad, "batch one");
    memset(&br, 0, sizeof br);
    const char *mixed[] = {rels[4], "fd/a"};
    EQ(od_batch(c, mixed, 2, batch_cb, &br), OD_OK);
    CHECK(br.n == 2 && br.lens[0] == 0 && br.lens[1] == n && !br.err_n, "batch mixed");
    memset(&br, 0, sizeof br);
    br.stop_after = 1;
    EQ(od_batch(c, rels, 4, batch_cb, &br), OD_ESTOPPED);
    CHECK(br.n == 1, "batch stop");
    const char *badb[] = {"ok", "../x"};
    EQ(od_batch(c, badb, 2, batch_cb, &br), OD_EBADPATH);
    EQ(od_batch(c, NULL, 0, batch_cb, &br), OD_OK);

    /* chunks of 128 */
    static char names[130][32];
    const char *many[130];
    EQ(od_mkdir(c, "many"), OD_OK);
    for (int i = 0; i < 130; i++) {
        snprintf(names[i], sizeof names[i], "many/%03d", i);
        many[i] = names[i];
        if (i % 3 == 0) {
            char v[300];
            snprintf(v, sizeof v, "data:%s", many[i]);
            put_s(c, many[i], v);
        }
    }
    memset(&br, 0, sizeof br);
    EQ(od_batch(c, many, 130, batch_cb, &br), OD_OK);
    CHECK(br.n == 130 && br.err_n == 130 - 44 && !br.bad, "batch 130 n=%d err=%d bad=%d", br.n, br.err_n, br.bad);

    od_close(c);
    free(data);
    free(back);
}

typedef struct {
    od_client *c;
    od_err e;
} reent;

static int reent_cb(void *arg, const char *rel, int64_t size, int64_t mtime)
{
    reent *r = arg;
    od_stat_t st;
    (void)rel, (void)size, (void)mtime;
    r->e = od_stat(r->c, "fd/a", &st);
    return 0;
}

static void test_identity(void)
{
    od_client *c = mk("Photos/A%20%2B%20B", LIB, "working", 0);
    od_client *other = mk("Photos/A%20%2B%20B", LIB2, "working", 0);
    od_client *role = mk("Photos/A%20%2B%20B", LIB, "backup", 0);
    od_marker m;
    EQ(od_init(other, &m), OD_EFOREIGN);
    CHECK(!strcmp(m.library_id, LIB), "foreign marker returned");
    EQ(od_online(other), OD_EFOREIGN);
    EQ(od_online(role), OD_EFOREIGN);
    EQ(od_remove(other, "missing"), OD_EOFFLINE); /* server guard: never "already removed" */
    EQ(od_stat_file(role, "fd/a", NULL, NULL), OD_EOFFLINE);
    EQ(od_put_mem(other, "fd/new", "x", 1), OD_EOFFLINE);

    reent r = {c, OD_OK};
    EQ(od_walk(c, "fd", reent_cb, &r), OD_OK);
    EQ(r.e, OD_EBUSY);
    od_cancel(c); /* nothing in flight: later calls are not affected */
    EQ(od_online(c), OD_OK);

    od_client *f = mk("Foreign", LIB, "working", 0);
    EQ(od_online(f), OD_EFOREIGN);
    EQ(od_marker_read(f, &m), OD_OK);
    CHECK(!strcmp(m.library_id, "ffffffffffffffffffffffffffffffff") && !strcmp(m.created_at, "2026-01-02T03:04:05Z"),
          "foreign marker");
    EQ(od_init(f, &m), OD_EFOREIGN);
    od_close(f);
    f = mk("BadMarker", LIB, "working", 0);
    EQ(od_online(f), OD_EOFFLINE);
    EQ(od_init(f, &m), OD_EOFFLINE);
    od_close(f);
    f = mk("BadTime", LIB, "working", 0);
    EQ(od_online(f), OD_EOFFLINE);
    od_close(f);
    f = mk("BigMarker", LIB, "working", 0);
    EQ(od_online(f), OD_EPROTO);
    od_close(f);
    f = mk("Missing", NULL, NULL, 0);
    EQ(od_check_dir(f), OD_ENOENT);
    od_close(f);
    f = mk("File", NULL, NULL, 0);
    EQ(od_check_dir(f), OD_ENOTDIR);
    EQ(od_marker_read(f, &m), OD_EMARKER_MISSING);
    EQ(od_stat(f, "x", NULL), OD_EINVAL);
    od_close(f);
    f = mk("RO", LIB, "working", 0);
    EQ(od_put_mem(f, "x", "x", 1), OD_EROFS);
    EQ(od_init(f, &m), OD_EROFS);
    od_close(f);

    /* previews: replace creates the parent once, then replaces in place */
    od_client *p = mk("Previews", LIB, "previews", 0);
    EQ(od_init(p, &m), OD_OK);
    char rel[128];
    snprintf(rel, sizeof rel, "thumbnails/ab/ab%062d.jpg", 0);
    EQ(od_replace_mem(p, rel, "one", 3), OD_OK);
    EQ(od_replace_mem(p, rel, "second", 6), OD_OK);
    void *mem;
    size_t len;
    EQ(od_get_mem(p, rel, 100, &mem, &len, NULL), OD_OK);
    CHECK(len == 6 && !memcmp(mem, "second", 6), "replaced");
    free(mem);
    EQ(od_replace_mem(c, rel, "x", 1), OD_EBADPATH);  /* not a previews root */
    EQ(od_replace_mem(p, "thumbnails/ab/cd.jpg", "x", 1), OD_EBADPATH);
    snprintf(rel, sizeof rel, "thumbnails/cd/ab%062d.jpg", 0);
    EQ(od_replace_mem(p, rel, "x", 1), OD_EBADPATH);
    od_close(p);

    /* an older server: batch "invalid" falls back to single verified reads */
    od_client *o = mk("Old", LIB, "working", 0);
    EQ(od_init(o, &m), OD_OK);
    EQ(od_mkdir(o, "d"), OD_OK);
    const char *rels[] = {"d/a", "d/b", "d/c"};
    put_s(o, "d/a", "data:d/a");
    put_s(o, "d/c", "data:d/c");
    batch_rec br;
    memset(&br, 0, sizeof br);
    br.rels = rels;
    EQ(od_batch(o, rels, 3, batch_cb, &br), OD_OK);
    CHECK(br.n == 3 && br.err_n == 1 && br.errs[1] == OD_ENOENT && !br.bad, "fallback n=%d bad=%d", br.n, br.bad);
    od_close(o);
    od_close(c);
    od_close(other);
    od_close(role);
}

/* ---- faults ------------------------------------------------------------------------------ */
static od_err get(od_client *c, const char *rel)
{
    void *m = NULL;
    size_t n;
    od_err e = od_get_mem(c, rel, 1 << 20, &m, &n, NULL);
    free(m);
    return e;
}

static od_err walk_n(od_client *c, const char *rel, int *n)
{
    *n = 0;
    return od_walk(c, rel, count_cb, n);
}

static void test_faults(void)
{
    od_client *c = mk("Faults", LIB, "working", 0);
    EQ(get(c, "badsha"), OD_EMISMATCH);
    EQ(get(c, "nosha"), OD_EPROTO);
    EQ(get(c, "upsha"), OD_EPROTO);
    EQ(get(c, "twosha"), OD_OK); /* Header.Get: the first value */
    EQ(get(c, "chunked"), OD_EPROTO);
    EQ(get(c, "short"), OD_ESHORTREAD);
    EQ(get(c, "noapi"), OD_EPROTO);
    EQ(get(c, "dupapi"), OD_EPROTO);
    EQ(get(c, "redirect"), OD_EPROTO);
    EQ(get(c, "redirect-noapi"), OD_EPROTO);
    EQ(od_remove(c, "redirect"), OD_OK); /* POST is routed normally: missing is success */
    EQ(get(c, "created"), OD_EPROTO);
    EQ(get(c, "badjson"), OD_EPROTO);
    EQ(get(c, "weird"), OD_EPROTO);
    EQ(get(c, "bigerror"), OD_EPROTO);
    EQ(get(c, "code-missing"), OD_ENOENT);
    EQ(get(c, "code-upper"), OD_ENOENT);
    EQ(get(c, "code-offline"), OD_EOFFLINE);
    EQ(get(c, "code-exists"), OD_EEXIST);
    EQ(get(c, "code-invalid"), OD_EBADPATH);
    EQ(get(c, "code-readonly"), OD_EROFS);
    EQ(get(c, "code-corrupt"), OD_EMISMATCH);
    EQ(get(c, "code-io"), OD_EIO);
    EQ(get(c, "code-too_large"), OD_EPROTO); /* batch-only code */
    EQ(od_rename(c, "rename-io", "x"), OD_ERENAME);
    EQ(get(c, "close"), OD_EOFFLINE);

    char path[512];
    snprintf(path, sizeof path, "%s/big.bin", dir);
    int fd = open(path, O_RDWR | O_CREAT | O_TRUNC, 0600);
    uint8_t sha[32], sha2[32];
    int64_t size;
    EQ(od_get_fd(c, "big", fd, sha, &size), OD_OK);
    char *b = malloc(4 << 20);
    CHECK(size == 4 << 20 && pread(fd, b, 4 << 20, 0) == 4 << 20, "big size");
    od_sha256(b, 4 << 20, sha2);
    CHECK(!memcmp(sha, sha2, 32), "big sha");
    free(b);
    close(fd);

    od_stat_t st;
    EQ(od_stat(c, "stat-nodir", &st), OD_EPROTO);
    EQ(od_stat(c, "stat-float", &st), OD_EPROTO);
    EQ(od_stat(c, "stat-neg", &st), OD_EPROTO);
    EQ(od_stat(c, "stat-trailing", &st), OD_EPROTO);
    EQ(od_stat(c, "stat-null", &st), OD_EPROTO);
    EQ(od_stat(c, "stat-str", &st), OD_EPROTO);
    EQ(od_stat(c, "stat-dir", &st), OD_OK);
    CHECK(st.is_dir && st.mtime == 5, "stat-dir");
    EQ(od_stat_file(c, "stat-dir", NULL, NULL), OD_EBADPATH);
    EQ(od_stat(c, "stat-caps", &st), OD_OK);
    CHECK(st.size == 7 && st.mtime == 9 && !st.is_dir, "case-insensitive keys");
    EQ(od_stat(c, "stat-esc", &st), OD_OK);
    CHECK(st.size == 4 && st.mtime == -3, "escaped key");
    EQ(od_hash(c, "hash-ok", sha, &size), OD_OK);
    od_sha256("abc", 3, sha2);
    CHECK(size == 3 && !memcmp(sha, sha2, 32), "hash-ok");
    EQ(od_hash(c, "hash-upper", sha, &size), OD_EPROTO);
    EQ(od_hash(c, "hash-nosize", sha, &size), OD_EPROTO);

    int n;
    EQ(walk_n(c, "walk-partial", &n), OD_ESHORTREAD);
    CHECK(n == 1, "partial delivered %d", n);
    EQ(walk_n(c, "walk-unsafe", &n), OD_EPROTO);
    CHECK(n == 0, "unsafe callback");
    EQ(walk_n(c, "walk-afterdone", &n), OD_EPROTO);
    EQ(walk_n(c, "walk-outside", &n), OD_EPROTO);
    EQ(walk_n(c, "walk-prefix", &n), OD_EPROTO);
    EQ(walk_n(c, "walk-donepath", &n), OD_EPROTO);
    EQ(walk_n(c, "walk-badutf8", &n), OD_EPROTO);
    EQ(walk_n(c, "walk-ctrl", &n), OD_EPROTO);
    EQ(walk_n(c, "walk-crlf", &n), OD_OK);
    CHECK(n == 2, "crlf %d", n);
    EQ(walk_n(c, "walk-long", &n), OD_ESHORTREAD);
    EQ(walk_n(c, "walk-neg", &n), OD_EPROTO);
    EQ(walk_n(c, "walk-float", &n), OD_EPROTO);
    EQ(walk_n(c, "walk-marker", &n), OD_OK); /* only a root walk skips .okphotos */
    CHECK(n == 1, "walk-marker %d", n);
    EQ(walk_n(c, "walk-null", &n), OD_EPROTO);
    EQ(od_put_mem(c, "put-early", "", 0), OD_EEXIST);
    char *big = calloc(1, 8 << 20);
    od_err pe = od_put_mem(c, "put-early", big, 8 << 20);
    CHECK(pe == OD_EEXIST || pe == OD_EOFFLINE, "early reject: %s", od_strerror(pe));
    free(big);
    EQ(get(c, "twosha"), OD_OK); /* the client recovers after an aborted upload */

    /* batch faults */
    struct {
        const char *mode;
        od_err want;
        int delivered;
    } bf[] = {
        {"b-noapi", OD_EPROTO, 0}, {"b-ctype", OD_EPROTO, 0}, {"b-quoted", OD_OK, 2}, {"b-dup", OD_EPROTO, 1},
        {"b-path", OD_EPROTO, 0}, {"b-sha", OD_EMISMATCH, 0}, {"b-noclose", OD_ESHORTREAD, 2}, {"b-fewer", OD_EPROTO, 1},
        {"b-errbody", OD_EPROTO, 0}, {"b-code", OD_OK, 2}, {"b-badcode", OD_EPROTO, 0}, {"b-toolarge", OD_EPROTO, 0},
        {"b-lower", OD_OK, 2}, {"b-lf", OD_EPROTO, 0}, {"b-extra", OD_EPROTO, 1}, {"b-empty", OD_OK, 2},
    };
    for (size_t i = 0; i < sizeof bf / sizeof *bf; i++) {
        char r0[64], r1[64];
        snprintf(r0, sizeof r0, "%s/a", bf[i].mode);
        snprintf(r1, sizeof r1, "%s/b", bf[i].mode);
        const char *rels[] = {r0, r1};
        batch_rec br;
        memset(&br, 0, sizeof br);
        od_err e = od_batch(c, rels, 2, batch_cb, &br);
        checks++;
        if (e != bf[i].want || br.n != bf[i].delivered || br.bad) {
            fails++;
            fprintf(stderr, "FAIL batch %s: %s (%s) delivered %d bad %d\n", bf[i].mode, od_strerror(e), od_last_detail(c),
                    br.n, br.bad);
        }
        if (!strcmp(bf[i].mode, "b-code"))
            CHECK(br.errs[0] == OD_EREMOTE && br.errs[1] == OD_ETOOLARGE, "codes");
    }
    od_close(c);
}

typedef struct {
    od_client *c;
    od_err e;
    long long ms;
    const char *rel;
} bg;

static void *bg_get(void *arg)
{
    bg *b = arg;
    long long t = now_ms();
    b->e = get(b->c, b->rel);
    b->ms = now_ms() - t;
    return NULL;
}

static void test_time(void)
{
    /* stall: no progress for stall_ms */
    od_client *c = mk("Faults", LIB, "working", 400);
    long long t = now_ms();
    EQ(get(c, "stall"), OD_ESTALLED);
    long long el = now_ms() - t;
    CHECK(el >= 350 && el < 3000, "stall took %lld ms", el);
    t = now_ms();
    EQ(get(c, "stallbody"), OD_ESTALLED);
    CHECK(now_ms() - t < 3000, "stallbody");
    int n;
    EQ(walk_n(c, "walk-stall", &n), OD_ESTALLED);
    CHECK(n == 1, "walk-stall delivered %d", n);
    const char *rels[] = {"b-stall/a", "b-stall/b"};
    batch_rec br;
    memset(&br, 0, sizeof br);
    EQ(od_batch(c, rels, 2, batch_cb, &br), OD_ESTALLED);
    CHECK(br.n == 1, "batch stall delivered %d", br.n);
    EQ(get(c, "twosha"), OD_OK);
    od_close(c);

    /* cancel from another thread: prompt, connection closed, client reusable */
    c = mk("Faults", LIB2, "working", 30000);
    bg b = {c, OD_OK, 0, "stall"};
    pthread_t th;
    pthread_create(&th, NULL, bg_get, &b);
    usleep(300000);
    t = now_ms();
    od_cancel(c);
    pthread_join(th, NULL);
    EQ(b.e, OD_ECANCELED);
    CHECK(now_ms() - t < 1000, "cancel took %lld ms", now_ms() - t);
    EQ(get(c, "twosha"), OD_OK);

    /* concurrent calls on one client serialize */
    bg b1 = {c, OD_EIO, 0, "twosha"}, b2 = {c, OD_EIO, 0, "big"};
    pthread_t t1, t2;
    pthread_create(&t1, NULL, bg_get, &b1);
    pthread_create(&t2, NULL, bg_get, &b2);
    pthread_join(t1, NULL);
    pthread_join(t2, NULL);
    EQ(b1.e, OD_OK);
    EQ(b2.e, OD_ETOOLARGE); /* > the 1 MiB get() limit */
    od_close(c);

    /* nothing listens: offline, fast */
    char uri[128];
    snprintf(uri, sizeof uri, "okdisk://127.0.0.1:1/P");
    od_config cfg = {uri, LIB, "working", 2000, 0, 1};
    EQ(od_open(&cfg, &c), OD_OK);
    t = now_ms();
    EQ(od_online(c), OD_EOFFLINE);
    EQ(od_check_dir(c), OD_EOFFLINE);
    CHECK(now_ms() - t < 2000, "refused");
    od_close(c);
}

int main(int argc, char **argv)
{
    if (argc != 3)
        return 2;
    port = atoi(argv[1]);
    dir = argv[2];
    test_rules();
    test_main();
    test_identity();
    test_faults();
    test_time();
    printf("okdisk driver: %d checks, %d failures\n", checks, fails);
    return fails ? 1 : 0;
}
CEOF

# ---- build -------------------------------------------------------------------------------------
CC=${CC:-cc}
if [ "$(uname -s)" = Darwin ]; then
  PLAT_FLAGS="-D_DARWIN_C_SOURCE"
  NO_TRUNC=
else
  PLAT_FLAGS="-D_GNU_SOURCE -D_FILE_OFFSET_BITS=64"
  NO_TRUNC="-Wno-format-truncation"
fi
FLAGS="-std=c11 $PLAT_FLAGS -Wall -Wextra -Wpedantic -Wshadow -Werror -pthread -Inative"
for f in native/od_util.c native/od_http.c native/od_ops.c native/od_batch.c; do
  # shellcheck disable=SC2086
  $CC $FLAGS -O2 $CURL_CFLAGS -c "$f" -o "$W/$(basename "$f" .c).o" || die "warnings or errors in $f"
done
SAN=${OKDISK_SAN:-"-fsanitize=address,undefined -fno-omit-frame-pointer"} # OKDISK_SAN=-fsanitize=thread for TSan
echo 'int main(void){return 0;}' > "$W/san.c"
# shellcheck disable=SC2086
$CC $SAN "$W/san.c" -o "$W/san" 2>/dev/null && "$W/san" 2>/dev/null || SAN=
# shellcheck disable=SC2086
$CC $FLAGS $NO_TRUNC -O1 -g $SAN $CURL_CFLAGS native/od_util.c native/od_http.c native/od_ops.c native/od_batch.c "$W/driver.c" \
  -o "$W/driver" $CURL_LIBS || die "cannot build the driver"

# ---- run ---------------------------------------------------------------------------------------
: > "$W/log"
python3 -I "$W/fixture.py" "$W/log" > "$W/port" 2> "$W/fixture.err" &
FIX=$!
i=0
while [ ! -s "$W/port" ]; do
  i=$((i + 1)); [ $i -gt 200 ] && die "fixture did not start: $(cat "$W/fixture.err")"
  sleep 0.05
done
PORT=$(head -1 "$W/port")
mkdir -p "$W/tmp"
FAILS=0
# Proxies in the environment must be ignored: these would make every request fail.
ASAN_OPTS=detect_leaks=1
[ "$(uname -s)" = Darwin ] && ASAN_OPTS=detect_leaks=0
env http_proxy=http://127.0.0.1:9 HTTP_PROXY=http://127.0.0.1:9 all_proxy=http://127.0.0.1:9 ALL_PROXY=http://127.0.0.1:9 \
  no_proxy= NO_PROXY= ASAN_OPTIONS="$ASAN_OPTS" UBSAN_OPTIONS=halt_on_error=1:print_stacktrace=1 \
  "$W/driver" "$PORT" "$W/tmp" || FAILS=$((FAILS + 1))

fail() { echo "FAIL: $*" >&2; FAILS=$((FAILS + 1)); }
grep -q violation "$W/log" && fail "fixture saw protocol violations: $(grep violation "$W/log" | head -5)"
[ -s "$W/fixture.err" ] && fail "fixture errors: $(tail -5 "$W/fixture.err")"
grep -q '"rel": "redirected"\|/redirected' "$W/log" && fail "a redirect was followed"
# One reused connection for the whole main sequence (before the checkpoint).
ports=$(python3 -I - "$W/log" <<'PYEOF'
import json, sys
ports = set()
for line in open(sys.argv[1]):
    r = json.loads(line)
    if r.get("share") == "Checkpoint":
        break
    if r.get("share") == "Photos/A + B" and "op" in r:
        ports.add(r["port"])
print(len(ports))
PYEOF
)
[ "$ports" = 1 ] || fail "main sequence used $ports connections, want 1"
grep -q 'root=Photos%2FA+%2B+B' "$W/log" || fail "root not query-escaped like url.Values"
grep '"event": "batch"' "$W/log" | grep -A1 '"size": 128, "form": "directory"' | grep -q '"size": 2, "form": "paths"' ||
  fail "batch of 130 not sent as 128 + 2"
grep -q '"share": "Photos/A + B", "size": 4, "form": "directory"' "$W/log" || fail "compact directory batch form not used"
grep -q '"event": "closed", "tag": "file-fedc"' "$W/log" || fail "cancel did not close the stalled connection"
grep -q '"event": "short-body", "op": "put", "rel": "fd/long"' "$W/log" || fail "short upload not cut off"
grep -q '"op": "put", .*"rel": "fd/zero"' "$W/log" && fail "size-0 upload with extra source bytes was sent"

if [ "$FAILS" -eq 0 ]; then
  echo "okdisk_client.sh: ok${SAN:+ ($SAN)}"
  exit 0
fi
echo "okdisk_client.sh: $FAILS failure(s)" >&2
exit 1
