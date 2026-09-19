"""Experiment 1: simulation throughput vs core count, with scaling efficiency.

    python bench/throughput.py [--suite synthetic-1000] [--planner pdm] [--max-cores N]

Runs the whole suite with k engine threads for k = 1, 2, 4, ... up to the
host's core count (and the requested maximum), three repetitions each, and
reports simulated seconds per wall second. Scaling efficiency is
throughput(k) / (k * throughput(1)).
"""

from __future__ import annotations

import argparse
import os
import statistics
import subprocess
import sys
import time

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from lib import ROOT, SIM, SUITES, ensure_suite, log, machine, write_json  # noqa: E402


def run(suite: str, planner: str, threads: int) -> tuple[float, float]:
    t0 = time.monotonic()
    p = subprocess.run([SIM, "run", "--suite-dir", suite, "--planner", planner, "--threads", str(threads), "--json"],
                       check=True, capture_output=True, text=True)
    wall = time.monotonic() - t0
    import json
    sim = sum(json.loads(l)["metrics"]["sim_seconds"] for l in p.stdout.splitlines() if l.startswith("{"))
    return sim, wall


def main() -> None:
    ap = argparse.ArgumentParser()
    ap.add_argument("--suite", default="synthetic-1000")
    ap.add_argument("--planner", default="pdm")
    ap.add_argument("--max-cores", type=int, default=16)
    ap.add_argument("--reps", type=int, default=3)
    args = ap.parse_args()
    ensure_suite("synthetic-1000", 1000, 100000)
    suite = os.path.join(SUITES, args.suite)
    cores = os.cpu_count() or 1
    ks = [k for k in (1, 2, 4, 6, 8, 10, 12, 16) if k <= min(cores, args.max_cores)]
    rows = []
    for k in ks:
        tps = []
        for _ in range(args.reps):
            sim, wall = run(suite, args.planner, k)
            tps.append(sim / wall)
        rows.append({"cores": k, "realtime_factor": statistics.median(tps), "reps": tps})
        log(f"{k:2d} cores: {statistics.median(tps):8.0f}x real time")
    base = rows[0]["realtime_factor"]
    for r in rows:
        r["per_core"] = r["realtime_factor"] / r["cores"]
        r["efficiency"] = r["realtime_factor"] / (r["cores"] * base)
    res = {"host": machine(), "suite": args.suite, "planner": args.planner, "rows": rows,
           "note": f"host has {cores} cores; counts above that were not measured"}
    write_json(f"throughput_{args.suite}.json", res)
    plot(res, os.path.join(ROOT, "bench", f"throughput_{args.suite}.png"))


def plot(res, path):
    import matplotlib

    matplotlib.use("Agg")
    import matplotlib.pyplot as plt

    k = [r["cores"] for r in res["rows"]]
    fig, ax = plt.subplots(1, 2, figsize=(9, 3.2))
    ax[0].plot(k, [r["realtime_factor"] for r in res["rows"]], marker="o", color="#17181a", label="measured")
    ax[0].plot(k, [k_ * res["rows"][0]["realtime_factor"] for k_ in k], ls="--", color="#9a9ca3", label="linear")
    ax[0].set_xlabel("cores")
    ax[0].set_ylabel("× real time")
    ax[0].legend(fontsize=8)
    ax[1].plot(k, [r["efficiency"] for r in res["rows"]], marker="o", color="#17181a")
    ax[1].set_ylim(0, 1.1)
    ax[1].set_xlabel("cores")
    ax[1].set_ylabel("scaling efficiency")
    for a in ax:
        a.grid(alpha=0.3)
    fig.suptitle(f"{res['planner']} on {res['suite']}", fontsize=10)
    fig.tight_layout()
    fig.savefig(path, dpi=130)


if __name__ == "__main__":
    main()
