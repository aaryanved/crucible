# 0008: JetStream work queue with leases; results flow back through the queue

**Decision.** Tasks are published to a JetStream work-queue stream with one
durable pull consumer shared by all workers. A delivery is a lease:
`AckWait` (30 s by default) that the worker extends with `InProgress`
heartbeats every `AckWait/3` while the engine runs. A worker acknowledges a
task only after its result has been published (with a publish ack) to a
per-run results subject. The orchestrator is the only Postgres writer: it
drains results in batches of up to 256, writes them with one idempotent
round trip, and acknowledges the messages afterwards.

**Alternatives.** Workers write results to Postgres directly; a Postgres
table as the queue (`SELECT ... FOR UPDATE SKIP LOCKED`); Redis streams;
Kubernetes Jobs per scenario.

**Reason.** Leases make worker death a non-event: an unacknowledged task is
redelivered after `AckWait`, which the chaos test exercises by SIGKILLing a
third of the workers mid-suite and requiring identical results. Acking only
after the result is durable means a crash can cause a duplicate, never a
loss; duplicates are harmless because result writes are idempotent on task
id and a disagreeing duplicate raises a `determinism_mismatch` alert.
Routing results through the queue keeps Postgres connections to one process,
batches writes, and makes JetStream the buffer during a database outage. The
orchestrator additionally spools to local disk and replays when Postgres
returns, so a long outage does not hold unbounded unacked messages. A
Postgres-backed queue would have made the database a hard dependency for
running scenarios at all, which is exactly the outage we want to survive.

**What would change it.** A deployment where workers cannot reach NATS but
can reach Postgres; or scale beyond a single JetStream cluster's throughput
(far above what the engine needs: a 1,000-scenario suite is a few thousand
messages).
