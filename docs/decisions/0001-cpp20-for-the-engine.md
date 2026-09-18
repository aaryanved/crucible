# 0001: C++20 for the simulation engine

**Decision.** The engine, reference planners and planner SDK are C++20, built
with CMake.

**Alternatives.** Rust; Go; Python with a vectorised core.

**Reason.** The planner SDK is the product surface: planning teams ship C++
(and ONNX Runtime's primary API is C++), so an SDK they can compile against
with no FFI layer removes a whole class of integration friction. The engine
needs precise control over floating-point code generation
(`-ffp-contract=off`, no FMA, no vectorised reductions) and over allocation
(arena-only tick loop); both are direct in C++. Rust would give the same
performance and better memory safety, but its float semantics are controlled
per-target by LLVM with fewer knobs exposed, and every planner would sit
behind an `extern "C"` boundary anyway. Go and Python cannot hit 150x
real-time per core with a 10 ms tick and deterministic float paths.

**What would change it.** If the SDK became language-neutral (planners only
out-of-process over the ring buffer, which is already the production path),
the engine language stops mattering to users and Rust's safety would win for
the parts that parse untrusted scenario packs.
