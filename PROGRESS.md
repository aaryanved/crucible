# Progress

## Status
Phase 1 (foundation) in progress.

## Done
- Engine core (C++20): virtual clock, kinematic bicycle ego with jerk and
  steering-rate limits, trajectory tracker, lane map with spatial grid,
  log-replay + reactive (IDM/MOBIL) agents, metrics, zstd binary trace,
  rolling state fingerprint, arena-allocated zero-allocation tick loop.
- FlatBuffers scenario schema; deterministic synthetic generator (10 categories).
- `crucible-sim` CLI: gen, gen-suite, run (with --repeat determinism check), info, trace-dump.
- Unit tests (22), CI workflow (build, tests, 10x repeated-run fingerprint check).

## Next
- nuPlan converter (range-read the public mini split; 200 scenarios).
- Phase 2: PDM planner, Postgres, Go `crucible run`.

## Decisions
See docs/decisions/0001-0005.
