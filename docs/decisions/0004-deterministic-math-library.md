# 0004: In-house deterministic elementary functions

**Decision.** The engine, the reference planners and the synthetic generator
call `crucible::dmath` for sin, cos, tan, atan, atan2, exp, log and pow,
never libm. `dmath` uses only IEEE-754 correctly rounded operations (+, -, *,
/, sqrt) in a fixed evaluation order, and the build disables FMA contraction.

**Alternatives.** Rely on libm; link a correctly rounded library (CORE-MATH,
CRlibm); fixed-point arithmetic.

**Reason.** glibc, musl and Apple libm return different last-ulp results for
the same input. A one-ulp difference in a heading compounds through the
bicycle model and changes the fingerprint within a few hundred ticks, so a
suite would not reproduce across container base images. A correctly rounded
library would also fix this but adds a dependency for ~200 lines of code;
accuracy of our kernels is within 2 ulp of the true value, far below any
physical effect in a driving simulation. Fixed point would make the planner
SDK awkward.

**What would change it.** Needing correctly rounded results for comparison
with an external reference simulator; then adopt CORE-MATH.
