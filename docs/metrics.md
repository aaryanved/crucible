# Metrics

Every scenario run produces the metrics below, computed in
`engine/src/metrics/metrics.cpp` from the simulated state at every 10 ms tick
(`k = 1..N`, `Δt = 0.01 s`). Suite-level aggregates are computed in
`orchestrator/pkg/report` and, for comparisons, in `aggregator/`.

Notation: `e_k` is the ego state after tick `k` (rear-axle pose `x, y, ψ`,
speed `v`, realised acceleration `a`); `B(e)` is the ego footprint, a
`L × W` rectangle centred half a wheelbase ahead of the rear axle; `B(o)` is
agent `o`'s box. `overlap(·,·)` is the separating-axis test for oriented
rectangles.

## Safety

**Collision (any).** `collisions` counts distinct agents `o` for which
`overlap(B(e_k), B(o_k))` holds at some tick. Each agent is counted once, at
first contact. `first_collision_s` is `k·Δt` of the first contact (−1 if none).

**At-fault collision.** Evaluated at first contact with each agent, in the
ego frame. Let `r_f` be the agent centre's forward offset from the ego
centre.

* not at fault if the ego is stopped or creeping (`v < 0.5 m/s`), or the agent is behind
  (`r_f < −L/4`, i.e. it ran into the ego);
* side contact (`|r_f| < L/4`): at fault iff the ego's lateral approach speed
  towards the agent exceeds the agent's approach speed towards the ego;
* otherwise (frontal contact, rear-ending by the ego): at fault.

This is a heuristic in the spirit of nuPlan's at-fault classification. It
does not reason about right of way.

**Time to collision.** Evaluated at 10 Hz (`k mod 10 = 0`) while
`v ≥ 0.5 m/s`. For each valid agent within `4v + 30` m whose centre is not
behind the ego centre, both boxes are projected forward at constant velocity
(ego along its heading at `v`, the agent at its `(vx, vy)`), and

    TTC_k = min over agents of min { τ ∈ {0, 0.1, …, 4.0} : overlap(B_e(τ), B_o(τ)) }

with `TTC_k = 4.0 s` (the horizon) when there is no conflict.
Reported: `min_ttc_s = min_k TTC_k`; `ttc_violation_fraction`, the fraction of
evaluated ticks with `TTC_k < 1.5 s`; and `ttc_hist`, a 41-bin histogram (0.1
s bins, last bin = no conflict within the horizon), i.e. the full
distribution.

**Drivable-area violation.** A tick violates if any of the four footprint
corners lies outside all drivable ground: lane corridors (points within half
a lane width of a lane centreline segment, not beyond the lane's ends) and
the map's drivable polygons — car parks, pickup zones and junction interiors
([ADR 0013](decisions/0013-drivable-ground-beyond-lanes.md)).
`drivable_violation_fraction = violating ticks / N`.

**Red-light violation.** A lane with a traffic signal (in nuPlan, a lane
connector through an intersection) has a stop line `stop_s` metres along it
(nuPlan: the stop polygon's centre projected onto the connector; synthetic
junctions: 0). Every tick, the point at the centre of the ego's front bumper
is matched to the lane containing it (heading-aware; where lanes overlap, as
junction connectors do near their start, a lane on the logged route wins). A violation is counted
while the lane's signal is red and the bumper crosses the stop line: moving
along the lane from `s < stop_s` to `s ≥ stop_s`, or entering the lane with
`stop_s ≤ s < stop_s + 3 m`. The starting position never counts. Reported:
`red_light_violations` (count); the aggregate is the fraction of scenarios
with at least one.

## Progress

The expert path is the polyline through the logged (human) ego positions.
The ego's rear axle is projected onto it every tick (windowed search that
cannot move backwards by more than two segments, and looks ahead at least 40
samples and 40 m, so it passes a stretch where the expert waited in place).

    ego_progress_m    = max(0, s(e_N) − s(e_0))
    expert_progress_m = arc length of the whole expert polyline
    progress_ratio    = clamp(ego_progress_m / expert_progress_m, 0, 2)

If the expert moved less than 1 m, `progress_ratio = 1`.

## Comfort

Thresholds are those of nuPlan's closed-loop comfort metric.

    yaw_rate_k = wrap(ψ_k − ψ_{k−1}) / Δt
    lat_acc_k  = v_k · yaw_rate_k
    jerk_k     = (a_k − a_{k−10}) / 0.1            (k ≥ 10)

A tick violates if `|jerk| > 4.13 m/s³`, `|lat_acc| > 4.89 m/s²`,
`|yaw_rate| > 0.95 rad/s`, `a > 2.40 m/s²` or `a < −4.05 m/s²`.
Reported: `comfort_violation_fraction`, `max_abs_jerk`, `max_abs_lat_accel`,
`max_abs_yaw_rate`. Jerk is differenced over 100 ms because the 10 ms
actuator-rate-limited signal is piecewise linear and would otherwise report
the rate limit itself.

## Rules

**Speed limit.** The limit at the footprint centre is the highest limit of
any lane corridor containing it. A tick is speeding if `v > limit + 0.5 m/s`.
Reported: `speeding_fraction` and `max_overspeed` (m/s).

## Compute in the loop

**Deadline miss rate.** Each planning tick (every `period`, default 100 ms)
is one cycle. A cycle is missed if the planner answered after its budget,
crashed or timed out, or could not be asked because it was still busy with
a late previous call.

    deadline_miss_rate = missed cycles / cycles

**Stale decision fraction.** A tick is stale if the ego is not tracking a
fresh plan: a miss policy is in effect (`reuse_last`, `hold`,
`fallback_controller`), or the active trajectory is older than
`period + budget`.

    stale_decision_fraction = stale ticks / N

## Suite aggregates

Over the `n` scenarios of a run:

| aggregate | definition |
|---|---|
| `collision_rate` | fraction of scenarios with `collisions > 0` |
| `at_fault_collision_rate` | fraction with `at_fault_collisions > 0` |
| `ttc_violation_rate` | fraction with `min_ttc_s < 1.5` |
| `drivable_violation_rate` | fraction with `drivable_violation_fraction > 0` |
| `red_light_violation_rate` | fraction with `red_light_violations > 0` |
| `mean_progress_ratio` | mean of `progress_ratio` |
| `mean_comfort_violation` | mean of `comfort_violation_fraction` |
| `mean_deadline_miss_rate` | mean of `deadline_miss_rate` |
| `mean_stale_decision_fraction` | mean of `stale_decision_fraction` |

Comparisons between two runs pair scenarios by id; see
[aggregator/README.md](../aggregator/README.md) for the paired bootstrap and
false-discovery-rate procedure.
