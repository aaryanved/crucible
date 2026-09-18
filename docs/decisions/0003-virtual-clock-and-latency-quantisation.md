# 0003: Virtual clock with quantised real planner latency

**Decision.** Simulation time is an integer tick count (10 ms per tick). The
planner is timed in real wall-clock time; that measurement enters the
simulation only as `latency_ticks = max(1, ceil(elapsed / 10 ms))`. On-time
outputs take effect at `issue + latency_ticks`; a late planner triggers the
miss policy at `issue + deadline_ticks` and keeps its core busy for
`latency_ticks`, so planning ticks inside that window are skipped (and
counted as misses). The latency sequence is recorded per run and folded into
the state fingerprint; `SimConfig::latency_replay` re-imposes a recorded
sequence to reproduce any run bit for bit.

**Alternatives.** (a) Fully virtual compute (count instructions or charge a
fixed cost per call): deterministic, but not compute-in-the-loop at all.
(b) Logical execution time (always apply at the deadline): deterministic,
but the budget then adds latency to every decision, so a larger budget is
strictly worse for a fast planner and the sweep stops measuring what we care
about. (c) Real-time simulation: non-reproducible and slow.

**Reason.** Quantisation keeps wall-clock noise out of the state everywhere
except where it is the thing being measured. For planners that respond within
one tick (the common case), the outcome is exactly `latency_ticks = 1` and runs
are bit-identical regardless of host speed. Near a deadline the outcome is
genuinely timing-dependent; that is recorded, attributed and replayable
instead of hidden.

**What would change it.** A requirement to certify runs as reproducible
across hosts even for planners that sit on the deadline boundary; then the
replay sequence would have to be the primary artefact, measured once on the
reference hardware.
