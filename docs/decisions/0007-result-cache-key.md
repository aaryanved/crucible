# 0007: Result cache key composition

**Decision.** A scenario result is cached under
`sha256("crucible-cache-v1" | pack_sha256 | planner_digest | canonical_config_json | seed | engine_version)`,
each field NUL-separated. `engine_version` is the SHA-256 of the engine
binary; built-in planners are compiled into it, so their digest is
`builtin:<spec>@<engine_version>`; a containerised planner's digest is its
image digest. The config JSON contains only fields that change results
(budget, planning period, miss policy, reactive agents, tick limit) in a fixed
field order. Faulted results (planner timeout, crash, OOM) are never cached.

**Alternatives.** Key on git commit; key on scenario id instead of pack
bytes; key on a semantic engine version string.

**Reason.** A cache hit must be indistinguishable from re-running, so every
input that can change the output has to be in the key, and nothing that
cannot. Hashing pack bytes rather than ids means a re-converted scenario
under the same name is a miss. Hashing the binary rather than a commit
catches uncommitted local changes and compiler or flag differences (which do
change results on some platforms), at the cost of spurious misses after a
rebuild that changed nothing. Spurious misses cost compute, stale hits cost
correctness, so the trade goes one way. NUL separators prevent
concatenation ambiguity (tested). Faults are excluded because they depend on
the host (a planner killed for exceeding a wall-clock limit on a loaded
machine may pass on an idle one).

**What would change it.** Reproducible builds with a verified build-input
hash would let the key use the source hash and share cache entries across
machines and CI.
