# Progress

## Status
All eight phases are complete. Live demo: https://crucible-psi-olive.vercel.app
(static, precomputed flagship comparison; no login). Results: bench/RESULTS.md.

## Phase summary
1. **Foundation.** C++20 engine (virtual 10 ms clock, kinematic bicycle
   ego, arena-allocated zero-allocation tick loop, deterministic math,
   zstd traces, rolling fingerprint); FlatBuffers scenario packs; synthetic
   generator (10 categories); nuPlan range-read fetcher + converter
   (`nuplan-200`).
2. **Core simulation.** IDM/MOBIL agents seeded from logs; full metric set
   (docs/metrics.md); PDM-style planner; planner SDK; Go `crucible run`
   with Postgres.
3. **Compute in the loop.** Out-of-process planner host over a
   shared-memory SPSC ring with futex wakeups; cgroup v2 CPU/memory
   limits; hard wall-clock kill; three miss policies; determinism CI
   across Linux images and macOS with a failing canary; budget sweep.
4. **Distribution.** JetStream work queue with leases and redelivery;
   content-addressed result cache; batched idempotent writes; object store
   with trace sampling and spooling; chaos and failure-mode tests.
5. **Statistics.** Paired bootstrap, BH FDR, divergence ranking, SPRT,
   sensitivity smoke suites, `crucible compare --sequential`,
   `crucible bisect`; injected-regression validation test.
6. **Reliability, security, observability.** Container sandbox
   (seccomp, no network, read-only, cap-drop, per-planner uid) with an
   escape-probe test; OTel spans; Prometheus metrics; Grafana dashboard
   and alert rules as code with promtool tests; architecture and
   determinism docs; compose stack verified end to end.
7. **Frontend.** Report opens on the worst regression; dual canvas replay
   on one clock with ghost egos; per-call latency strips; metric table
   with CI bars; live compute-budget curve; SSE runs view for a live API.
8. **Learned planner, falsification, benchmarks.** MLP planner
   (BC + 6 DAgger rounds, PDM teacher) via ONNX Runtime C++; seeded
   perturbations; CMA-ES falsification; all seven experiments plus
   performance targets in bench/RESULTS.md, rendered from bench/out by
   bench/make_results.py; README numbers checked by bench/check_readme.py.
9. **Traffic signals, drivable ground, long drives, demo.** Signals as per-lane state
   tracks with map stop lines (docs/decisions/0012), obeyed by both
   planners and scored by a red-light metric; 90 s nuPlan drives
   (`nuplan-long`, `make nuplan-long`) as the published comparison; the
   replay's default view is a chase camera over the drive, recorded for
   the README by web/scripts/record.mjs. Packs carry the map's drivable
   polygons beside the lane graph (docs/decisions/0013), so pickup zones
   and car parks are ground rather than off-road. The demo publishes two
   comparisons — the 90 s drives and the 200 short scenarios — switchable
   in the app and listed by /api/comparisons against a live control plane.

## Fixed after the first full pass
- PDM's leader gap added half a wheelbase instead of subtracting it, so it
  stopped 0.6 m inside stopped traffic: nuPlan collisions 13.5% -> 3.0%.
- Stop lines sat at connector starts, several metres behind the painted
  line, so a queued ego considered itself past a red and entered the
  junction.
- Progress projected onto the expert path within a 4 s window, reporting
  zero progress for a whole drive when the expert waited longer at a light.
- Converter artefacts: tracks overlapping the logged ego, and parked cars
  appearing only once the logging car's sensors saw them.

## Testing notes
- Each of the four bugs found by watching drives has a test that fails
  when the bug is put back: PDM's standoff, progress past a waiting
  expert, pedestrians yielding, and route-preferring lane projection.
- The pack writer (`write_scenario`) exists so scenarios can be built in
  code for those tests; a round-trip test keeps it honest.
- Converter geometry, the ego-overlap filter and parked-track persistence
  are covered by pipelines/tests; CI runs them, pyflakes and the web
  linter.

## Deliberately descoped (with decision records)
- Waymo Open Motion converter: licence-gated data, nothing to validate
  against (docs/decisions/0005).
- Hosted control plane, spot-worker autoscaling and real R2: no cloud
  account with compute and storage was available; the public demo is
  static and the full stack runs from deploy/compose.yml (docs/decisions/0010).
- Core scaling beyond 10 cores: the measurement host has 10.

## Not verified from this environment
- GitHub Actions runs. The repository is private and the GitHub CLI is not
  authenticated here, so workflow results could not be read. Every job's
  steps were run locally: engine tests natively and in Debian/Alpine
  images (arm64, and emulated x86-64 with tests off), Go tests including
  the chaos suite, aggregator tests, promtool rules, the sandbox script,
  the web build and the README check.

## Decisions
docs/decisions/0001-0012.

## Environment notes
- Toolchain via Homebrew: go, flatbuffers, postgresql@17, nats-server,
  onnxruntime, colima + docker (+ buildx, compose), prometheus (promtool).
- Python venv at .venv (python3.12); `make venv`.
- Local Postgres `postgres:///crucible` (override with CRUCIBLE_DB).
- nuPlan data in data/nuplan (gitignored): `make nuplan`; training logs and
  model: `make model`.
- Demo data: `make demo-data` then `cd web && npm run build`, deploy web/dist.
