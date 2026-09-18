"""Scenario sensitivity ranking and smoke-suite construction.

Given results for a set of reference planners on the same suite, a scenario
is informative if planners disagree on it. For every pair of reference runs
the per-scenario divergence score is computed; a scenario's sensitivity is
the variance of those scores across pairs plus the squared mean (so a
scenario where every pair diverges in the same direction still ranks high).
The smoke suite is the top-k scenarios, with a floor per category so the
suite does not collapse onto a single event type.
"""

from __future__ import annotations

import itertools

import numpy as np

from .compare import divergence


def sensitivity(runs: list[dict[str, dict]]) -> dict[str, float]:
    ids = sorted(set.intersection(*(set(r) for r in runs)))
    out = {}
    for i in ids:
        scores = [divergence(a[i]["metrics"], b[i]["metrics"])[0] for a, b in itertools.combinations(runs, 2)]
        s = np.asarray(scores)
        out[i] = float(s.var() + s.mean() ** 2)
    return out


def smoke_suite(runs: list[dict[str, dict]], k: int, per_category_min: int = 1) -> list[str]:
    sens = sensitivity(runs)
    cat = {i: runs[0][i].get("category", "") for i in sens}
    ranked = sorted(sens, key=lambda i: (-sens[i], i))
    chosen: list[str] = []
    for c in sorted(set(cat.values())):
        chosen += [i for i in ranked if cat[i] == c][:per_category_min]
    for i in ranked:
        if len(chosen) >= k:
            break
        if i not in chosen:
            chosen.append(i)
    return sorted(chosen[:max(k, len(chosen))], key=lambda i: (-sens[i], i))
