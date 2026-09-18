# 0005: Synthetic scenario generator as the default data source

**Decision.** The default suites are produced by a deterministic C++
generator (`pipelines/synthetic`, ten categories). The nuPlan and Waymo
converters exist in `pipelines/` and emit the same pack format, but the
committed suites, CI and benchmarks do not depend on either dataset.

**Alternatives.** Require nuPlan or WOMD for every run; vendor converted
packs into the repository.

**Reason.** Both datasets require accepting a licence through an account
before download, and redistribution of converted derivatives is restricted,
so they can not be a hard dependency of a clean checkout, CI or a public
demo. The generator lets every event type the metrics care about (hard
brakes, cut-ins, merges, crossing pedestrians, speed-limit changes) be
produced on demand with controlled difficulty, and because it uses the
engine's deterministic math the packs are byte-identical on every platform,
which the determinism CI depends on.

**What would change it.** Access to a licensed dataset mirror inside the
deployment; then nightly suites would switch to converted real logs, with the
synthetic suites kept for CI.
