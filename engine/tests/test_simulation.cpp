#include <gtest/gtest.h>

#include <atomic>
#include <cstdlib>
#include <new>

#include "crucible/scenario.hpp"
#include "crucible/simulator.hpp"
#include "crucible/trace.hpp"
#include "generator.hpp"
#include "registry.hpp"

using namespace crucible;

// Global allocation counter for the zero-allocation tick loop check.
static std::atomic<long> g_allocs{0};
void* operator new(size_t n) {
  g_allocs.fetch_add(1, std::memory_order_relaxed);
  if (void* p = std::malloc(n ? n : 1)) return p;
  throw std::bad_alloc();
}
void operator delete(void* p) noexcept { std::free(p); }
void operator delete(void* p, size_t) noexcept { std::free(p); }

namespace {
Scenario make(const std::string& cat, uint64_t seed) {
  auto bytes = synth::generate(cat, seed);
  return parse_scenario(bytes.data(), bytes.size(), "mem:" + cat);
}
uint64_t fnv(const std::vector<uint8_t>& b) {
  uint64_t h = 1469598103934665603ULL;
  for (uint8_t c : b) { h ^= c; h *= 1099511628211ULL; }
  return h;
}
}  // namespace

TEST(Simulation, FingerprintStableAcrossTenRuns) {
  for (const auto& cat : synth::categories()) {
    const Scenario sc = make(cat, 11);
    planners::InProcessEndpoint ep("straight");
    SimConfig cfg;
    const uint64_t first = simulate(sc, ep, cfg).fingerprint;
    for (int i = 0; i < 9; ++i) EXPECT_EQ(simulate(sc, ep, cfg).fingerprint, first) << cat;
  }
}

TEST(Simulation, SeedChangesReactiveAgentsOnly) {
  const Scenario sc = make("dense_traffic", 3);
  planners::InProcessEndpoint ep("straight");
  SimConfig a, b;
  b.seed = 99;
  EXPECT_NE(simulate(sc, ep, a).fingerprint, simulate(sc, ep, b).fingerprint);
  a.reactive_agents = b.reactive_agents = false;
  EXPECT_EQ(simulate(sc, ep, a).fingerprint, simulate(sc, ep, b).fingerprint);
}

static long g_loop_start = 0, g_loop_allocs = -1;
static void probe(bool entering) {
  if (entering) g_loop_start = g_allocs.load();
  else g_loop_allocs = g_allocs.load() - g_loop_start;
}

TEST(Simulation, TickLoopDoesNotAllocate) {
  for (const auto& cat : synth::categories()) {
    const Scenario sc = make(cat, 5);
    planners::InProcessEndpoint ep("straight");
    SimConfig cfg;
    cfg.record_trace = true;
    cfg.loop_probe = probe;
    g_loop_allocs = -1;
    simulate(sc, ep, cfg);
    EXPECT_EQ(g_loop_allocs, 0) << cat;
  }
}

TEST(Simulation, LatencyReplayReproducesRun) {
  const Scenario sc = make("cut_in", 21);
  planners::InProcessEndpoint ep("straight");
  SimConfig cfg;
  cfg.budget_us = 30'000;
  RunResult rec = simulate(sc, ep, cfg);
  // Force a different timing pattern: every third call late.
  SimConfig forced = cfg;
  for (size_t i = 0; i < rec.latency_ticks.size(); ++i) forced.latency_replay.push_back(i % 3 == 2 ? -4 : 2);
  RunResult f1 = simulate(sc, ep, forced);
  RunResult f2 = simulate(sc, ep, forced);
  EXPECT_EQ(f1.fingerprint, f2.fingerprint);
  EXPECT_NE(f1.fingerprint, rec.fingerprint);
  EXPECT_GT(f1.metrics.deadline_misses, 0);
  EXPECT_EQ(f1.latency_ticks, f2.latency_ticks);
}

TEST(Trace, UnderSizeBudget) {
  const Scenario sc = make("dense_traffic", 8);
  planners::InProcessEndpoint ep("straight");
  SimConfig cfg;
  cfg.record_trace = true;
  RunResult r = simulate(sc, ep, cfg);
  auto comp = zstd_compress(r.trace);
  EXPECT_LT(comp.size(), 400u * 1024u) << "raw " << r.trace.size();
  EXPECT_EQ(zstd_decompress(comp), r.trace);
}

TEST(Generator, Deterministic) {
  for (const auto& cat : synth::categories()) {
    auto a = synth::generate(cat, 77);
    auto b = synth::generate(cat, 77);
    EXPECT_EQ(a, b) << cat;
    auto c = synth::generate(cat, 78);
    EXPECT_NE(a, c) << cat;
  }
}

TEST(Generator, GoldenPackHash) {
  // Pack bytes are part of the cross-platform determinism contract.
  EXPECT_EQ(fnv(synth::generate("cut_in", 1)), 0xab64a5050de01f81ULL);
  EXPECT_EQ(fnv(synth::generate("curved_road", 1)), 0xa69d61a705637b47ULL);
}

TEST(Scenario, RejectsCorruptPack) {
  auto bytes = synth::generate("follow_lead", 1);
  bytes[bytes.size() / 2] ^= 0xFF;
  bytes.resize(bytes.size() / 3);
  EXPECT_THROW(parse_scenario(bytes.data(), bytes.size(), "corrupt"), std::runtime_error);
}
