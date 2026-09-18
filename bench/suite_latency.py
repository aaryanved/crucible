"""End-to-end suite latency: 1,000 scenarios x 2 planner versions on 8
distributed workers, cold and warm cache.

    python bench/suite_latency.py [--trials 5] [--workers 8]

Starts a JetStream-enabled nats-server and `crucible worker` processes (one
engine slot each), then times `crucible run --distributed` for both planner
versions back to back. A cold trial uses a fresh seed, so every cache key is
new; a warm trial repeats the previous seed, so every result is a cache hit.
Requires Postgres (CRUCIBLE_DB) and the built binaries.
"""

from __future__ import annotations

import argparse
import os
import shutil
import socket
import subprocess
import sys
import tempfile
import time

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from lib import ROOT, ensure_suite, log, machine, write_json  # noqa: E402

CRUCIBLE = os.path.join(ROOT, "bin", "crucible")
VERSIONS = ["pdm", "pdm:headway=1.2"]


def free_port() -> int:
    s = socket.socket()
    s.bind(("127.0.0.1", 0))
    p = s.getsockname()[1]
    s.close()
    return p


def pctl(xs: list[float], q: float) -> float:
    xs = sorted(xs)
    k = min(len(xs) - 1, max(0, int(round(q * (len(xs) - 1)))))
    return xs[k]


def main() -> None:
    ap = argparse.ArgumentParser()
    ap.add_argument("--trials", type=int, default=5)
    ap.add_argument("--workers", type=int, default=8)
    ap.add_argument("--suite", default="synthetic-1000")
    args = ap.parse_args()
    ensure_suite("synthetic-1000", 1000, 100000)

    tmp = tempfile.mkdtemp(prefix="crucible-bench-")
    port = free_port()
    nats = subprocess.Popen(["nats-server", "-js", "-p", str(port), "-sd", os.path.join(tmp, "js")],
                            stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    time.sleep(1)
    url = f"nats://127.0.0.1:{port}"
    objects = "file://" + os.path.join(tmp, "objects")
    env = dict(os.environ, CRUCIBLE_OBJECTS=objects)
    workers = [subprocess.Popen([CRUCIBLE, "worker", "--nats", url, "--slots", "1", "--id", f"bench-{i}",
                                 "--cache-dir", os.path.join(tmp, f"cache-{i}"),
                                 "--spool-dir", os.path.join(tmp, f"spool-{i}")],
                                cwd=ROOT, env=env, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
               for i in range(args.workers)]
    time.sleep(1)

    def run_both(seed: int) -> float:
        t0 = time.monotonic()
        for v in VERSIONS:
            subprocess.run([CRUCIBLE, "run", "--distributed", "--nats", url, "--objects", objects, "--suite", args.suite,
                            "--planner", v, "--seed", str(seed), "--trace-dir", ""], cwd=ROOT, env=env, check=True,
                           stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        return time.monotonic() - t0

    cold, warm = [], []
    try:
        base = int(time.time()) % 1_000_000 * 100
        for t in range(args.trials):
            seed = base + t
            c = run_both(seed)
            w = run_both(seed)
            cold.append(c)
            warm.append(w)
            log(f"trial {t}: cold {c:.1f}s warm {w:.1f}s")
    finally:
        for w in workers:
            w.terminate()
        for w in workers:
            w.wait()
        nats.terminate()
        nats.wait()
        shutil.rmtree(tmp, ignore_errors=True)

    res = {"host": machine(), "workers": args.workers, "scenarios": 1000, "versions": VERSIONS, "trials": args.trials,
           "cold_s": cold, "warm_s": warm, "cold_p95_s": pctl(cold, 0.95), "warm_p95_s": pctl(warm, 0.95)}
    write_json("suite_latency.json", res)
    print(f"cold p95 {res['cold_p95_s']:.1f}s   warm p95 {res['warm_p95_s']:.1f}s")


if __name__ == "__main__":
    main()
