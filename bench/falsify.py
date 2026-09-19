"""Falsification (experiment 7): the smallest perturbation that breaks a
passing scenario, per planner and scenario category.

    python bench/falsify.py [--planners pdm,learned] [--per-category 5] [--evals 120]

Property (signal temporal logic):  always(min_TTC > 1.5 s) and always(no collision)
Robustness:  rho = min_ttc_s - 1.5, or -1.5 if the ego collides. The property
is violated when rho < 0.

Perturbation space, normalised to the unit cube z = (z_lat, z_drop, z_noise):
  extra actuation latency   600 ms * z_lat
  detection dropout         0.9    * z_drop   (per agent, per planning call)
  position noise (std)      3 m    * z_noise
Perturbations are seeded, so the objective is a deterministic function of z.

For every scenario that satisfies the property unperturbed:
  * CMA-ES searches for the violating z with the smallest Euclidean norm
    (objective: |z| if violated, else 2 + rho/2.5, which always ranks a
    violation above any non-violation and pulls the search toward lower
    robustness);
  * each axis alone is bisected to its breaking point (10 steps).
"""

from __future__ import annotations

import argparse
import json
import math
import os
import subprocess
import sys
from concurrent.futures import ProcessPoolExecutor

import cma

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from lib import SIM, SUITES, ensure_suite, log, machine, write_json  # noqa: E402

SCALE = (600.0, 0.9, 3.0)
AXES = ("latency_ms", "dropout", "noise_m")


def robustness(pack: str, planner: str, z) -> float:
    args = [SIM, "run", "--scenario", pack, "--planner", planner, "--json",
            "--perturb-latency-ms", str(int(round(SCALE[0] * z[0]))),
            "--dropout", f"{SCALE[1] * z[1]:.4f}", "--pos-noise", f"{SCALE[2] * z[2]:.4f}"]
    m = json.loads(subprocess.run(args, check=True, capture_output=True, text=True).stdout)["metrics"]
    return -1.5 if m["collisions"] > 0 else m["min_ttc_s"] - 1.5


def falsify(job):
    pack, planner, evals, seed = job
    rho0 = robustness(pack, planner, (0, 0, 0))
    out = {"scenario": os.path.basename(pack)[:-5], "planner": planner, "rho0": rho0}
    if rho0 < 0:
        out["passing"] = False
        return out
    out["passing"] = True

    # Per-axis breaking points by bisection on [0, 1].
    for i, name in enumerate(AXES):
        z = [0.0, 0.0, 0.0]
        z[i] = 1.0
        if robustness(pack, planner, z) >= 0:
            out[name] = None  # survives the whole range
            continue
        lo, hi = 0.0, 1.0
        for _ in range(10):
            mid = (lo + hi) / 2
            z[i] = mid
            if robustness(pack, planner, z) < 0:
                hi = mid
            else:
                lo = mid
        out[name] = hi * SCALE[i]

    # Joint minimum-norm violation with CMA-ES.
    best = {"norm": math.inf, "z": None}
    cache = {}

    def f(z):
        z = tuple(min(1.0, max(0.0, v)) for v in z)
        key = tuple(round(v, 4) for v in z)
        if key not in cache:
            cache[key] = robustness(pack, planner, z)
        rho = cache[key]
        n = math.sqrt(sum(v * v for v in z))
        if rho < 0:
            if n < best["norm"]:
                best.update(norm=n, z=z)
            return n
        return 2.0 + rho / 2.5

    es = cma.CMAEvolutionStrategy([0.5, 0.5, 0.5], 0.3,
                                  {"bounds": [0, 1], "popsize": 8, "maxfevals": evals, "seed": seed, "verbose": -9})
    while not es.stop():
        xs = es.ask()
        es.tell(xs, [f(x) for x in xs])
    out["min_norm"] = best["norm"] if best["z"] is not None else None
    out["min_z"] = [round(v, 4) for v in best["z"]] if best["z"] is not None else None
    out["evals"] = len(cache)
    return out


def main() -> None:
    ap = argparse.ArgumentParser()
    ap.add_argument("--planners", default="pdm,learned")
    ap.add_argument("--suite", default="synthetic-200")
    ap.add_argument("--per-category", type=int, default=5)
    ap.add_argument("--evals", type=int, default=120)
    args = ap.parse_args()
    ensure_suite("synthetic-200", 200, 1000)
    suite = os.path.join(SUITES, args.suite)
    packs = sorted(p for p in os.listdir(suite) if p.endswith(".crsc"))
    by_cat: dict[str, list[str]] = {}
    for p in packs:
        cat = p.split("-")[1] if p.startswith("syn-") else "nuplan"
        by_cat.setdefault(cat, []).append(os.path.join(suite, p))
    jobs = []
    for planner in args.planners.split(","):
        for cat, ps in sorted(by_cat.items()):
            for i, p in enumerate(ps[: args.per_category]):
                jobs.append((p, planner, args.evals, i + 1))
    log(f"{len(jobs)} falsification searches")
    with ProcessPoolExecutor(max_workers=os.cpu_count()) as ex:
        results = list(ex.map(falsify, jobs))
    for r in results:
        r["category"] = r["scenario"].split("-")[1] if r["scenario"].startswith("syn-") else "nuplan"
    write_json("falsification.json", {"host": machine(), "scale": dict(zip(AXES, SCALE)), "evals": args.evals,
                                      "results": results})
    log("wrote bench/out/falsification.json")


if __name__ == "__main__":
    main()
