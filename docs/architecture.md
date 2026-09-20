# Architecture

Crucible answers one question: did this planner change make driving better
or worse, under the compute it will actually get? Everything below serves
that loop: run two planner builds over the same scenarios, in real
separate processes under real CPU limits, with a deterministic simulated
world, and decide with statistics whether the difference is real.

```mermaid
flowchart LR
  subgraph data[Scenario data]
    NP[nuPlan logs<br/>pipelines/nuplan] --> PK
    SY[synthetic generator<br/>pipelines/synthetic] --> PK
    PK[(scenario packs<br/>FlatBuffers, content-addressed)]
  end

  CLI[crucible CLI<br/>run / compare / bisect] --> ORCH
  subgraph control[Control plane]
    ORCH[orchestrator<br/>shard, cache, publish] -->|tasks| JS[(NATS JetStream<br/>work queue + leases)]
    JS -->|results| ORCH
    ORCH -->|batched idempotent writes| PG[(Postgres<br/>runs, tasks, results, cache, alerts)]
    API[API + SSE] --> PG
    AGG[aggregator<br/>bootstrap, BH, SPRT] --> PG
  end

  subgraph worker[Worker, one per host, N slots]
    W[worker loop<br/>lease, heartbeat, verify] --> E1
    subgraph engine[crucible-sim, one per slot]
      E1[virtual clock 10 ms<br/>ego + agents + metrics]
      E1 <-->|shared-memory SPSC ring<br/>futex wakeups| P1
    end
    P1[planner host<br/>cgroup CPU/mem quota<br/>or sandbox container]
  end

  JS -->|pull| W
  W -->|result| JS
  PK --> OS[(object store<br/>R2 / MinIO)]
  OS -->|packs, verify sha256| W
  W -->|sampled traces| OS
  API --> OS
  WEB[web: report, replay, budget curve] --> API
```

## The loop, end to end

1. **Scenario packs.** A pack is one FlatBuffers buffer: lane graph, the
   logged ego drive (the expert) and logged agents
   (`engine/schema/scenario.fbs`). Packs come from nuPlan logs or from the
   deterministic generator, and are stored and cached by the SHA-256 of
   their bytes. [ADR 0002](decisions/0002-flatbuffers-for-scenario-packs.md),
   [ADR 0005](decisions/0005-synthetic-scenarios-and-dataset-access.md).
   Packs carry the lane graph and the drivable polygons beside it (car
   parks, pickup zones, junction interiors;
   [ADR 0013](decisions/0013-drivable-ground-beyond-lanes.md)).
   The nuPlan converter drops tracks that overlap the logged ego at the
   same instant (labelling artefacts) and extends tracks that never move
   while observed back to the start of the window, so a planner running
   ahead of the expert's timing does not meet parked cars that appear a
   few metres in front of it.
2. **Orchestrator.** `crucible run` resolves a suite, computes a cache key
   per scenario (pack hash, planner build, config, seed, engine build) and
   serves hits straight from Postgres
   ([ADR 0007](decisions/0007-result-cache-key.md)). Misses become tasks on
   a JetStream work queue. Locally the same code runs against a pool of
   engine processes without NATS.
3. **Workers** pull tasks, hold a lease while they work (heartbeating
   `InProgress`), fetch and verify the pack (refetch once on a hash
   mismatch, then quarantine), run the engine, upload the trace if the
   scenario is flagged or in the 2% sample, publish the result, and only
   then acknowledge. A dead worker's lease expires and the task goes to
   someone else ([ADR 0008](decisions/0008-work-queue-leases-and-result-path.md)).
4. **Engine** (`engine/`, C++20). A 10 ms virtual clock drives a kinematic
   bicycle ego, IDM/MOBIL background vehicles (replayed pedestrians,
   cyclists and objects pause their log playback rather than step into the
   ego) and the metric accumulator out
   of one arena, with no allocation in the tick loop. Every 100 ms it asks
   the planner for a trajectory. It measures the real time the planner took
   but lets only the on-time/late outcome enter the simulation
   ([ADR 0003](decisions/0003-virtual-clock-and-latency-quantisation.md)).
   A late planner triggers the configured miss policy (`reuse_last`,
   `hold`, `fallback_controller`).
5. **Planner** runs in a separate process: the planner host behind a
   shared-memory ring ([ADR 0006](decisions/0006-shared-memory-ring-for-planner-ipc.md)),
   in its own cgroup v2 with a CPU quota and memory limit, or, for submitted
   images, inside a locked-down container
   ([ADR 0009](decisions/0009-untrusted-planner-sandbox.md)). Hangs, crashes and
   OOM kills are tagged as faults, never hidden.
6. **Results** flow back through JetStream to the orchestrator, which writes
   them to Postgres in batches, idempotently on task id. A retried task
   that produces a different fingerprint raises a determinism alert instead
   of overwriting. If Postgres is down, results spool to disk and replay on
   recovery.
7. **Aggregator** (`aggregator/`, Python) pairs the two runs by scenario,
   bootstraps every metric delta, controls the false discovery rate across
   the metric family, ranks scenarios by divergence and runs a sequential
   test. `crucible compare --sequential` stops a comparison as soon as that
   test decides; `crucible bisect` walks a commit range on a sensitivity-ranked
   smoke suite.
8. **Web** (`web/`) opens on the worst regression, replays both runs side by
   side on a canvas with a latency strip, and shows the collision-vs-budget
   curve.

## Components and where they live

| component | language | path | notes |
|---|---|---|---|
| engine core | C++20 | `engine/src` | clock, ego, agents, metrics, trace, IPC |
| engine binary | C++20 | `engine/cli` | `crucible-sim run / serve / gen / ipc-bench` |
| planner SDK | C++20 | `planners/sdk` | one header, `crucible/planner_sdk.hpp` |
| reference planners | C++20 / PyTorch+ONNX | `planners/pdm_baseline`, `planners/learned` | |
| planner host | C++20 | `planners/host` | the process on the other side of the ring |
| scenario pipelines | C++ / Python | `pipelines/` | synthetic generator, nuPlan fetch + convert |
| orchestrator, worker, CLI | Go | `orchestrator/` | `crucible run / worker / compare / bisect / api` |
| API | Go | `api/` | REST + SSE, trace decoding |
| statistics | Python | `aggregator/` | bootstrap, BH, SPRT, power, sensitivity |
| frontend | React + TS | `web/` | canvas replay |
| deployment | Docker, compose, Fly | `deploy/` | images, sandbox profile, observability |

## Determinism

Same pack + planner build + config + seed gives a bit-identical rolling
state fingerprint on macOS/arm64, Debian/glibc and Alpine/musl. See
[determinism.md](determinism.md) for how, and for what breaks it.

## Observability

Workers and the API export Prometheus metrics: queue depth and in-flight
leases, task duration, per-scenario deadline miss rate, IPC overhead, cache
hits and lookups, planner faults, determinism mismatches, and spooled traces
and results. OpenTelemetry spans cover a run and each task delivery. The
Grafana dashboard (`deploy/observability/grafana`) and the four alert rules
(`deploy/observability/alerts.yml`, each with a promtool unit test) are code.

## Failure modes and the tests that cover them

| failure | handling | test |
|---|---|---|
| worker dies mid-task | lease expires, task redelivered, idempotent write | `orchestrator/pkg/dist: TestChaosKillThirdOfWorkers` |
| planner hangs | hard wall-clock kill, `planner_timeout` | `engine/tests/test_ipc.cpp: HungPlannerIsKilledAndTagged`; sandbox: `deploy/sandbox/test_sandbox.sh` |
| planner OOM | cgroup/container OOM caught, `planner_oom` + high-water mark | `test_ipc.cpp: OomIsTaggedWithHighWaterMark`; `test_sandbox.sh` |
| corrupt scenario pack | hash mismatch, refetch once, quarantine, run `partial` | `dist: TestCorruptPackQuarantinedAndSuitePartial` |
| object store errors | jittered backoff, local trace spool, upload on recovery | `dist: TestObjectStoreOutageBuffersTraces` |
| Postgres unavailable | results spooled to disk, replayed on recovery | `dist: TestPostgresOutageSpoolsAndReplays` |
| duplicate delivery | idempotent on task id, mismatch alert | `dist: TestDuplicateDeliveryIdempotentAndMismatchAlerts` |
| nondeterminism from a code change | 3x repeat + cross-platform digest, build fails | `.github/workflows/determinism.yml` (`canary` job proves it fails) |
