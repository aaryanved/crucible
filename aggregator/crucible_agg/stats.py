"""Paired statistics for planner comparisons.

All tests pair scenarios by id: every scenario is run under planner A and
planner B, so the per-scenario difference removes scenario difficulty,
which is by far the largest source of variance.
"""

from __future__ import annotations

import math
from dataclasses import dataclass

import numpy as np
from scipy import stats as sps


@dataclass
class BootstrapResult:
    mean_a: float
    mean_b: float
    delta: float          # mean(B - A)
    ci_low: float
    ci_high: float
    p_value: float        # two-sided, H0: mean delta = 0
    n: int


def paired_bootstrap(a: np.ndarray, b: np.ndarray, resamples: int = 10_000, alpha: float = 0.05,
                     seed: int = 0) -> BootstrapResult:
    """Percentile bootstrap CI for mean(b - a) and a bootstrap p-value.

    The p-value resamples the null-centred differences (d - mean(d)) and
    reports the fraction of resampled means at least as extreme as the
    observed one (Efron & Tibshirani, ch. 16).
    """
    a = np.asarray(a, dtype=float)
    b = np.asarray(b, dtype=float)
    d = b - a
    n = len(d)
    if n == 0:
        return BootstrapResult(0, 0, 0, 0, 0, 1.0, 0)
    obs = float(d.mean())
    if np.all(d == d[0]):
        # Degenerate: every pair differs by the same amount.
        p = 1.0 if obs == 0 else 0.0
        return BootstrapResult(float(a.mean()), float(b.mean()), obs, obs, obs, p, n)
    rng = np.random.default_rng(seed)
    idx = rng.integers(0, n, size=(resamples, n))
    means = d[idx].mean(axis=1)
    lo, hi = np.quantile(means, [alpha / 2, 1 - alpha / 2])
    null = (d - obs)[idx].mean(axis=1)
    p = float((np.abs(null) >= abs(obs)).sum() + 1) / (resamples + 1)
    return BootstrapResult(float(a.mean()), float(b.mean()), obs, float(lo), float(hi), p, n)


def benjamini_hochberg(p_values: list[float]) -> list[float]:
    """BH-adjusted q-values (step-up), controlling FDR across the family."""
    m = len(p_values)
    if m == 0:
        return []
    order = np.argsort(p_values)
    q = np.empty(m)
    prev = 1.0
    for rank in range(m, 0, -1):
        i = order[rank - 1]
        prev = min(prev, p_values[i] * m / rank)
        q[i] = prev
    return [float(x) for x in q]


# ---------------------------------------------------------------------------
# Sequential probability ratio test


@dataclass
class SprtResult:
    decision: str       # "regression", "no_regression", "undecided"
    n_used: int         # scenarios consumed before stopping
    n_discordant: int
    llr: float
    trajectory: list[float]


def sprt_discordant(signs: list[int], p1: float = 0.75, alpha: float = 0.05, beta: float = 0.2) -> SprtResult:
    """Wald's SPRT on discordant paired outcomes.

    `signs` holds, in evaluation order, +1 where B is worse than A on the
    scenario, -1 where B is better and 0 where they tie. Ties carry no
    information about direction. Among discordant pairs, H0: P(worse) = 0.5
    against H1: P(worse) = p1. Stops at the first crossing of
    log((1-beta)/alpha) (accept H1: regression) or log(beta/(1-alpha))
    (accept H0).
    """
    upper = math.log((1 - beta) / alpha)
    lower = math.log(beta / (1 - alpha))
    up_step = math.log(p1 / 0.5)
    down_step = math.log((1 - p1) / 0.5)
    llr = 0.0
    k = 0
    traj = []
    for i, s in enumerate(signs, start=1):
        if s > 0:
            llr += up_step
            k += 1
        elif s < 0:
            llr += down_step
            k += 1
        traj.append(llr)
        if llr >= upper:
            return SprtResult("regression", i, k, llr, traj)
        if llr <= lower:
            return SprtResult("no_regression", i, k, llr, traj)
    return SprtResult("undecided", len(signs), k, llr, traj)


# ---------------------------------------------------------------------------
# Power for a paired binary outcome (McNemar)


def mcnemar_sample_size(p10: float, p01: float, alpha: float = 0.05, power: float = 0.8) -> int:
    """Scenarios needed to detect a paired-proportion difference.

    p10 = P(A fine, B fails), p01 = P(A fails, B fine). Uses Connor's (1987)
    normal approximation for the two-sided McNemar test.
    """
    pd = p10 + p01
    delta = p10 - p01
    if delta <= 0 or pd <= 0:
        return math.inf  # type: ignore[return-value]
    za = sps.norm.ppf(1 - alpha / 2)
    zb = sps.norm.ppf(power)
    n = (za * math.sqrt(pd) + zb * math.sqrt(pd - delta * delta)) ** 2 / (delta * delta)
    return int(math.ceil(n))
