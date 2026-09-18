# 0006: Shared-memory SPSC ring with futex wakeups for planner IPC

**Decision.** The engine and an out-of-process planner communicate through
one POSIX shared-memory region holding two single-producer/single-consumer
rings of fixed-size SDK structs (observation in, trajectory out). Consumers
spin for 20 µs, then sleep on a 32-bit signal word with `futex` (Linux) or
`os_sync_wait_on_address` (macOS). The engine's wait on a response is a
timed futex wait that ends at the deadline.

**Alternatives.** gRPC or another RPC over a Unix socket; pipes with a
length-prefixed encoding; a shared-memory region guarded by a
process-shared mutex and condition variable.

**Reason.** The engine makes ~150 planning calls per simulated scenario and
runs hundreds of scenarios per second across a fleet; the IPC cost has to be
small against a 10 ms tick and, more importantly, must not add jitter to the
deadline measurement. Measured round trip with a trivial planner: p50 2 µs,
p99 3 µs (`crucible-sim ipc-bench`, 20k calls). A gRPC round trip over a
Unix socket is typically tens to hundreds of microseconds with a long tail,
from serialisation, a kernel copy each way and scheduler wakeups. The
messages are already trivially copyable fixed-size structs, so there is
nothing to serialise. Process-shared pthread condition variables work but
are not robust when the peer is killed mid-critical-section (and we kill
planners on purpose); a lock-free ring has no lock for a dead peer to hold.

**Costs.** Both sides spin briefly, burning up to 20 µs of CPU per message;
the planner ABI is the raw struct layout (guarded by `kAbiVersion` and a
magic word); planners in other languages need a small shim.

**What would change it.** Planners on a different host (e.g. a GPU box),
where a network transport is unavoidable; then gRPC with the same message
layout would be the transport and the deadline logic would stay in the
engine.
