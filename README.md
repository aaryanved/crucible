# Crucible

![Crucible replay: two planners on the same nuPlan intersection, clock-synced, with per-call latency strips](docs/img/replay.gif)

**Crucible tells you whether a planner change made driving better or worse under the compute it will actually get:** it runs the planner as a separate, CPU-limited process inside a deterministic driving simulation, enforces a real millisecond deadline on every decision, and compares two versions with paired statistics across thousands of scenarios.

**Live demo: [crucible-psi-olive.vercel.app](https://crucible-psi-olive.vercel.app)**. It opens on a real comparison (the rule-based planner against its own high-fidelity configuration, both held to 0.1 of a core and a 30 ms budget on converted nuPlan logs). No login.

## Architecture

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

The simulation clock is virtual (10 ms ticks); the planner is a real process
under a real CPU quota, and its measured response time is quantised into the
virtual timeline: an answer inside the budget takes effect at the next tick,
a late one triggers the configured miss policy. Wall-clock time touches the
simulation nowhere else, so every run is reproducible bit for bit, and the
per-cycle deadline outcomes are recorded so even a run that hit its deadline
boundary can be replayed exactly. Details in [docs/architecture.md](docs/architecture.md)
and [docs/determinism.md](docs/determinism.md); the reasoning behind each
choice is in [docs/decisions](docs/decisions).

## Results at a glance

<!-- results -->
| | |
|---|---|
| **The demo's finding** | Giving PDM a larger search (more proposals, finer collision checks) under the same 0.1-core, 30 ms budget makes it miss its deadline on almost every cycle; collisions go from 0.130 to 0.435 of scenarios (q = 0.0001), and the sequential test calls the regression after 7 scenarios. |
| **Compute matters** | High-fidelity PDM at 0.1 core on nuPlan: collision rate 12.0% at a 100 ms budget, 24.0% at 30 ms, 46.5% at 10 ms. The fallback-braking miss policy cuts at-fault collisions to 0.0% at 20 ms and pays for it in progress. |
| **Throughput** | 558× real time per core with PDM on synthetic scenarios, 198× on converted nuPlan logs; 3284× across 10 cores. |
| **Determinism** | 0 mismatches over 40,000 runs on 4 platforms (macOS/arm64, glibc and musl on arm64, musl on x86-64): one suite digest everywhere. |
| **Compute in the loop** | Engine↔planner IPC p99 4 µs; deadline overshoot p99 0.987 ms; planners sandboxed with cgroup quotas or locked-down containers. |
| **Scale** | 1,000 scenarios × 2 planner versions on 8 workers: p95 15.1 s cold, 0.7 s from cache. Report API p95 7.6 ms. Traces ≤ 247 KB. |
| **Statistics** | An injected regression adding 2.5 points of collisions reaches 90% detection power at 500 scenarios; the SPRT makes the same call on 101 scenarios on average (80% fewer) with a 5% false-alarm rate under the null. |
<!-- /results -->

Everything above is produced by scripts in `bench/` from a clean checkout; the
full tables, plots and reproduction commands are in
[bench/RESULTS.md](bench/RESULTS.md).

## Quick start

Requirements: CMake ≥ 3.24 and a C++20 compiler, zstd, FlatBuffers (`flatc`),
Go ≥ 1.27, Python 3.12, Node 22. On macOS: `brew install cmake zstd
flatbuffers go python@3.12 node onnxruntime`; on Debian/Ubuntu:
`apt install build-essential cmake libzstd-dev flatbuffers-compiler
libflatbuffers-dev golang python3.12-venv nodejs` (ONNX Runtime is optional
and only needed for the learned planner).

```sh
git clone https://github.com/aaryanved/crucible && cd crucible
make demo
```

`make demo` builds the engine and CLI, generates 60 synthetic scenarios,
runs PDM against PDM with an injected perception-latency regression, prints
the paired-statistics report, and serves the report and replay at
http://localhost:4173. No dataset download, no database.

The full system:

```sh
make all test                          # engine, planners, Go CLI; unit, chaos and fault tests
docker compose -f deploy/compose.yml up -d --scale worker=4    # Postgres, JetStream, MinIO, API, workers, Grafana
bin/crucible run --suite synthetic-200 --planner pdm            # local engine pool, results in Postgres
bin/crucible run --distributed --suite synthetic-200 --planner pdm
bin/crucible compare --suite synthetic-1000 --planner-a pdm --planner-b "pdm:headway=1.0" --sequential
bin/crucible bisect --good <sha> --bad HEAD --smoke data/suites/smoke --suite synthetic-1000
make nuplan                            # optional: 200 scenarios from public nuPlan logs (~2.5 GB)
```

Writing a planner: implement the three-method interface in
[`planners/sdk/include/crucible/planner_sdk.hpp`](planners/sdk/include/crucible/planner_sdk.hpp)
(`planners/sdk/examples/straight_planner.cpp` is the smallest example),
register it, and run it in-process, as a separate process
(`--isolation process`) or as a sandboxed container image (`--isolation container`).

## Repository

| path | what |
|---|---|
| `engine/` | C++20 simulator: virtual clock, kinematic ego, IDM/MOBIL agents, metrics, traces, shared-memory IPC |
| `planners/` | SDK header, PDM-style rule-based planner, learned planner (PyTorch → ONNX), planner host |
| `pipelines/` | synthetic scenario generator; nuPlan fetch and conversion |
| `orchestrator/`, `api/` | Go: CLI, JetStream work queue, workers, Postgres store, cache, REST/SSE API |
| `aggregator/` | Python: paired bootstrap, Benjamini–Hochberg, SPRT, power, smoke suites |
| `web/` | React + TypeScript report and canvas replay |
| `bench/` | benchmark scripts and [RESULTS.md](bench/RESULTS.md) |
| `deploy/` | Dockerfiles, compose stack, sandbox seccomp profile, Prometheus/Grafana as code |
| `docs/` | [architecture](docs/architecture.md), [metrics](docs/metrics.md), [determinism](docs/determinism.md), [decisions](docs/decisions) |

## Known limitations

- **No traffic signals.** nuPlan logs carry traffic-light states, but the converter drops them and neither the agents nor the planners model signals. At signalised intersections the expert stops for reds the planners cannot see, which depresses progress ratios and can put PDM into cross traffic. Treat intersection categories on `nuplan-200` accordingly.
- **Drivable area is the union of lane corridors.** Parking lots, pickup zones and other generic drivable polygons in the nuPlan map are not converted, so manoeuvres there count as off-road.
- **Simple world model.** The ego is a kinematic bicycle with actuator rate limits, with no tyre or load-transfer dynamics. Agents are IDM/MOBIL bounded by their logged speed profile and lane-change intents, with no occlusion or perception model. Perception error exists only as the explicit falsification perturbations.
- **At-fault classification is a geometric heuristic** (who hit whom, lateral approach rates). It does not reason about right of way.
- **Sub-deadline latency is not modelled.** Any answer within budget takes effect at the next 10 ms tick; the budget is a contract, not a latency model ([ADR 0003](docs/decisions/0003-virtual-clock-and-latency-quantisation.md)).
- **Determinism holds while planners meet their deadlines.** A call that lands on its deadline can go either way from run to run. That outcome is recorded with the run and replayable, but it is not reproducible from scratch on a different host. Cross-platform determinism is verified for the engine and PDM; the learned planner's ONNX kernels differ by CPU architecture, so its runs are reproducible per ISA only.
- **The learned planner is a weak baseline.** It is a 200k-parameter MLP trained by imitation and DAgger. In closed loop it collides roughly three to four times as often as PDM (see experiment 2). It exists to exercise the ONNX path and to have a second planner with a different compute profile, not as a competitive planner.
- **Data coverage.** nuPlan evaluation covers 200 scenarios from 10 Las Vegas mini-split logs, and training uses 10 other logs. Waymo Open Motion is not supported ([ADR 0005](docs/decisions/0005-synthetic-scenarios-and-dataset-access.md)). nuPlan is CC BY-NC-SA 4.0, so derived data is for non-commercial use.
- **Measurement hosts.** Benchmarks ran on one 10-core Apple M4 laptop, with Linux measurements inside a Colima VM. Core scaling stops at 10 cores, not 16, and the x86-64 determinism row ran under emulation.
- **Deployment.** The public page is a static, precomputed comparison. The live control plane and workers run from `deploy/compose.yml` but are not hosted, and R2 has only been exercised through MinIO's identical S3 API ([ADR 0010](docs/decisions/0010-deployment-shape.md)).
- **Sandbox boundary.** Submitted planners run in containers with a tight seccomp profile, not in VMs; kernel-level escapes are out of scope ([ADR 0009](docs/decisions/0009-untrusted-planner-sandbox.md)). cgroup CPU quotas for `--isolation process` need a host or privileged container with cgroup v2 delegation.
