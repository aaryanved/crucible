# 0002: FlatBuffers for scenario packs

**Decision.** A scenario pack is one FlatBuffers buffer
(`engine/schema/scenario.fbs`, identifier `CRSC`).

**Alternatives.** Protobuf; Cap'n Proto; a custom binary layout; Parquet.

**Reason.** Packs are read far more often than written (every scenario run,
on every worker, for every planner version), so read cost dominates.
FlatBuffers reads in place with no parse step and ships a verifier, which
matters because packs cross a trust boundary (object storage) and a corrupt
pack must be rejected, not crash a worker. Protobuf must deserialise the
whole message into heap objects and has no zero-copy mode in C++; Cap'n
Proto would work equally well but has a thinner cross-language story (the
pipelines are Python, the API is Go). Parquet suits columnar analytics, not a
nested lane graph plus per-agent tracks.

**What would change it.** If packs grew to include dense sensor data where a
columnar, compressed layout matters more than random access.
