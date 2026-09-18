"""Compute-budget sweep for the rule-based planner (Phase 3 / experiment 2).

    python bench/budget_sweep.py [--planner SPEC] [--cores 0.1] [--suites synthetic-200,nuplan-200]

For each budget in 100/50/30/20/10 ms, runs every scenario of each suite with
the planner in its own process, inside a cgroup v2 CPU quota (`--cores` of
one core, 10 ms period), in the Linux engine image. Writes
bench/out/budget_sweep_<planner>.json and bench/budget_sweep_<planner>.png.
"""

from __future__ import annotations

import argparse
import os
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from lib import OUT, ROOT, SUITES, Agg, ensure_suite, log, machine, run_docker, write_json  # noqa: E402

BUDGETS = [100, 50, 30, 20, 10]
DEFAULT_PLANNER = "pdm:speeds=8,offsets=5,check_substeps=10,check_horizon=8"


def slug(spec: str) -> str:
    return spec.split(":")[0]


def main() -> None:
    ap = argparse.ArgumentParser()
    ap.add_argument("--planner", default=DEFAULT_PLANNER)
    ap.add_argument("--cores", default="0.1")
    ap.add_argument("--policy", default="reuse_last")
    ap.add_argument("--suites", default="synthetic-200,nuplan-200")
    ap.add_argument("--threads", type=int, default=8)
    ap.add_argument("--tag", default="")
    args = ap.parse_args()

    ensure_suite("synthetic-200", 200, 1000)
    results = {"planner": args.planner, "cores": float(args.cores), "policy": args.policy,
               "host": machine(), "budgets_ms": BUDGETS, "suites": {}}
    for suite in args.suites.split(","):
        path = os.path.join(SUITES, suite)
        if not os.path.exists(path):
            log(f"skipping {suite}: not present (see Makefile target)")
            continue
        rows_by_budget = {}
        for b in BUDGETS:
            log(f"{suite} budget {b} ms")
            rows = run_docker(path, ["--planner", args.planner, "--isolation", "process", "--cpu-cores", args.cores,
                                     "--budget-ms", str(b), "--policy", args.policy], threads=args.threads)
            rows_by_budget[b] = Agg.of(rows).__dict__
        results["suites"][suite] = rows_by_budget
    name = f"budget_sweep_{slug(args.planner)}{args.tag}"
    write_json(name + ".json", results)
    plot(results, os.path.join(ROOT, "bench", name + ".png"))


def plot(results: dict, path: str) -> None:
    import matplotlib

    matplotlib.use("Agg")
    import matplotlib.pyplot as plt

    fig, axes = plt.subplots(1, 3, figsize=(12, 3.6))
    colors = {"synthetic-200": "#2f6fdf", "nuplan-200": "#d9822b"}
    for suite, by_b in results["suites"].items():
        bs = sorted(by_b, key=float, reverse=True)
        x = [float(b) for b in bs]
        for ax, key, label in zip(axes, ["collision_rate", "miss_rate", "progress"],
                                  ["collision rate", "deadline miss rate", "progress ratio"]):
            ax.plot(x, [by_b[b][key] for b in bs], marker="o", color=colors.get(suite, "#555"), label=suite)
            ax.set_xlabel("compute budget (ms)")
            ax.set_title(label, fontsize=10)
            ax.set_xscale("log")
            ax.set_xticks(BUDGETS)
            ax.set_xticklabels([str(b) for b in BUDGETS])
            ax.invert_xaxis()
            ax.grid(alpha=0.3)
    axes[0].legend(fontsize=8)
    fig.suptitle(f"{results['planner'].split(':')[0]} at {results['cores']} core, policy {results['policy']}",
                 fontsize=10)
    fig.tight_layout()
    fig.savefig(path, dpi=130)
    log("wrote", path)


if __name__ == "__main__":
    main()
