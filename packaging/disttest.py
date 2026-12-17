#!/usr/bin/env python3
"""packaging/disttest.py - Go-free HTTP & fixture helper for `make test-dist`.

  disttest.py fixture DIR --ctl PATH
      Write DIR/DCIM/100TEST/L1000001.DNG (synthetic Leica Q2 DNG with embedded JPEG preview).

  disttest.py check --base URL --roots DIR --source DIR --version V
      Check /api/status, GET / readiness without guard, guard refusal without X-OKPhotos,
      PUT /api/storage/roots, scan + import of the synthetic DNG, metadata (model + embedded),
      and /img/embedded, /img/thumb, /img/preview JPEG responses.
"""
import argparse
import json
import os
import struct
import subprocess
import sys
import tempfile
import time
import urllib.error
import urllib.request


def le16(*vals):
    return b"".join(struct.pack("<H", v) for v in vals)


def le32(*vals):
    return b"".join(struct.pack("<I", v) for v in vals)


def make_ifd_entry(tag, typ, count, val=None, ref=None):
    return {"tag": tag, "typ": typ, "count": count, "val": val, "ref": ref}


def build_fixture_dng(preview_jpg):
    pw, ph, rw, rh = 192, 128, 64, 48
    raw_data = bytes((i * 7) & 0xFF for i in range(rw * rh * 14 // 8))

    ifd_off = [0, 0, 0, 0]
    preview_off = 0
    raw_off = 0

    ifd0 = [
        make_ifd_entry(0x00FE, 4, 1, le32(1)),
        make_ifd_entry(0x010F, 2, len(b"OKTEST CAMERA AG\0"), b"OKTEST CAMERA AG\0"),
        make_ifd_entry(0x0110, 2, len(b"LEICA Q2\0"), b"LEICA Q2\0"),
        make_ifd_entry(0x0112, 3, 1, le16(1)),
        make_ifd_entry(0x014A, 4, 2, None),  # SubIFDs, filled below
        make_ifd_entry(0x8769, 4, 1, None, ref=lambda: ifd_off[3]),
        make_ifd_entry(0xC612, 1, 4, bytes([1, 4, 0, 0])),
    ]
    raw_ifd = [
        make_ifd_entry(0x00FE, 4, 1, le32(0)),
        make_ifd_entry(0x0100, 4, 1, le32(rw)),
        make_ifd_entry(0x0101, 4, 1, le32(rh)),
        make_ifd_entry(0x0102, 3, 1, le16(14)),
        make_ifd_entry(0x0103, 3, 1, le16(1)),
        make_ifd_entry(0x0106, 3, 1, le16(32803)),
        make_ifd_entry(0x0111, 4, 1, None, ref=lambda: raw_off),
        make_ifd_entry(0x0115, 3, 1, le16(1)),
        make_ifd_entry(0x0116, 4, 1, le32(rh)),
        make_ifd_entry(0x0117, 4, 1, le32(len(raw_data))),
        make_ifd_entry(0x828D, 3, 2, le16(2, 2)),
        make_ifd_entry(0x828E, 1, 4, bytes([0, 1, 1, 2])),
        make_ifd_entry(0xC61D, 3, 1, le16(16383)),
    ]
    prev_ifd = [
        make_ifd_entry(0x00FE, 4, 1, le32(1)),
        make_ifd_entry(0x0100, 4, 1, le32(pw)),
        make_ifd_entry(0x0101, 4, 1, le32(ph)),
        make_ifd_entry(0x0103, 3, 1, le16(7)),
        make_ifd_entry(0x0111, 4, 1, None, ref=lambda: preview_off),
        make_ifd_entry(0x0117, 4, 1, le32(len(preview_jpg))),
    ]
    exif_ifd = [
        make_ifd_entry(0x829A, 5, 1, le32(1, 250)),
        make_ifd_entry(0x829D, 5, 1, le32(17, 10)),
        make_ifd_entry(0x8827, 3, 1, le16(400)),
        make_ifd_entry(0x9003, 2, len(b"2026:01:02 03:04:05\0"), b"2026:01:02 03:04:05\0"),
        make_ifd_entry(0x920A, 5, 1, le32(28, 1)),
    ]
    ifds = [ifd0, raw_ifd, prev_ifd, exif_ifd]

    off = 8
    for i, d in enumerate(ifds):
        ifd_off[i] = off
        off += 2 + 12 * len(d) + 4
    ext_off = {}
    for i, d in enumerate(ifds):
        for j, e in enumerate(d):
            size = 8 if e["tag"] == 0x014A else (len(e["val"]) if e["val"] is not None else 4)
            if size > 4:
                ext_off[(i, j)] = off
                off += (size + 1) & ~1
    preview_off = off
    off += len(preview_jpg)
    raw_off = off
    off += len(raw_data)

    out = bytearray(off)
    out[0:4] = b"II\x2a\x00"
    struct.pack_into("<I", out, 4, ifd_off[0])
    for i, d in enumerate(ifds):
        base = ifd_off[i]
        struct.pack_into("<H", out, base, len(d))
        for j, e in enumerate(d):
            pos = base + 2 + 12 * j
            struct.pack_into("<HHI", out, pos, e["tag"], e["typ"], e["count"])
            val = le32(ifd_off[1], ifd_off[2]) if e["tag"] == 0x014A else (le32(e["ref"]()) if e["ref"] else e["val"])
            if (i, j) in ext_off:
                at = ext_off[(i, j)]
                struct.pack_into("<I", out, pos + 8, at)
                out[at : at + len(val)] = val
            else:
                out[pos + 8 : pos + 8 + len(val)] = val
    out[preview_off : preview_off + len(preview_jpg)] = preview_jpg
    out[raw_off : raw_off + len(raw_data)] = raw_data
    return bytes(out)


def cmd_fixture(dest_dir, ctl_path):
    with tempfile.NamedTemporaryFile(suffix=".jpg", delete=False) as tf:
        jpg_path = tf.name
    try:
        subprocess.run(
            [ctl_path, "export", "synthetic:192x128", "--out", jpg_path, "--quality", "90", "--metadata", "none"],
            check=True,
            stdout=subprocess.DEVNULL,
        )
        with open(jpg_path, "rb") as fh:
            preview = fh.read()
    finally:
        if os.path.exists(jpg_path):
            os.unlink(jpg_path)
    dng = build_fixture_dng(preview)
    sub = os.path.join(dest_dir, "DCIM", "100TEST")
    os.makedirs(sub, exist_ok=True)
    with open(os.path.join(sub, "L1000001.DNG"), "wb") as fh:
        fh.write(dng)


class Client:
    def __init__(self, base):
        self.base = base.rstrip("/")
        self.opener = urllib.request.build_opener(urllib.request.ProxyHandler({}))

    def do(self, method, path, body=None, guard=True):
        headers = {}
        data = None
        if body is not None:
            data = json.dumps(body).encode("utf-8")
            headers["Content-Type"] = "application/json"
        if guard:
            headers["X-OKPhotos"] = "1"
        req = urllib.request.Request(self.base + path, data=data, headers=headers, method=method)
        try:
            with self.opener.open(req, timeout=60) as resp:
                return resp.status, dict(resp.headers.items()), resp.read()
        except urllib.error.HTTPError as e:
            return e.code, dict(e.headers.items()), e.read()

    def json(self, method, path, body=None, want=200):
        code, _, raw = self.do(method, path, body, guard=True)
        if code != want:
            raise RuntimeError(f"{method} {path}: status {code}, want {want}: {raw.decode('utf-8', 'replace')}")
        return json.loads(raw.decode("utf-8"))

    def wait_job(self, jid, limit=120):
        end = time.monotonic() + limit
        while time.monotonic() < end:
            m = self.json("GET", f"/api/jobs/{jid}", want=200)
            j = m.get("job", {})
            st = j.get("state")
            if st == "done":
                return j.get("result") or {}
            if st in ("failed", "cancelled", "interrupted"):
                raise RuntimeError(f"job {jid} ended {st}: {j.get('error')}")
            time.sleep(0.1)
        raise RuntimeError(f"job {jid} did not end within {limit}s")

    def check_jpeg(self, path):
        code, headers, raw = self.do("GET", path, guard=True)
        ctype = next((v for k, v in headers.items() if k.lower() == "content-type"), "")
        if code != 200 or ctype != "image/jpeg" or len(raw) < 4 or raw[:2] != b"\xff\xd8" or raw[-2:] != b"\xff\xd9":
            raise RuntimeError(f"GET {path}: status {code}, type {ctype!r}, {len(raw)} bytes: {raw[:200]!r}")
        print(f"disttest: {path}: {len(raw)}-byte JPEG")


def cmd_check(base, roots_dir, source_dir, version):
    c = Client(base)
    st = c.json("GET", "/api/status", want=200)
    if st.get("app") != "okphotos" or st.get("version") != version:
        raise RuntimeError(f"status: app {st.get('app')} version {st.get('version')}, want okphotos {version}")
    print(f"disttest: status: okphotos {st.get('version')}, api {st.get('api')}, pid {st.get('pid')}, core {st.get('core')}")

    code, _, _ = c.do("GET", "/", guard=False)
    if code != 200:
        raise RuntimeError(f"GET / without guard header: status {code} (want 200)")
    code, _, raw = c.do("PUT", "/api/storage/roots", {}, guard=False)
    if code != 403:
        raise RuntimeError(f"PUT without X-OKPhotos: status {code} (want 403): {raw!r}")

    paths = {"create_markers": True}
    for role in ("working", "picked", "backup"):
        d = os.path.join(roots_dir, role)
        os.makedirs(d, mode=0o700, exist_ok=True)
        paths[role] = os.path.realpath(d)
    r = c.json("PUT", "/api/storage/roots", paths, want=200)
    for pj in r.get("probe_jobs") or []:
        c.wait_job(pj["job_id"], 60)

    sc = c.json("POST", "/api/import/scan", {"source": os.path.realpath(source_dir), "dest_folder": "disttest"}, want=202)
    c.wait_job(sc["job_id"], 60)
    im = c.json("POST", "/api/import", {"scan_id": sc["scan_id"]}, want=202)
    res = c.wait_job(im["job_id"], 120)
    if res.get("imported") != 1:
        raise RuntimeError(f"import result: {res}")
    fid = int(res["dest_folder_id"])
    lst = c.json("GET", f"/api/assets?folder={fid}&recursive=1", want=200)
    items = lst.get("items") or []
    if len(items) != 1:
        raise RuntimeError(f"assets in import folder: {len(items)}, want 1: {lst}")
    a = items[0]
    print(f"disttest: imported {a.get('name')}: kind {a.get('kind')}, model {a.get('model')!r}, {a.get('width')}x{a.get('height')}, embedded {a.get('embedded')}, develop {a.get('develop')}")
    if a.get("kind") != "raw" or a.get("model") != "LEICA Q2" or a.get("embedded") is None:
        raise RuntimeError(f"asset missing RAW metadata or embedded preview: {a}")
    sha = a["sha"]
    rev = int(a["edit_rev"])
    c.check_jpeg(f"/img/embedded/{sha}")
    c.check_jpeg(f"/img/thumb/{sha}/{rev}")
    c.check_jpeg(f"/img/preview/{sha}/{rev}")
    print("disttest: check passed")


def main():
    p = argparse.ArgumentParser()
    sub = p.add_subparsers(dest="cmd", required=True)
    pf = sub.add_parser("fixture")
    pf.add_argument("dir")
    pf.add_argument("--ctl", required=True)
    pc = sub.add_parser("check")
    pc.add_argument("--base", required=True)
    pc.add_argument("--roots", required=True)
    pc.add_argument("--source", required=True)
    pc.add_argument("--version", required=True)
    args = p.parse_args()
    try:
        if args.cmd == "fixture":
            cmd_fixture(args.dir, args.ctl)
        else:
            cmd_check(args.base, args.roots, args.source, args.version)
    except Exception as exc:
        print(f"disttest: {exc}", file=sys.stderr)
        sys.exit(1)


if __name__ == "__main__":
    main()
