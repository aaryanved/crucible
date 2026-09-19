"""Experiments 4 and 5: regression-detection power vs suite size, and the
compute saved by sequential testing.

    python bench/detection.py [--suite synthetic-1000]

Populations come from running the engine over the whole suite:
  base      pdm
  null      pdm with a different agent-jitter seed (no planner change)
  weak      pdm, 10% of scenarios see agents 1.5 s late
  medium    pdm, 20% of scenarios see agents 1.5 s late
  strong    pdm, 30% of scenarios see agents 1.5 s late

Experiment 4: for each effect, detection power of the full report procedure
(paired bootstrap on all 10 metrics + Benjamini-Hochberg, verdict
"regressed" on collision) on suites resampled from the population, at
n = 25..800; plus the McNemar prediction at alpha/10.

Experiment 5: the SPRT on 500 independent scenario streams per variant,
each drawn with replacement from the population (the population stands in
for the scenario distribution). For the null the A/B labels are also
swapped at random per scenario: under "no regression" the labels are
exchangeable, which makes the stream a true null regardless of which way
this particular finite sample happens to lean. Reported: decision rates and
scenarios consumed, against the fixed suite size that reaches 80% power.
"""

from __future__ import annotations

import json
import os
import random
import subprocess
import sys

import numpy as np

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from lib import ROOT, SIM, SUITES, ensure_suite, log, machine, write_json  # noqa: E402

sys.path.insert(0, os.path.join(ROOT, "aggregator"))
from crucible_agg.compare import SPRT_MIN_SCORE, compare, divergence  # noqa: E402
from crucible_agg.stats import mcnemar_sample_size, sprt_discordant  # noqa: E402

VARIANTS = {
    "null": ("pdm", ["--seed", "1"]),
    "weak": ("pdm:affect=0.1,stale_ms=1500", []),
    "medium": ("pdm:affect=0.2,stale_ms=1500", []),
    "strong": ("pdm:affect=0.3,stale_ms=1500", []),
}
SIZES = [25, 50, 100, 200, 300, 400, 500, 600, 800]


def run(suite: str, spec: str, extra: list[str]) -> dict[str, dict]:
    p = subprocess.run([SIM, "run", "--suite-dir", suite, "--planner", spec, "--json", "--threads",
                        str(os.cpu_count() or 4), *extra], check=True, capture_output=True, text=True)
    return {r["scenario_id"]: {"metrics": r["metrics"], "category": ""}
            for r in map(json.loads, (l for l in p.stdout.splitlines() if l.startswith("{")))}


def power(a, b, n, trials, seed):
    ids = sorted(a)
    rng = np.random.default_rng(seed)
    hits = 0
    for t in range(trials):
        pick = rng.choice(len(ids), size=n, replace=True)
        ra = {f"{k}:{ids[i]}": a[ids[i]] for k, i in enumerate(pick)}
        rb = {f"{k}:{ids[i]}": b[ids[i]] for k, i in enumerate(pick)}
        rep = compare(ra, rb, resamples=2000, seed=t)
        hits += next(m for m in rep["metrics"] if m["name"] == "collision")["verdict"] == "regressed"
    return hits / trials


def main() -> None:
    suite_name = sys.argv[sys.argv.index("--suite") + 1] if "--suite" in sys.argv else "synthetic-1000"
    ensure_suite("synthetic-1000", 1000, 100000)
    suite = os.path.join(SUITES, suite_name)
    log("running base")
    base = run(suite, "pdm", [])
    ids = sorted(base)
    out = {"host": machine(), "suite": suite_name, "n_population": len(ids), "effects": {}}
    for name, (spec, extra) in VARIANTS.items():
        log(f"running {name}")
        b = run(suite, spec, extra)
        p10 = float(np.mean([base[i]["metrics"]["collisions"] == 0 and b[i]["metrics"]["collisions"] > 0 for i in ids]))
        p01 = float(np.mean([base[i]["metrics"]["collisions"] > 0 and b[i]["metrics"]["collisions"] == 0 for i in ids]))
        n_pred = mcnemar_sample_size(p10, p01, alpha=0.05 / 10, power=0.8) if p10 > p01 else None
        curve = {n: power(base, b, n, trials=150, seed=n) for n in SIZES}
        n80 = next((n for n in SIZES if curve[n] >= 0.8), None)
        # Sequential test over random orders.
        signs_all = []
        for i in ids:
            s = divergence(base[i]["metrics"], b[i]["metrics"])[0]
            signs_all.append(1 if s >= SPRT_MIN_SCORE else -1 if s <= -SPRT_MIN_SCORE else 0)
        decisions, used = {"regression": 0, "no_regression": 0, "undecided": 0}, []
        for r in range(500):
            rnd = random.Random(r)
            stream = []
            for _ in range(2000):
                sgn = signs_all[rnd.randrange(len(ids))]
                if name == "null" and rnd.random() < 0.5:
                    sgn = -sgn  # exchangeable labels under H0
                stream.append(sgn)
            res = sprt_discordant(stream)
            decisions[res.decision] += 1
            used.append(res.n_used)
        out["effects"][name] = {
            "planner_b": spec + (" " + " ".join(extra) if extra else ""),
            "collision_rate_a": float(np.mean([base[i]["metrics"]["collisions"] > 0 for i in ids])),
            "collision_rate_b": float(np.mean([b[i]["metrics"]["collisions"] > 0 for i in ids])),
            "p10": p10, "p01": p01, "effect": p10 - p01, "n_predicted": n_pred,
            "power_curve": curve, "n_for_80pct_power": n80,
            "sprt": {"decisions": {k: v / 500 for k, v in decisions.items()},
                     "mean_n": float(np.mean(used)), "median_n": float(np.median(used)),
                     "p90_n": float(np.percentile(used, 90))},
        }
        log(json.dumps(out["effects"][name]))
    write_json("detection.json", out)


if __name__ == "__main__":
    main()
