#include <gtest/gtest.h>

#include <thread>

#include "crucible/ipc.hpp"
#include "crucible/process_endpoint.hpp"
#include "crucible/scenario.hpp"
#include "crucible/simulator.hpp"
#include "crucible/trace.hpp"
#include "generator.hpp"
#include "registry.hpp"

using namespace crucible;

namespace {
std::string pack(const std::string& cat, uint64_t seed) {
  std::string id;
  auto bytes = synth::generate(cat, seed, &id);
  const std::string path = ::testing::TempDir() + id + ".crsc";
  write_file(path, bytes);
  return path;
}
std::string host_binary() {
  // Tests run from build/engine/tests; the host lives in build/bin.
  return std::string(CRUCIBLE_BIN_DIR) + "/crucible-planner-host";
}
}  // namespace

TEST(Ring, SpscAcrossThreads) {
  auto ring = std::make_unique<ipc::SpscRing<uint64_t, 4>>();
  ring->init();
  constexpr uint64_t kN = 200000;
  std::thread consumer([&] {
    uint64_t expect = 0, v;
    while (expect < kN) {
      ring->wait_nonempty(-1, 1000);
      while (ring->pop(v)) {
        ASSERT_EQ(v, expect);
        ++expect;
      }
    }
  });
  for (uint64_t i = 0; i < kN; ++i)
    while (!ring->push(i)) std::this_thread::yield();
  consumer.join();
}

TEST(Futex, TimedWaitTimesOut) {
  std::atomic<uint32_t> w{0};
  const int64_t t0 = ipc::now_ns();
  ipc::futex_wait(&w, 0, 5'000'000);
  const int64_t dt = ipc::now_ns() - t0;
  EXPECT_GE(dt, 4'000'000);
  EXPECT_LT(dt, 200'000'000);
}

TEST(ProcessEndpoint, SameFingerprintAsInProcess) {
  for (const char* cat : {"cut_in", "dense_traffic", "pedestrian_crossing"}) {
    const Scenario sc = load_scenario(pack(cat, 31));
    planners::InProcessEndpoint inproc("pdm");
    ProcessEndpoint proc("pdm", SandboxLimits{}, host_binary());
    SimConfig cfg;
    const RunResult a = simulate(sc, inproc, cfg);
    const RunResult b = simulate(sc, proc, cfg);
    EXPECT_EQ(a.fingerprint, b.fingerprint) << cat;
    EXPECT_EQ(b.fault, "");
    EXPECT_FALSE(proc.stats().round_trip_ns.empty());
  }
}

TEST(ProcessEndpoint, HungPlannerIsKilledAndTagged) {
  const Scenario sc = load_scenario(pack("follow_lead", 2));
  SandboxLimits lim;
  lim.hard_kill_ns = 150'000'000;
  ProcessEndpoint ep("sleep:ms=-1", lim, host_binary());
  SimConfig cfg;
  cfg.budget_us = 50'000;
  const int64_t t0 = ipc::now_ns();
  const RunResult r = simulate(sc, ep, cfg);
  EXPECT_EQ(r.fault, "planner_timeout");
  EXPECT_FALSE(ep.alive());
  EXPECT_DOUBLE_EQ(r.metrics.deadline_miss_rate, 1.0);
  EXPECT_LT(ipc::now_ns() - t0, 2'000'000'000);  // killed, not waited on forever
}

TEST(ProcessEndpoint, CrashIsTaggedAndFallbackTakesOver) {
  const Scenario sc = load_scenario(pack("follow_lead", 3));
  ProcessEndpoint ep("crash:after=10", SandboxLimits{}, host_binary());
  SimConfig cfg;
  const RunResult r = simulate(sc, ep, cfg);
  EXPECT_EQ(r.fault, "planner_crash");
  EXPECT_GT(r.metrics.deadline_miss_rate, 0.9);
  EXPECT_GT(r.metrics.stale_decision_fraction, 0.9);
}

TEST(ProcessEndpoint, LatePlannerCausesMissesNotFaults) {
  const Scenario sc = load_scenario(pack("follow_lead", 4));
  ProcessEndpoint ep("sleep:ms=40,every=3", SandboxLimits{}, host_binary());
  SimConfig cfg;
  cfg.budget_us = 20'000;
  const RunResult r = simulate(sc, ep, cfg);
  EXPECT_EQ(r.fault, "");
  EXPECT_GT(r.metrics.deadline_misses, 30);
  EXPECT_FALSE(ep.stats().deadline_overshoot_ns.empty());
}

TEST(ProcessEndpoint, OomIsTaggedWithHighWaterMark) {
  const Scenario sc = load_scenario(pack("follow_lead", 5));
  SandboxLimits lim;
  lim.memory_bytes = 256ll << 20;
  ProcessEndpoint ep("hog:mb=48", lim, host_binary());
  SimConfig cfg;
  const RunResult r = simulate(sc, ep, cfg);
#if defined(__linux__)
  EXPECT_EQ(r.fault, "planner_oom");
  EXPECT_GT(r.planner_mem_high_water, 128ll << 20);
#else
  // No enforceable per-process memory limit on this platform.
  GTEST_SKIP() << "memory limits need Linux (cgroup v2 or RLIMIT_AS)";
#endif
}

TEST(MissPolicy, PoliciesDivergeUnderMisses) {
  const Scenario sc = load_scenario(pack("lead_brake", 9));
  planners::InProcessEndpoint ep("pdm");
  SimConfig base;
  // Every other planning cycle is late by five ticks.
  for (int i = 0; i < 150; ++i) base.latency_replay.push_back(i % 2 ? -5 : 1);
  uint64_t fps[3];
  int i = 0;
  for (MissPolicy p : {MissPolicy::ReuseLast, MissPolicy::Hold, MissPolicy::Fallback}) {
    SimConfig c = base;
    c.miss_policy = p;
    const RunResult r = simulate(sc, ep, c);
    EXPECT_GT(r.metrics.deadline_miss_rate, 0.4);
    EXPECT_GT(r.metrics.stale_decision_fraction, 0.0);
    fps[i++] = r.fingerprint;
  }
  EXPECT_NE(fps[0], fps[1]);
  EXPECT_NE(fps[0], fps[2]);
  EXPECT_NE(fps[1], fps[2]);
}
