# 0012: Traffic signals as per-lane state tracks with stop-line positions

**Decision.** A signal is a state track (unknown/green/yellow/red at the
10 Hz log rate) attached to the lane whose entry it controls, plus the
position of its stop line along that lane (`stop_s`). In nuPlan the lane is
a connector through an intersection and `stop_s` is the centre of the
map's stop polygon projected onto the connector. Planners receive the state
and stop line of the nearest 64 signalled lanes in every observation (SDK
ABI 5). Background agents are not given signals: reactive agents track
their logged speed profiles (bounded by IDM), and the humans in the log
already stopped for their reds. The metric counts the front bumper crossing
a stop line on red.

**Alternatives.** Stop lines at connector starts (the first version of
this decision); signal heads as map objects with full stop-polygon
geometry; per-agent signal compliance logic in the agent model; leaving
signals out.

**Reason.** Lane-level state is what nuPlan logs (`traffic_light_status`
per lane connector per frame). Connector baselines in the Las Vegas map
start several metres before the painted line, so taking the connector start
as the stop line put a queued ego already past it: in 90 s drives the
logged ego starts 5 m into a red connector, and a planner that considered
itself past the line drove into cross traffic while the expert waited.
Projecting the stop polygon fixes the geometry with one number per signal.
The polygons are deep, so a queued car often sits a metre or two past
their centre; the planners therefore hold when slow and less than 5 m past
a red line, and the metric never counts the starting position. Agents
already carry the logged human behaviour at signals, and giving them their
own compliance logic would fight the log. With stop lines, PDM ignoring
signals runs a red in 6.0% of `nuplan-200` scenarios and 28% of the 90 s
`nuplan-long` drives; obeying them, 0% and 4% (`pdm:signals=0` is the
ablation).

**What would change it.** Maps whose stop lines are not unique per
connector (several lines on one lane), or sensor-level evaluation where the
planner must perceive the signal rather than be told its state; then
signals become objects with a perception model and an error rate.
