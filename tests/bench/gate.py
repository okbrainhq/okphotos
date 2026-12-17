#!/usr/bin/env python3
"""tests/bench/gate.py - Go-free C core benchmark budget gate (`make bench-gate`).

Runs the C core benchmark binaries (`CORE_BENCH_BIN`) BENCH_REPS times (default 3),
compares the best repetition against tests/bench/budgets.txt, retries enforced
regressions BENCH_RETRY times (default 2), prints a summary table, and writes the
raw output log to $BUILD/gate/bench-gate.log.
"""
import math
import os
import re
import subprocess
import sys
import tempfile

RE_TONE_GRID = re.compile(r"^\s+one-off build \(grid \+ coefficients\)\s+([\d.]+) ms$")
RE_RENDER = re.compile(r"^\s+(.+?)\s+([\d.]+) ms\s+[\d.]+ ns/pixel$")
RE_JPEG = re.compile(r"^(encode|resize)\s+(.+?)\s+\d+x\d+(?:\s+->\s+\d+x\d+)?\s+([\d.]+) ms")
RE_EXPORT = re.compile(r"^export\s+47 MP Q2 DNG( \+ warp)?\s+(.+?)\s+\d+x\d+\s+([\d.]+) ms")
RE_DECODE = re.compile(r"^decode\s+(.+?)\s+\d+x\d+\s+(\d+) threads?\s+([\d.]+) ms")
RE_BASE = re.compile(r"^base\s+(.+?)\s+(scale \d \([^)]*\))\s+\d+x\d+\s+(\d+) threads?\s+(\S+)\s+([\d.]+) ms")


def read_budgets(path):
    budgets = []
    seen = set()
    with open(path, "r", encoding="utf-8") as fh:
        for lineno, raw in enumerate(fh, 1):
            line = raw.strip()
            if not line or line.startswith("#"):
                continue
            fields = line.split()
            if len(fields) < 4:
                sys.exit(f"{path}:{lineno}: want metric target unit status what...")
            metric, target_s, unit, status = fields[:4]
            target = math.nan if target_s == "-" else float(target_s)
            if status not in ("enforced", "report") and not status.startswith("expected-fail:"):
                sys.exit(f"{path}:{lineno}: bad status {status!r}")
            if status != "report" and math.isnan(target):
                sys.exit(f"{path}:{lineno}: {metric} has no target")
            if metric in seen:
                sys.exit(f"{path}:{lineno}: duplicate metric {metric}")
            seen.add(metric)
            budgets.append({
                "metric": metric,
                "target": target,
                "unit": unit,
                "status": status,
                "samples": [],
            })
    return budgets


def parse_core_output(text, metrics):
    section = ""
    for line in text.splitlines():
        if line.startswith(("preview ", "1:1 ", "histogram", "kernels", "tone-grid ")):
            section = line.split()[0]
        m = RE_RENDER.match(line)
        if m and section == "preview":
            v = float(m.group(2))
            label = m.group(1)
            if label == "defaults (look standard)":
                metrics["render.c.preview_defaults"] = v
            elif label == "everything":
                metrics["render.c.preview_everything"] = v
            elif label == "highlights -100, shadows +100 (local)":
                metrics["render.c.preview_tone_local"] = v
        m = RE_TONE_GRID.match(line)
        if m and section == "tone-grid":
            metrics["render.c.tone_grid_build"] = float(m.group(1))
        m = RE_JPEG.match(line)
        if m:
            v = float(m.group(3))
            key = m.group(1) + " " + m.group(2)
            jmap = {
                "encode 47 MP q90 4:4:4 optimised, auto threads": "jpeg.encode_47mp_444",
                "encode 47 MP q90 4:2:0 optimised, auto threads": "jpeg.encode_47mp_420",
                "encode preview q85 4:2:0 optimised, 1 thread": "jpeg.encode_preview",
                "resize 47 MP to preview, linear light": "jpeg.resize_47mp_preview",
            }
            if key in jmap:
                metrics[jmap[key]] = v
        m = RE_BASE.match(line)
        if m:
            src, kind, threads, kernel, v = m.group(1), m.group(2), m.group(3), m.group(4), float(m.group(5))
            mt = threads != "1"
            body = "q2" if "Q2 DNG" in src else ("a7c2" if "A7C II ARW2" in src else "")
            if "+ warp" in src:
                if kind == "scale 4 (lens)" and mt:
                    metrics["base.q2_lens_preview_mt"] = v
                elif kind == "scale 4 (lens)" and kernel != "scalar":
                    metrics["base.q2_lens_preview_1t"] = v
                elif kind == "scale 1 (lens, all)" and mt:
                    metrics["base.q2_lens_tiles_all_mt"] = v
                elif kind == "scale 1 (lens, 1:1)" and mt:
                    metrics["base.q2_lens_viewport_mt"] = v
                elif kind == "scale 4 (proxy open)" and mt:
                    metrics["base.q2_proxy_open_mt"] = v
                elif kind == "scale 4 (proxy write)" and mt:
                    metrics["base.q2_proxy_write_mt"] = v
            if body:
                if kind == "scale 4 (whole)" and mt:
                    metrics[f"base.{body}_preview_mt"] = v
                elif kind == "scale 4 (whole)" and kernel == "scalar":
                    metrics[f"base.{body}_preview_1t_scalar"] = v
                elif kind == "scale 1 (all tiles)" and mt:
                    metrics[f"base.{body}_tiles_all_mt"] = v
                elif kind == "scale 1 (1:1 viewport)" and mt:
                    metrics[f"base.{body}_viewport_mt"] = v
        m = RE_EXPORT.match(line)
        if m:
            lens = "_lens" if m.group(1) else ""
            mode = m.group(2)
            v = float(m.group(3))
            if mode == "q90 4:2:0, auto threads":
                metrics[f"export.full_47mp{lens}"] = v
            elif mode == "q90 4:2:0, 1 thread":
                metrics[f"export.full_47mp{lens}_1t"] = v
            elif mode == "tiff16, auto threads":
                metrics[f"export.tiff16_47mp{lens}"] = v
        m = RE_DECODE.match(line)
        if m:
            src, threads, v = m.group(1), m.group(2), float(m.group(3))
            suf = "_1t" if threads == "1" else "_mt"
            if "Q2 DNG" in src:
                metrics[f"decode.q2_dng{suf}"] = v
            elif "A7C II ARW2" in src:
                metrics[f"decode.a7c2_arw2{suf}"] = v


def run_once(bins, tmpdir, log_fh):
    metrics = {}
    env = dict(os.environ, TMPDIR=tmpdir)
    for b in bins:
        proc = subprocess.run([b], capture_output=True, text=True, env=env)
        out = (proc.stdout or "") + (proc.stderr or "")
        log_fh.write(f"=== {b} (rc={proc.returncode}) ===\n{out}\n")
        if proc.returncode != 0:
            sys.exit(f"bench-gate: {b} exited {proc.returncode}:\n{out[-1000:]}")
        parse_core_output(out, metrics)
    return metrics


def main():
    repo = os.path.abspath(os.path.join(os.path.dirname(__file__), "..", ".."))
    os.chdir(repo)
    bins = [b for b in os.environ.get("CORE_BENCH_BIN", "").split() if b]
    if not bins:
        sys.exit("bench-gate: CORE_BENCH_BIN is empty (run via `make bench-gate`)")
    only = {x.strip() for x in os.environ.get("BENCH_ONLY", "").split(",") if x.strip()}
    if only:
        bins = [b for b in bins if any(tok in os.path.basename(b) for tok in only)]
    reps = max(1, int(os.environ.get("BENCH_REPS", "3")))
    retries = max(0, int(os.environ.get("BENCH_RETRY", "2")))
    budgets = read_budgets(os.path.join(repo, "tests", "bench", "budgets.txt"))
    by_name = {b["metric"]: b for b in budgets}

    build_dir = os.environ.get("BUILD", "build")
    if not os.path.isabs(build_dir):
        build_dir = os.path.join(repo, build_dir)
    gate_dir = os.path.join(build_dir, "gate")
    os.makedirs(gate_dir, exist_ok=True)
    log_path = os.path.join(gate_dir, "bench-gate.log")

    with tempfile.TemporaryDirectory(prefix="okp-bench-gate-") as tmp, open(log_path, "w", encoding="utf-8") as log_fh:
        for rep in range(1, reps + 1):
            log_fh.write(f"--- rep {rep}/{reps} ---\n")
            m = run_once(bins, tmp, log_fh)
            for k, v in m.items():
                if k in by_name:
                    by_name[k]["samples"].append(v)

        # Retry enforced failures to filter transient machine load noise.
        def over_enforced():
            return [b for b in budgets if b["status"] == "enforced" and b["samples"] and min(b["samples"]) > b["target"]]

        for r in range(1, retries + 1):
            if not over_enforced():
                break
            log_fh.write(f"--- retry {r}/{retries} ---\n")
            m = run_once(bins, tmp, log_fh)
            for k, v in m.items():
                if k in by_name:
                    by_name[k]["samples"].append(v)

    print(f"{'metric':<28} {'best':>9} {'worst':>9} {'target':>9}  {'status':<14} result")
    failed = 0
    enforced_ok = 0
    for b in budgets:
        samples = b["samples"]
        if not samples:
            if only:
                continue
            if b["status"] == "enforced":
                failed += 1
                res = "MISSING"
            else:
                res = "missing"
            tgt_s = "-" if math.isnan(b["target"]) else f"{b['target']:.1f}"
            print(f"{b['metric']:<28} {'-':>9} {'-':>9} {tgt_s:>9}  {b['status']:<14} {res}")
            continue
        best, worst = min(samples), max(samples)
        tgt_s = "-" if math.isnan(b["target"]) else f"{b['target']:.1f}"
        if b["status"] == "enforced":
            if best <= b["target"]:
                res = "ok"
                enforced_ok += 1
            else:
                res = "OVER"
                failed += 1
        elif b["status"].startswith("expected-fail:"):
            res = "meets-target" if best <= b["target"] else "expected-fail"
        else:
            res = "report"
        print(f"{b['metric']:<28} {best:>8.2f} {worst:>9.2f} {tgt_s:>9}  {b['status']:<14} {res}")

    if failed:
        print(f"bench-gate: FAILED ({failed} enforced budget(s) regressed or missing; log {log_path})")
        sys.exit(1)
    print(f"bench-gate: PASSED ({enforced_ok} enforced budgets met; log {log_path})")


if __name__ == "__main__":
    main()
