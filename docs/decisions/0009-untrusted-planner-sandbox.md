# 0009: Threat model and sandbox for submitted planner code

**Decision.** A planner submitted as a container image runs only inside a
sandbox launched by the worker: `--network none`, read-only root filesystem
with a 16 MB `/tmp` tmpfs, `--cap-drop ALL`, `no-new-privileges`, a seccomp
allowlist (`deploy/sandbox/seccomp-planner.json`), `--pids-limit 64`, CPU
and memory limits, and a unique unprivileged uid per planner. It shares the
worker's IPC namespace and sees the worker's volumes read-only; its
shared-memory channel is chowned to its uid, so it cannot open another
planner's channel. Besides the per-call deadline, a hard wall-clock limit
kills the container with `docker kill`.

**Threat model.** *Assets:* result integrity (a planner must not be able to
fake its own metrics), other tenants' code and results, worker and
cluster credentials (object store keys, the database URL, the Docker
socket), and availability of the fleet. *Adversary:* whoever can submit a
planner image. They control arbitrary code in the planner process and its
responses on the channel. *Out of scope:* kernel and container-runtime
zero-days, and side channels (timing, cache) between co-located planners.
Isolating those needs a VM boundary (gVisor or Firecracker), noted below.

**How each asset is protected.**
* *Integrity.* The planner only ever returns a trajectory. The engine
  simulates the vehicle, the agents and every metric in a separate process
  the planner cannot write to. A malformed response is checked (sequence
  number, point count) and treated as a crash. The only way to "cheat" is
  to drive well.
* *Credentials.* Nothing is mounted except read-only scenario packs, and the
  environment is empty. With no network the planner could not exfiltrate
  them anyway. The Docker socket lives in the worker only.
* *Other tenants.* Distinct uids plus 0600 channels stop cross-planner IPC.
  Planners never share a container, and result writes happen in the
  orchestrator.
* *Availability.* CPU quota, memory limit (OOM tagged `planner_oom`), pids
  limit (fork bombs), hard wall-clock kill (`planner_timeout`), and the
  per-task lease: a worker wedged by a planner loses its lease and the task
  is redelivered. A planner that faults is reported, not retried forever
  (JetStream MaxDeliver).
* *Escape surface.* The seccomp allowlist has no sockets, no
  `fork`-style clone (threads only), and no `ptrace`, `mount`, `bpf`,
  `keyctl` or `unshare`. It carries a handful of calls runc needs between
  loading the filter and `exec`. `deploy/sandbox/test_sandbox.sh` runs a
  probe planner that tries to open a socket, write the root filesystem and
  exec a shell; all three succeed without the sandbox and all three fail
  inside it (CI job `sandbox`).

**Alternatives.** gVisor (`runsc`) or Firecracker microVMs for a kernel
boundary; WebAssembly planners; running planners as plain child processes
under cgroups (what `--isolation process` does for trusted in-house code).

**Why this, now.** Containers with a tight profile give a large reduction in
attack surface at no cost to the IPC design: futexes work on shared
memory across the namespace boundary, and the measured round trip is
unchanged. A microVM would need the channel moved to vsock or virtio-shm.

**What would change it.** Accepting planners from outside the organisation
(anonymous or competitive submissions). That calls for `runsc` or
Firecracker per planner, a registry allowlist with signature verification
(cosign), and workers that hold no credentials beyond a short-lived,
scoped token.
