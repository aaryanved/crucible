# 0003: Virtual clock with quantised real planner latency

**Decision.** Simulation time is an integer tick count (10 ms per tick). The
planner is timed in real wall-clock time, but that measurement enters the
simulation only as a binary, quantised outcome. If the planner answered
within its budget, its trajectory is accepted at the next tick boundary
(`issue + 1`). If it was late, the miss policy engages at
`issue + deadline_ticks` and the planner stays busy for
`ceil(elapsed / 10 ms)` ticks, so planning ticks inside that window are
skipped and also count as misses. The per-cycle outcome sequence is recorded
with every run and folded into the state fingerprint;
`SimConfig::latency_replay` re-imposes a recorded sequence to reproduce any
run bit for bit on any host.

**Alternatives.**
(a) Fully virtual compute (count instructions, charge a fixed cost per
call): deterministic, but not compute-in-the-loop at all.
(b) Logical execution time (always apply at the deadline): deterministic,
but a larger budget then adds latency to every decision, so for a fast
planner a bigger budget is strictly worse and the sweep stops measuring
compute pressure.
(c) Apply at `issue + ceil(elapsed / tick)`: models sub-deadline latency,
but any scheduler hiccup over 10 ms moves a trajectory by a tick. We first
built this. Under a 10-process load a single 11 ms PDM call changed 7 of
200 fingerprints between otherwise identical runs, so it was dropped.
(d) Real-time simulation: non-reproducible and slow.

**Reason.** The chosen rule keeps wall-clock noise out of the state except at
the one place the system is meant to measure it: whether the planner met
its deadline. A planner comfortably inside its budget produces bit-identical
runs regardless of host load. A planner near its budget has genuinely
timing-dependent behaviour; that behaviour is recorded, attributed to
deadline misses in the metrics, and replayable, not hidden.

**Cost.** Latency below the deadline is not modelled: a 25 ms answer
under a 30 ms budget is treated like a 1 ms answer. The budget is therefore
a hard contract ("the output is usable at the next control tick if it
arrives within B"), not a latency model.

**What would change it.** Needing to study sub-deadline latency effects
(e.g. a controller sensitive to 20 ms versus 50 ms of staleness). That would
mean adding a separate, explicitly configured actuation-latency parameter,
still deterministic, rather than using measured time.
