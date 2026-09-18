# Progress

## Status
Phases 1 and 2 complete. Next: Phase 3 (compute in the loop).

## Done
### Phase 1: foundation
- Engine core (C++20): virtual clock, kinematic bicycle ego with jerk and
  steering-rate limits, trajectory tracker, lane map with spatial grid and
  lazy drivable raster, log-replay agents, metrics, zstd binary trace,
  rolling state fingerprint, arena-allocated zero-allocation tick loop.
- FlatBuffers scenario schema; deterministic synthetic generator (10 categories).
- nuPlan: range-read fetcher (public bucket) and converter; `nuplan-200`
  suite (200 windows from 10 Las Vegas mini logs).
- `crucible-sim` CLI: gen, gen-suite, run (--repeat determinism check), info,
  trace-dump, serve (worker protocol).
### Phase 2: core simulation
- Reactive agents: log-speed tracking bounded by IDM, MOBIL lane changes,
  logged lane-change intents, seeded per-agent parameter jitter.
- Metrics documented in docs/metrics.md.
- PDM-style planner (planners/pdm_baseline), SDK header (planners/sdk).
- Go `crucible run --suite --planner`: engine worker pool, Postgres
  (runs/tasks/results/cache/alerts), content-addressed result cache,
  per-category metrics table.
- Tests: 23 engine tests incl. 200-scenario PDM stability; Go cache key tests.
- Throughput (PDM, one core): 553x real time synthetic, 204x nuPlan.

## Next
- Phase 3: out-of-process planner (shm SPSC ring + futex), cgroup quota,
  miss policies end to end, determinism CI across two base images, budget sweep.

## Decisions
docs/decisions/0001-0005.

## Environment notes
- Toolchain via Homebrew: go, flatbuffers, postgresql@17, nats-server,
  onnxruntime, colima + docker. Python venv at .venv (python3.12).
- Local Postgres: `postgres:///crucible` (override with CRUCIBLE_DB).
- nuPlan data in data/nuplan (gitignored); regenerate with `make nuplan`.
