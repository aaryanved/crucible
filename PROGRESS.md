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

### Phase 3: compute in the loop (done)
- Out-of-process planner host behind a shared-memory SPSC ring with futex
  wakeups (ipc-bench: p99 3 us round trip). Identical fingerprints to in-process.
- cgroup v2 per-planner cpu.max / memory.max (engine moves itself into a leaf
  to delegate controllers); OOM detection via memory.events, high-water via
  memory.peak; RLIMIT_AS fallback; hard wall-clock kill -> planner_timeout.
- Miss policies reuse_last / hold / fallback_controller; deadline_miss_rate
  and stale_decision_fraction; post-fault cycles count as misses.
- Determinism: macOS arm64, Debian (glibc) and Alpine (musl) produce the same
  suite digest for synthetic-200 and nuplan-200. determinism.yml workflow
  with a canary that must fail on a nondeterministic planner.
- Budget sweep (bench/budget_sweep.py, bench/budget_sweep_pdm.png): PDM
  high-fidelity config at 0.1 core; collision rate rises monotonically as the
  budget falls 100 -> 10 ms (nuPlan 0.12 -> 0.47, synthetic 0.05 -> 0.09).

### Phase 4: distribution (done)
- JetStream work queue with lease/heartbeat/redelivery; results stream back to
  the orchestrator, which batch-writes idempotently and spools to disk while
  Postgres is down. Content-addressed packs in object storage (FS / S3/R2 via
  minio-go) with hash verification, refetch-once, quarantine.
- Trace sampling: flagged scenarios + 2% deterministic sample; failed uploads
  spooled locally and retried.
- Go tests (orchestrator/pkg/dist): chaos kill-a-third, Postgres outage,
  object store outage, corrupt pack quarantine, duplicate delivery.
- bench/suite_latency.py: 1,000 scenarios x 2 versions, 8 workers:
  cold p95 14.9 s, warm p95 0.6 s.

### Phase 5: statistics (done)
- aggregator/crucible_agg: paired bootstrap (10k), BH FDR across 10 metrics,
  scenario divergence ranking, SPRT on material discordance, McNemar power,
  sensitivity-ranked smoke suites. Go ports of divergence/SPRT (cross-checked).
- CLI: crucible compare (runs or planners, --sequential), smoke, bisect
  (git worktree per commit, smoke suite, full-suite confirmation).
- Validation test (aggregator/tests/test_regression_detection.py): injected
  perception-latency regression (+2.5 pt collision rate); predicted n=615 at
  alpha/10; empirical power 0.95 at n, 0.11 at n/4.

### Phase 6: reliability, security, observability (done)
- isolation=container: no network, read-only rootfs, cap-drop ALL, seccomp
  allowlist, pids limit, per-planner uid, docker-kill hard kill, OOM via
  docker inspect. deploy/sandbox/test_sandbox.sh (CI job `sandbox`): escape
  probe contained, identical results in/out, hang killed, OOM detected.
- Threat model: docs/decisions/0009.
- Prometheus metrics (queue depth, task duration, deadline miss rate, IPC
  overhead, cache hit ratio, faults, mismatches, spools); OTel run/task spans;
  Grafana dashboard as code; 4 alert rules with promtool unit tests.
- API server (crucible api): runs, results, comparisons, decoded traces, SSE.
- deploy/compose.yml: full stack verified (4 containerised workers, MinIO,
  JetStream, Postgres, Prometheus scraping all targets, Jaeger spans).
- docs/architecture.md (diagram + failure-mode test table), docs/determinism.md.

## Next
- Phase 7: web frontend (report, replay, latency strip, budget slider, SSE),
  static precomputed demo + deploy.

## Decisions
docs/decisions/0001-0009.

## Environment notes
- Toolchain via Homebrew: go, flatbuffers, postgresql@17, nats-server,
  onnxruntime, colima + docker. Python venv at .venv (python3.12).
- Local Postgres: `postgres:///crucible` (override with CRUCIBLE_DB).
- nuPlan data in data/nuplan (gitignored); regenerate with `make nuplan`.
