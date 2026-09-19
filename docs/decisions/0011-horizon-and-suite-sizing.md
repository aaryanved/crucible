# 0011: 15 s scenarios, 8 s planning horizon, and suite sizes from power

**Decision.** Scenarios are 15 s long at a 10 ms tick, planners plan every
100 ms over an 8 s horizon (80 points at 0.1 s), and suites are sized from
the effect they must detect: a smoke suite of ~40 sensitivity-ranked
scenarios for bisect steps, 200-scenario suites for routine comparisons,
and 1,000 scenarios for release gates. `crucible compare --sequential` stops
early when the SPRT decides.

**Alternatives.** Longer scenarios (nuPlan's closed-loop benchmark uses
15 s too; Waymo's sim agents use 8 s); shorter horizons; a single fixed
suite size for everything.

**Reason.** 15 s is long enough for an event (a cut-in, a hard brake, a
crossing) and its consequence, short enough that one scenario is ~40 ms of
engine time, and it matches the nuPlan log windows. An 8 s horizon covers a
stop from 20 m/s at a comfortable 2.5 m/s² with margin. The suite size is
set by statistics, not taste. Measured in `bench/detection.py`
(RESULTS.md, experiment 4): a regression that adds ~2.5 percentage
points of collisions to 30% of scenarios needs ~500 paired scenarios for
80% power under the full report procedure (all ten metrics, BH-controlled);
a 1-point effect is not reliably detectable even at 800. Collisions are
rare events and the paired design only learns from discordant scenarios,
so a 200-scenario suite is a smoke alarm for large regressions, not a
certificate. The SPRT reaches the same decision on ~20% of the scenarios on
average (experiment 5), which is why comparisons stream.

**What would change it.** A planner whose failure mode is a slow drift
(comfort, progress) rather than rare events. Those metrics have much
higher per-scenario signal and much smaller suites suffice, so
per-metric suite sizing would pay off. Also, cheaper scenarios: at 10×
engine speed, 5,000-scenario gates become routine.
