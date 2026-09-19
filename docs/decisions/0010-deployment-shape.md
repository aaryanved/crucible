# 0010: Deployment shape and what the public demo runs

**Decision.** The public demo is a static site: the web app plus a
precomputed flagship comparison (report JSON, decoded traces for the most
divergent scenarios on both sides, and the measured compute-budget curves),
served from a CDN with no login and no backend. The full system (API,
orchestrator, JetStream, Postgres, S3-compatible object store, workers,
Prometheus, Grafana, Jaeger) ships as container images and a compose file
(`deploy/compose.yml`), verified end to end locally with containerised
workers.

**Alternatives.** A live control plane on a small always-on host with
autoscaled spot workers behind the public page; a serverless API reading
Postgres.

**Reason.** The landing page has to load instantly and never show an empty
or half-finished state, and its content changes only when a new comparison
is published. A precomputed dataset served from a CDN meets that at zero
running cost, and it cannot fall over under traffic. Every number on it is
produced by the same code paths as a live run (`bench/export_demo.py` runs
the engine and the aggregator), so nothing is mocked. The live system still
has its own UI path: with `VITE_API` set, the same frontend reads the API
and streams run progress over SSE.

**What is not deployed.** No cloud account with compute and object storage
was available to this build, only static hosting. So there is no
always-on control plane and no spot-worker autoscaling group, and the R2
backend has been exercised through MinIO, the same S3 API, but not against
Cloudflare itself. The pieces this needs already exist: the worker image,
stateless workers that lease work and tolerate being killed (spot
interruption is the chaos test), `CRUCIBLE_OBJECTS=s3://bucket?endpoint=<account>.r2.cloudflarestorage.com`
for R2, and the Prometheus alert for queue backlog as the scaling signal.

**What would change it.** A cloud account. Then: API + orchestrator + NATS on
one small instance, managed Postgres, R2 for packs and traces, and a worker
autoscaling group on spot capacity scaled on `crucible_queue_depth`, with the
static page switching to the live API for anything newer than the
precomputed comparison.
