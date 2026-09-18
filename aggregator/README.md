# Aggregator

Statistics for comparing two runs of the same suite (planner A vs planner B).

* **Pairing.** Scenarios are paired by id; every test works on the
  per-scenario difference `B − A`, which removes scenario difficulty.
* **Paired bootstrap.** For each metric, 10,000 resamples of the paired
  differences give a percentile 95% CI of the mean delta. The p-value
  resamples the null-centred differences and counts means at least as
  extreme as the observed one.
* **False discovery rate.** Benjamini–Hochberg across the metric family
  (10 metrics, `crucible_agg/compare.py:METRICS`); a metric is significant
  at q < 0.05.
* **Scenario divergence.** A signed score per scenario (weighted,
  scale-normalised sum of metric deltas, positive = B worse); the report
  lists scenarios by score so it opens on the worst regression.
* **Sequential test.** Wald SPRT on the sign of the divergence score over
  discordant scenarios (|score| ≥ 1, a material change) (H0: P(B worse) = 0.5, H1: 0.75, α = 0.05, β = 0.2),
  used for early suite termination.
* **Sensitivity / smoke suite.** For a set of reference runs, each
  scenario's score variance (plus squared mean) across all run pairs; the
  top-k (with one per category) form the smoke suite used by `crucible bisect`.

```
python -m crucible_agg compare --a RUN_A --b RUN_B --save my-comparison
python -m crucible_agg smoke --runs R1,R2,R3 --k 40 --from data/suites/synthetic-1000 --out data/suites/smoke
```
