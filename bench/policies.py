"""Experiment 3: deadline-miss policy comparison.

    python bench/policies.py [--suite nuplan-200] [--cores 0.1]

The high-fidelity PDM configuration under a CPU quota misses deadlines when
the budget is tight (see budget_sweep.py). The same runs are repeated with
each miss policy:
  reuse_last           keep tracking the last accepted trajectory
  hold                 repeat the last actuator command
  fallback_controller  comfortable braking in lane until a plan arrives
"""

from __future__ import annotations

import argparse
import os
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from budget_sweep import DEFAULT_PLANNER  # noqa: E402
from lib import SUITES, Agg, log, machine, run_docker, write_json  # noqa: E402

POLICIES = ["reuse_last", "hold", "fallback_controller"]
BUDGETS = [50, 30, 20, 10]


def main() -> None:
    ap = argparse.ArgumentParser()
    ap.add_argument("--suite", default="nuplan-200")
    ap.add_argument("--planner", default=DEFAULT_PLANNER)
    ap.add_argument("--cores", default="0.1")
    ap.add_argument("--threads", type=int, default=8)
    args = ap.parse_args()
    path = os.path.join(SUITES, args.suite)
    out = {"host": machine(), "suite": args.suite, "planner": args.planner, "cores": float(args.cores),
           "budgets_ms": BUDGETS, "policies": {}}
    for pol in POLICIES:
        out["policies"][pol] = {}
        for b in BUDGETS:
            log(f"{pol} {b} ms")
            rows = run_docker(path, ["--planner", args.planner, "--isolation", "process", "--cpu-cores", args.cores,
                                     "--budget-ms", str(b), "--policy", pol], threads=args.threads)
            out["policies"][pol][b] = Agg.of(rows).__dict__
    write_json("policies.json", out)


if __name__ == "__main__":
    main()
