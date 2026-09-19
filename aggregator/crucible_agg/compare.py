"""Compare two runs of the same suite: per-metric paired bootstrap with
Benjamini-Hochberg FDR control, a sequential test, and a ranked list of the
scenarios that diverged most (worst regression first)."""

from __future__ import annotations

import json
import random
from dataclasses import asdict, dataclass
from typing import Callable

import numpy as np

from .stats import benjamini_hochberg, paired_bootstrap, sprt_discordant


@dataclass(frozen=True)
class MetricDef:
    name: str
    extract: Callable[[dict], float]
    worse_when_higher: bool
    weight: float        # contribution to the scenario divergence score
    scale: float         # typical magnitude, normalises the score


METRICS: list[MetricDef] = [
    MetricDef("collision", lambda m: float(m["collisions"] > 0), True, 10.0, 1.0),
    MetricDef("at_fault_collision", lambda m: float(m["at_fault_collisions"] > 0), True, 10.0, 1.0),
    MetricDef("ttc_violation", lambda m: float(m["min_ttc_s"] < 1.5), True, 3.0, 1.0),
    MetricDef("min_ttc_s", lambda m: m["min_ttc_s"], False, 1.0, 4.0),
    MetricDef("drivable_violation", lambda m: m["drivable_violation_fraction"], True, 5.0, 0.2),
    MetricDef("red_light_violation", lambda m: float(m.get("red_light_violations", 0) > 0), True, 5.0, 1.0),
    MetricDef("progress_ratio", lambda m: m["progress_ratio"], False, 2.0, 0.2),
    MetricDef("comfort_violation", lambda m: m["comfort_violation_fraction"], True, 1.0, 0.1),
    MetricDef("speeding", lambda m: m["speeding_fraction"], True, 1.0, 0.1),
    MetricDef("deadline_miss_rate", lambda m: m["deadline_miss_rate"], True, 2.0, 0.1),
    MetricDef("stale_decision_fraction", lambda m: m["stale_decision_fraction"], True, 1.0, 0.1),
]
PRIMARY = "collision"
# A scenario counts as discordant for the SPRT only if its divergence score
# is at least this large: a material change, not comfort-level noise.
SPRT_MIN_SCORE = 1.0


@dataclass
class MetricRow:
    name: str
    worse_when_higher: bool
    mean_a: float
    mean_b: float
    delta: float
    ci_low: float
    ci_high: float
    p_value: float
    q_value: float
    significant: bool
    verdict: str  # regressed | improved | no_change


def divergence(ma: dict, mb: dict) -> tuple[float, dict]:
    """Signed per-scenario score: positive = B worse. Also returns deltas."""
    score = 0.0
    deltas = {}
    for md in METRICS:
        d = md.extract(mb) - md.extract(ma)
        deltas[md.name] = d
        sign = 1.0 if md.worse_when_higher else -1.0
        score += md.weight * sign * d / md.scale
    return score, deltas


def compare(rows_a: dict[str, dict], rows_b: dict[str, dict], resamples: int = 10_000, fdr: float = 0.05,
            seed: int = 0, sprt_p1: float = 0.75) -> dict:
    """rows_*: scenario_id -> {"metrics": {...}, "category": str, "trace_key": str, "fault": str}."""
    ids = sorted(set(rows_a) & set(rows_b))
    metrics_out: list[MetricRow] = []
    boots = []
    for md in METRICS:
        a = np.array([md.extract(rows_a[i]["metrics"]) for i in ids])
        b = np.array([md.extract(rows_b[i]["metrics"]) for i in ids])
        boots.append(paired_bootstrap(a, b, resamples=resamples, seed=seed))
    qs = benjamini_hochberg([bt.p_value for bt in boots])
    for md, bt, q in zip(METRICS, boots, qs):
        sig = q < fdr and bt.delta != 0
        worse = (bt.delta > 0) == md.worse_when_higher
        verdict = ("regressed" if worse else "improved") if sig else "no_change"
        metrics_out.append(MetricRow(md.name, md.worse_when_higher, bt.mean_a, bt.mean_b, bt.delta, bt.ci_low,
                                     bt.ci_high, bt.p_value, q, bool(sig), verdict))

    scen = []
    for i in ids:
        s, deltas = divergence(rows_a[i]["metrics"], rows_b[i]["metrics"])
        scen.append({"scenario_id": i, "category": rows_b[i].get("category", ""), "score": s, "deltas": deltas,
                     "a": pick(rows_a[i]["metrics"]), "b": pick(rows_b[i]["metrics"]),
                     "trace_a": rows_a[i].get("trace_key", ""), "trace_b": rows_b[i].get("trace_key", ""),
                     "fault_a": rows_a[i].get("fault", ""), "fault_b": rows_b[i].get("fault", "")})
    scen.sort(key=lambda r: (-r["score"], r["scenario_id"]))

    # Sequential test on the per-scenario divergence sign, in a seeded
    # random order (the order a streaming suite would deliver results).
    order = list(range(len(scen)))
    random.Random(seed).shuffle(order)
    signs = [(1 if scen[k]["score"] >= SPRT_MIN_SCORE else -1 if scen[k]["score"] <= -SPRT_MIN_SCORE else 0)
             for k in order]
    sp = sprt_discordant(signs, p1=sprt_p1)

    cats: dict[str, list] = {}
    for r in scen:
        cats.setdefault(r["category"], []).append(r["score"])
    by_cat = sorted(({"category": c, "n": len(v), "mean_score": float(np.mean(v)),
                      "regressed": int(sum(x > 0 for x in v)), "improved": int(sum(x < 0 for x in v))}
                     for c, v in cats.items()), key=lambda r: -r["mean_score"])

    regressed = [m for m in metrics_out if m.verdict == "regressed"]
    improved = [m for m in metrics_out if m.verdict == "improved"]
    return {
        "n_pairs": len(ids),
        "only_a": sorted(set(rows_a) - set(rows_b)),
        "only_b": sorted(set(rows_b) - set(rows_a)),
        "fdr": fdr,
        "resamples": resamples,
        "verdict": "regressed" if regressed else ("improved" if improved else "no_change"),
        "metrics": [asdict(m) for m in metrics_out],
        "sprt": {"decision": sp.decision, "n_used": sp.n_used, "n_discordant": sp.n_discordant, "llr": sp.llr,
                 "p1": sprt_p1},
        "by_category": by_cat,
        "scenarios": scen,
    }


def pick(m: dict) -> dict:
    keys = ["collisions", "at_fault_collisions", "min_ttc_s", "progress_ratio", "drivable_violation_fraction",
            "red_light_violations",
            "comfort_violation_fraction", "speeding_fraction", "deadline_miss_rate", "stale_decision_fraction",
            "max_abs_jerk"]
    return {k: m.get(k) for k in keys}


def format_report(rep: dict) -> str:
    lines = [f"{rep['n_pairs']} paired scenarios, verdict: {rep['verdict'].upper()}", ""]
    lines.append(f"{'metric':<26}{'A':>9}{'B':>9}{'delta':>10}{'95% CI':>22}{'q':>9}  verdict")
    for m in rep["metrics"]:
        ci = f"[{m['ci_low']:+.4f}, {m['ci_high']:+.4f}]"
        lines.append(f"{m['name']:<26}{m['mean_a']:>9.4f}{m['mean_b']:>9.4f}{m['delta']:>+10.4f}{ci:>22}"
                     f"{m['q_value']:>9.4f}  {m['verdict']}")
    sp = rep["sprt"]
    lines += ["", f"SPRT: {sp['decision']} after {sp['n_used']} scenarios ({sp['n_discordant']} discordant)", "",
              "worst scenarios:"]
    for r in rep["scenarios"][:10]:
        if r["score"] <= 0:
            break
        lines.append(f"  {r['score']:+8.2f}  {r['scenario_id']:<34} {r['category']}")
    return "\n".join(lines)


def to_json(rep: dict) -> str:
    return json.dumps(rep, separators=(",", ":"))
