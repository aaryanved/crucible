import numpy as np
import pytest
from scipy import stats as sps

from crucible_agg.stats import benjamini_hochberg, mcnemar_sample_size, paired_bootstrap, sprt_discordant


def test_bh_matches_scipy():
    rng = np.random.default_rng(1)
    p = list(rng.uniform(0, 0.2, size=25))
    np.testing.assert_allclose(benjamini_hochberg(p), sps.false_discovery_control(p, method="bh"), rtol=1e-12)


def test_bootstrap_ci_covers_true_mean():
    rng = np.random.default_rng(2)
    covered = 0
    for trial in range(60):
        a = rng.normal(0, 1, 200)
        b = a + rng.normal(0.3, 1, 200)
        r = paired_bootstrap(a, b, resamples=2000, seed=trial)
        covered += r.ci_low <= 0.3 <= r.ci_high
    assert covered >= 52  # ~95% nominal


def test_bootstrap_null_p_values_not_small():
    rng = np.random.default_rng(3)
    ps = [paired_bootstrap(x := rng.normal(0, 1, 150), x + rng.normal(0, 1, 150), resamples=2000, seed=i).p_value
          for i in range(80)]
    assert np.mean(np.array(ps) < 0.05) < 0.12


def test_sprt_decides_both_ways():
    assert sprt_discordant([1] * 20).decision == "regression"
    assert sprt_discordant([-1] * 20).decision == "no_regression"
    assert sprt_discordant([0] * 50).decision == "undecided"


def test_mcnemar_sample_size_monotone():
    assert mcnemar_sample_size(0.05, 0.01) < mcnemar_sample_size(0.03, 0.01) < mcnemar_sample_size(0.02, 0.01)
