# Determinism

**Contract.** For a fixed scenario pack, planner build, configuration and
seed, the engine produces the same rolling state fingerprint on every run and
on every supported platform, provided the planner met its deadline on the
same cycles. The fingerprint is a 64-bit hash folded over the exact bit
patterns of the ego state, every agent state and the control mode at every
10 ms tick, plus the per-cycle deadline outcomes.

## What makes it hold

| source of nondeterminism | how it is removed |
|---|---|
| wall clock | virtual clock (integer ticks). Wall time enters only as the binary on-time/late outcome of each planning call ([ADR 0003](decisions/0003-virtual-clock-and-latency-quantisation.md)) |
| libm differences (glibc vs musl vs Apple) | `crucible::dmath`: sin/cos/atan2/exp/log built only from IEEE-exact operations ([ADR 0004](decisions/0004-deterministic-math-library.md)); golden bit patterns in `test_dmath.cpp` |
| FMA contraction, fast-math, x87 | `-ffp-contract=off -fno-fast-math` everywhere, `-ffp-model=strict` on Clang, SSE2 on x86 |
| RNG | SplitMix64 only, seeded from (scenario seed, run seed, agent id), so the value is independent of iteration order |
| container iteration order | sorted vectors keyed by id; no unordered containers in the simulation; ties broken by id |
| agent update order | Jacobi updates: every agent reads the start-of-tick world |
| threads | one scenario per thread; no shared mutable state between scenarios |
| argument evaluation order | C++ leaves it unspecified, and GCC on x86-64 evaluates right to left where Clang and GCC on arm64 go left to right. Any call whose arguments have side effects on shared state (two RNG draws, two FlatBuffers builder calls) is split into sequenced statements. This was a real bug: the synthetic generator produced different packs on x86-64 until fixed; found by comparing an emulated x86-64 build against arm64 |
| scenario packs | content-addressed; the synthetic generator uses dmath, so packs are byte-identical across platforms (golden hashes in `test_simulation.cpp`) |
| uninitialised memory | arena allocation value-initialises; `-Wall -Wextra` clean |

## How it is checked

* `crucible-sim run --repeat N` reruns every scenario and fails on any
  fingerprint difference.
* CI (`determinism.yml`) runs a 200-scenario suite 3 times each on Debian
  (glibc, GCC), Alpine (musl, GCC) and macOS arm64 (Apple Clang), and
  requires the same suite digest on all three. A canary job runs a planner
  that injects entropy and requires the check to fail.
* In production, a task that is delivered twice (lease expiry, retries) must
  reproduce its stored fingerprint. A mismatch is never overwritten; it
  raises a `determinism_mismatch` alert (Prometheus
  `CrucibleDeterminismMismatch`).
* `bench/determinism.py` runs the 10,000-run check behind the table in
  `bench/RESULTS.md`.

## What is deliberately not deterministic

A planner whose compute time sits at its deadline can land on either side of
it from run to run. That is the effect being measured, not noise to hide.
Each run records its per-cycle outcome sequence (`latency_ticks`), which is
part of the fingerprint, and `SimConfig::latency_replay` re-imposes a
recorded sequence to reproduce that run exactly on any machine.

## When the mismatch alert fires

1. Find the task in `alerts` (`/api/alerts?kind=determinism_mismatch`):
   the stored and incoming fingerprints and the worker ids.
2. If the two deliveries ran on different engine builds, the cache key
   differs, so this should be impossible. Check that the workers' engine
   image digests match.
3. Re-run the scenario locally with `--repeat 10`. A local mismatch is a
   code bug: bisect with the determinism job.
4. If it only reproduces on one worker, compare its `latency_ticks` to the
   stored ones. A differing sequence means the planner is near its deadline
   on that hardware; the fix is the budget or the planner, not the engine.
