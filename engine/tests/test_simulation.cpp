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

namespace {
// A straight 300 m lane, for scenarios built to isolate one behaviour
// rather than to look like traffic.
Scenario straight_lane(const std::string& id) {
  Scenario sc;
  sc.id = id;
  sc.category = "unit";
  sc.source = "unit";
  Lane l;
  l.id = 0;
  l.width = 3.6;
  l.speed_limit = 13.9;
  for (int i = 0; i <= 300; ++i) l.pts.push_back({static_cast<double>(i), 0.0});
  sc.map.add_lane(l);
  sc.map.finalize();
  sc.route = {0};
  sc.duration_us = 15'000'000;
  return sc;
}

// Planners load the map from the pack, so a scenario built in code has to be
// written out and read back before it can be simulated.
Scenario via_pack(const Scenario& sc) {
  const std::string path = ::testing::TempDir() + sc.id + ".crsc";
  write_file(path, write_scenario(sc));
  return load_scenario(path);
}

// An expert log along that lane: `hold` samples standing still, then 10 m/s.
void expert_drives(Scenario& sc, int hold) {
  double x = 0.0;
  for (int k = 0; k <= 150; ++k) {
    EgoState e;
    e.x = x;
    e.v = k >= hold ? 10.0 : 0.0;
    sc.ego_log.push_back(e);
    if (k >= hold) x += 1.0;  // 10 m/s at the 10 Hz log rate
  }
}

// Distance from the ego's rear axle to the rear bumper of a vehicle whose
// centre is at `lead_x`, once the ego has travelled `travelled` metres.
double bumper_gap(const Scenario& sc, double lead_x, double lead_length, double travelled) {
  return (lead_x - lead_length * 0.5) - (travelled + sc.ego_wheelbase * 0.5 + sc.ego_length * 0.5);
}
}  // namespace

// The leader gap once added half a wheelbase where it should have subtracted
// it, so the planner came to rest inside the car in front.
TEST(Pdm, StopsBehindStoppedTrafficNotInsideIt) {
  Scenario sc = straight_lane("unit-standoff");
  expert_drives(sc, 0);  // the expert drives the whole lane; it is only a reference path
  const double lead_x = 60.0, lead_len = 4.6;
  AgentTrack lead;
  lead.id = 1;
  lead.type = AgentType::Vehicle;
  lead.length = lead_len;
  lead.width = 1.9;
  lead.reactive = false;
  for (size_t k = 0; k < sc.ego_log.size(); ++k) lead.states.push_back({lead_x, 0.0, 0.0, 0.0, 0.0, true});
  sc.agents.push_back(lead);

  planners::InProcessEndpoint pdm("pdm");
  const RunResult r = simulate(via_pack(sc), pdm, SimConfig{});
  EXPECT_EQ(r.metrics.collisions, 0);
  // The expert path runs straight down the lane, so progress is how far the
  // ego got: it should come to rest a car-like distance behind the leader.
  const double gap = bumper_gap(sc, lead_x, lead_len, r.metrics.ego_progress_m);
  EXPECT_GT(gap, 0.3) << "stopped " << gap << " m from the leader's bumper";
  EXPECT_LT(gap, 6.0) << "stopped " << gap << " m short, which is not following";
}

// Progress projected the ego onto the expert path within a 40-sample window,
// so an expert that waited longer than 4 s pinned progress at zero.
TEST(Metrics, ProgressCountsPastAnExpertThatWaited) {
  Scenario sc = straight_lane("unit-waiting-expert");
  expert_drives(sc, 80);  // stands still for 8 s, then drives away
  planners::InProcessEndpoint pdm("pdm");
  const RunResult r = simulate(via_pack(sc), pdm, SimConfig{});
  EXPECT_GT(r.metrics.expert_progress_m, 60.0);
  // The planner has an empty road and sets off at once, so it covers at
  // least as much ground as the expert did after its wait.
  EXPECT_GT(r.metrics.ego_progress_m, 60.0);
  EXPECT_GT(r.metrics.progress_ratio, 0.9) << "ego " << r.metrics.ego_progress_m << " m";
}

// Logged pedestrians walk their track regardless of where the ego is; with
// the ego somewhere the real car never was, they walked through it.
TEST(Agents, ReplayedPedestrianWaitsForTheEgo) {
  Scenario sc = straight_lane("unit-pedestrian");
  for (int k = 0; k <= 150; ++k) sc.ego_log.push_back(EgoState{});  // the ego stands still at the origin
  AgentTrack ped;
  ped.id = 1;
  ped.type = AgentType::Pedestrian;
  ped.length = 0.5;
  ped.width = 0.5;
  ped.reactive = false;
  // Crosses the lane where the stationary ego is sitting.
  for (int k = 0; k <= 150; ++k) ped.states.push_back({sc.ego_wheelbase * 0.5, -6.0 + k * 0.08, 1.5708, 0.0, 0.8, true});
  sc.agents.push_back(ped);

  planners::InProcessEndpoint straight("straight");  // holds v = 0: the ego is the obstacle here
  const Scenario packed = via_pack(sc);
  SimConfig cfg;
  const RunResult yielding = simulate(packed, straight, cfg);
  EXPECT_EQ(yielding.metrics.collisions, 0) << "the pedestrian should wait rather than walk into the ego";
  cfg.reactive_agents = false;
  const RunResult replayed = simulate(packed, straight, cfg);
  EXPECT_GT(replayed.metrics.collisions, 0) << "without yielding the logged track walks through the ego";
}

// The writer and the parser have to agree, or a scenario built or rewritten
// by a tool would not be the one that ran.
TEST(Scenario, PackRoundTripPreservesTheRun) {
  for (const auto& cat : {std::string("dense_traffic"), std::string("signal_stop")}) {
    std::string id;
    auto bytes = synth::generate(cat, 5, &id);
    const std::string path = ::testing::TempDir() + id + "-rt.crsc";
    write_file(path, bytes);
    const Scenario a = load_scenario(path);
    const std::string path2 = ::testing::TempDir() + id + "-rt2.crsc";
    write_file(path2, write_scenario(a));
    const Scenario b = load_scenario(path2);

    ASSERT_EQ(a.id, b.id);
    ASSERT_EQ(a.category, b.category);
    ASSERT_EQ(a.duration_us, b.duration_us);
    ASSERT_EQ(a.map.lanes().size(), b.map.lanes().size());
    ASSERT_EQ(a.agents.size(), b.agents.size());
    ASSERT_EQ(a.signals.size(), b.signals.size());
    ASSERT_EQ(a.route, b.route);
    for (size_t i = 0; i < a.signals.size(); ++i) {
      EXPECT_EQ(a.signals[i].lane, b.signals[i].lane);
      EXPECT_EQ(a.signals[i].states, b.signals[i].states);
      EXPECT_EQ(a.signals[i].stop_s, b.signals[i].stop_s);
    }
    planners::InProcessEndpoint pdm("pdm");
    EXPECT_EQ(simulate(a, pdm, SimConfig{}).fingerprint, simulate(b, pdm, SimConfig{}).fingerprint) << cat;
  }
}
