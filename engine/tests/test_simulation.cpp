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

// Phase 2 acceptance: a 200-scenario suite with the PDM planner produces
// identical metrics and fingerprints on a repeated run.
TEST(Suite, Pdm200ScenarioSuiteIsStable) {
  planners::InProcessEndpoint ep("pdm");
  SimConfig cfg;
  const auto& cats = synth::categories();
  std::vector<std::vector<uint8_t>> packs;
  std::vector<std::string> paths;
  for (int i = 0; i < 200; ++i) {
    // PDM loads the pack from disk in reset(), so write it out.
    std::string id;
    auto bytes = synth::generate(cats[static_cast<size_t>(i) % cats.size()], 5000 + static_cast<uint64_t>(i), &id);
    const std::string path = ::testing::TempDir() + id + ".crsc";
    write_file(path, bytes);
    paths.push_back(path);
  }
  int collisions = 0;
  for (const auto& p : paths) {
    const Scenario sc = load_scenario(p);
    RunResult a = simulate(sc, ep, cfg);
    RunResult b = simulate(sc, ep, cfg);
    ASSERT_EQ(a.fingerprint, b.fingerprint) << sc.id;
    ASSERT_EQ(a.metrics.to_json(), b.metrics.to_json()) << sc.id;
    EXPECT_EQ(a.fault, "");
    collisions += a.metrics.collisions > 0;
  }
  // Sanity: the reference planner is competent on the synthetic mix.
  EXPECT_LT(collisions, 30);
}

TEST(Perturbation, SeededAndDeterministic) {
  const Scenario sc = make("dense_traffic", 12);
  planners::InProcessEndpoint ep("straight");
  SimConfig base;
  SimConfig p = base;
  p.perturb_dropout = 0.3;
  p.perturb_pos_noise = 1.0;
  const RunResult a = simulate(sc, ep, p), b = simulate(sc, ep, p);
  EXPECT_EQ(a.fingerprint, b.fingerprint);
  // Perturbations only change what the planner sees; a straight-line
  // planner ignores agents, so the world is unchanged.
  EXPECT_EQ(a.fingerprint, simulate(sc, ep, base).fingerprint);
}

TEST(Perturbation, LatencyLongerThanPeriodStillAppliesPlans) {
  // PDM reads its map from the pack on disk.
  const std::string path = ::testing::TempDir() + "perturb-lead_brake-3.crsc";
  write_file(path, synth::generate("lead_brake", 3));
  const Scenario sc = load_scenario(path);
  planners::InProcessEndpoint ep("pdm");
  SimConfig cfg;
  cfg.perturb_latency_us = 450'000;  // 4.5 planning periods in flight
  const RunResult r = simulate(sc, ep, cfg);
  // The vehicle keeps receiving (late) plans: it must not coast forever.
  EXPECT_LT(r.metrics.stale_decision_fraction, 1.0);
  EXPECT_GT(r.metrics.ego_progress_m, 20.0);
  EXPECT_EQ(r.metrics.deadline_misses, 0);
}

// Traffic signals: a planner that ignores them runs reds that the metric
// catches; PDM with signals in its observation stops for every one.
TEST(Signals, PdmStopsAtRedAndMetricCatchesViolations) {
  planners::InProcessEndpoint blind("pdm:signals=0"), aware("pdm");
  SimConfig cfg;
  int blind_runs = 0, aware_runs = 0;
  for (uint64_t seed = 1; seed <= 30; ++seed) {
    std::string id;
    auto bytes = synth::generate("signal_stop", seed, &id);
    const std::string path = ::testing::TempDir() + id + ".crsc";
    write_file(path, bytes);
    const Scenario sc = load_scenario(path);
    ASSERT_EQ(sc.signals.size(), 1u);
    blind_runs += simulate(sc, blind, cfg).metrics.red_light_violations > 0;
    const RunResult r = simulate(sc, aware, cfg);
    aware_runs += r.metrics.red_light_violations > 0;
    EXPECT_EQ(r.metrics.at_fault_collisions, 0) << id;
  }
  EXPECT_GT(blind_runs, 3);
  EXPECT_EQ(aware_runs, 0);
}
