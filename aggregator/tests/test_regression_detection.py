"""Phase 5 validation: an injected regression of known effect size is
detected at the suite size predicted by power analysis, and not
meaningfully before.

Both populations come from running the engine: the reference PDM planner
and the same planner with an injected perception-latency regression (30% of
scenarios see agents 1.5 s late) over a 1,000-scenario synthetic suite. The
effect size is measured on that population (paired collision discordance),
the McNemar sample size for 80% power is computed from it at alpha 0.05/10
(the family has 10 metrics, and when only one carries the effect BH's first
rejection threshold is alpha/m), and
detection power of the full reporting procedure (paired bootstrap on every
metric + Benjamini-Hochberg across the family) is estimated by resampling
suites of size n with replacement.
"""

import json
import os
import subprocess

import numpy as np
import pytest

from crucible_agg.compare import compare
from crucible_agg.stats import mcnemar_sample_size

ROOT = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
SIM = os.path.join(ROOT, "build", "bin", "crucible-sim")
BASE = "pdm"
REGRESSED = "pdm:affect=0.3,stale_ms=1500"


def run(suite, spec):
    p = subprocess.run([SIM, "run", "--suite-dir", suite, "--planner", spec, "--json", "--threads",
                        str(os.cpu_count() or 4)], check=True, capture_output=True, text=True)
    rows = [json.loads(l) for l in p.stdout.splitlines() if l.startswith("{")]
    return {r["scenario_id"]: {"metrics": r["metrics"], "category": ""} for r in rows}


@pytest.fixture(scope="module")
def population(tmp_path_factory):
    if not os.path.exists(SIM):
        pytest.skip("engine not built")
    suite = str(tmp_path_factory.mktemp("suite"))
    subprocess.run([SIM, "gen-suite", "--out", suite, "--count", "1000", "--seed-base", "100000"], check=True,
                   capture_output=True)
    return run(suite, BASE), run(suite, REGRESSED)


def detection_power(a, b, n, trials, seed):
    ids = sorted(a)
    rng = np.random.default_rng(seed)
    hits = 0
    for t in range(trials):
        pick = rng.choice(len(ids), size=n, replace=True)
        # Resampled scenarios get distinct keys so duplicates stay paired.
        ra = {f"{k}:{ids[i]}": a[ids[i]] for k, i in enumerate(pick)}
        rb = {f"{k}:{ids[i]}": b[ids[i]] for k, i in enumerate(pick)}
        rep = compare(ra, rb, resamples=2000, seed=t)
        coll = next(m for m in rep["metrics"] if m["name"] == "collision")
        hits += coll["verdict"] == "regressed"
    return hits / trials


def test_injected_regression_detected_at_predicted_suite_size(population):
    a, b = population
    ids = sorted(a)
    p10 = np.mean([a[i]["metrics"]["collisions"] == 0 and b[i]["metrics"]["collisions"] > 0 for i in ids])
    p01 = np.mean([a[i]["metrics"]["collisions"] > 0 and b[i]["metrics"]["collisions"] == 0 for i in ids])
    effect = p10 - p01
    assert effect > 0.01, f"injected regression too weak: {effect:.4f}"
    n_family = len(__import__("crucible_agg.compare", fromlist=["METRICS"]).METRICS)
    n_pred = mcnemar_sample_size(float(p10), float(p01), alpha=0.05 / n_family, power=0.8)
    assert 100 < n_pred < 2000

    power_at_pred = detection_power(a, b, n_pred, trials=150, seed=1)
    power_early = detection_power(a, b, max(10, n_pred // 4), trials=150, seed=2)
    print(f"effect {effect:.4f} n_pred {n_pred} power@n {power_at_pred:.2f} power@n/4 {power_early:.2f}")
    assert power_at_pred >= 0.75, power_at_pred      # target 0.8, minus bootstrap/approximation slack
    assert power_early <= 0.35, power_early           # not meaningfully before
