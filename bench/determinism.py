"""Experiment 6: determinism across repeated runs and platforms.

    python bench/determinism.py [--repeats 10] [--suite synthetic-1000]

On each platform the whole suite is run `repeats` times (suite size x
repeats runs, 10,000 by default) with `crucible-sim run --repeat`, which
compares every repetition's rolling state fingerprint with the first. The
per-scenario fingerprints are then compared across platforms.

Platforms: this host (native build) and every engine image given with
--image (default: the Debian/glibc and Alpine/musl images, which run under
the host's container runtime).

The planning budget is 1 s (planning period 100 ms). This isolates the
simulator's determinism from deadline timing: with the usual 100 ms budget,
an oversubscribed or emulated host occasionally runs a planning call past
its deadline, and that run then legitimately diverges (the outcome is
recorded and replayable; see docs/determinism.md). A first run of this
benchmark at 100 ms on a machine shared with another 10-thread job saw
exactly that: 23 of 10,000 native runs and 1 of 10,000 emulated x86-64
runs had a late call.
"""

from __future__ import annotations

import argparse
import hashlib
import json
import os
import platform
import re
import subprocess
import sys
import time

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from lib import SIM, SUITES, ensure_suite, log, machine, write_json  # noqa: E402


def parse(stdout: str, stderr: str):
    fps = {}
    for line in stdout.splitlines():
        if line.startswith("{"):
            r = json.loads(line)
            fps[r["scenario_id"]] = r["fingerprint"]
    m = re.search(r"(\d+) scenarios x (\d+) runs, (\d+) fingerprint mismatches", stderr)
    return fps, int(m.group(3)) if m else None


def main() -> None:
    ap = argparse.ArgumentParser()
    ap.add_argument("--suite", default="synthetic-1000")
    ap.add_argument("--repeats", type=int, default=10)
    ap.add_argument("--planner", default="pdm")
    ap.add_argument("--image", action="append", default=None)
    ap.add_argument("--budget-ms", default="1000")
    args = ap.parse_args()
    ensure_suite("synthetic-1000", 1000, 100000)
    suite = os.path.join(SUITES, args.suite)
    images = args.image or ["crucible-engine:debian", "crucible-engine:alpine"]
    rows = []
    run_args = ["run", "--planner", args.planner, "--repeat", str(args.repeats), "--json", "--budget-ms", args.budget_ms]

    t0 = time.monotonic()
    p = subprocess.run([SIM, *run_args, "--suite-dir", suite, "--threads", str(os.cpu_count() or 4)],
                       capture_output=True, text=True)
    fps, mism = parse(p.stdout, p.stderr)
    rows.append({"platform": f"{platform.system().lower()}-{platform.machine()} (native, clang, system libm)",
                 "fps": fps, "mismatches": mism, "seconds": time.monotonic() - t0})
    for img in images:
        t0 = time.monotonic()
        arch = subprocess.run(["docker", "image", "inspect", "-f", "{{.Os}}-{{.Architecture}}", img],
                              capture_output=True, text=True).stdout.strip()
        p = subprocess.run(["docker", "run", "--rm", "-v", f"{suite}:/suite:ro", img, *run_args, "--suite-dir", "/suite",
                            "--threads", "8"], capture_output=True, text=True)
        fps, mism = parse(p.stdout, p.stderr)
        libc = "musl" if "alpine" in img else "glibc"
        rows.append({"platform": f"{arch} {img} (gcc, {libc})", "fps": fps, "mismatches": mism,
                     "seconds": time.monotonic() - t0})
    ref = rows[0]["fps"]
    for r in rows:
        r["scenarios"] = len(r["fps"])
        r["runs"] = len(r["fps"]) * args.repeats
        r["digest"] = hashlib.sha256("".join(k + v for k, v in sorted(r["fps"].items())).encode()).hexdigest()[:16]
        r["cross_platform_diffs"] = sum(1 for k, v in r["fps"].items() if ref.get(k) != v)
        log(f"{r['platform']}: {r['runs']} runs, {r['mismatches']} repeat mismatches, digest {r['digest']}, "
            f"{r['cross_platform_diffs']} scenarios differ from {rows[0]['platform']}")
        del r["fps"]
    write_json("determinism.json", {"host": machine(), "suite": args.suite, "planner": args.planner,
                                     "repeats": args.repeats, "budget_ms": int(args.budget_ms), "platforms": rows})


if __name__ == "__main__":
    main()
