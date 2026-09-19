// The closed-loop simulator.
//
// Virtual time advances in fixed 10 ms ticks. At each planning tick the
// simulator builds an observation and asks the planner endpoint for a
// trajectory. The endpoint reports the real wall-clock time the planner
// took; that is the only wall-clock quantity that enters the simulation,
// and it enters only as a quantised, binary outcome:
//
//   on time (elapsed <= budget): the trajectory is accepted at the next
//                                tick boundary (issue + 1)
//   late    (elapsed >  budget): the miss policy engages at issue +
//                                deadline_ticks, and the planner stays busy
//                                for ceil(elapsed / tick) ticks
//
// A planning tick that falls inside a busy window is skipped and counted as
// a miss. See docs/decisions/0003.
#pragma once

#include <cstdint>
#include <string>
#include <vector>

#include "crucible/ego_model.hpp"
#include "crucible/metrics.hpp"
#include "crucible/planner_sdk.hpp"
#include "crucible/scenario.hpp"

namespace crucible {

enum class MissPolicy : uint8_t { ReuseLast = 1, Hold = 2, Fallback = 3 };
const char* to_string(MissPolicy p);
bool parse_miss_policy(const std::string& s, MissPolicy& out);

enum class PlanOutcome : uint8_t { OnTime = 0, Late = 1, Skipped = 2, Crashed = 3, Timeout = 4, Oom = 5 };

struct PlanResult {
  PlanOutcome outcome = PlanOutcome::OnTime;
  int64_t elapsed_ns = 0;
};

// Something that answers planning requests: an in-process planner object or
// a sandboxed planner process behind the shared-memory ring.
class PlannerEndpoint {
 public:
  virtual ~PlannerEndpoint() = default;
  virtual std::string name() const = 0;
  virtual std::string digest() const { return name(); }
  virtual void reset(const sdk::EpisodeContext& ctx) = 0;
  virtual PlanResult plan(const sdk::Observation& obs, sdk::Trajectory& out, int64_t budget_ns) = 0;
  // Peak resident memory of the planner, if known (bytes).
  virtual int64_t memory_high_water() const { return 0; }
  // IPC overhead (round trip minus the planner's own compute time, ns) of
  // on-time calls since the last reset(); empty for in-process planners.
  virtual void ipc_round_trips(std::vector<int64_t>& out) const { out.clear(); }
};

struct SimConfig {
  int64_t plan_period_us = 100'000;
  int64_t budget_us = 100'000;
  MissPolicy miss_policy = MissPolicy::ReuseLast;
  bool reactive_agents = true;
  uint64_t seed = 0;
  bool record_trace = false;
  // When non-empty, replaces measured latencies with a recorded sequence
  // (RunResult::latency_ticks). Reproduces a recorded run bit-for-bit
  // regardless of the host's speed.
  std::vector<int32_t> latency_replay;
  int64_t max_ticks = -1;  // truncate the scenario (testing)
  // Perturbations for falsification (all seeded by `seed` and the plan
  // sequence number, so perturbed runs are deterministic too):
  int64_t perturb_latency_us = 0;   // extra delay before an on-time plan takes effect
  double perturb_dropout = 0.0;     // probability an agent is missing from an observation
  double perturb_pos_noise = 0.0;   // std-dev (m) of noise on observed agent positions
  // Called with true just before the first tick and false after the last;
  // lets tests assert properties of the tick loop alone.
  void (*loop_probe)(bool entering) = nullptr;
};

struct RunResult {
  std::string scenario_id;
  std::string planner;
  Metrics metrics;
  uint64_t fingerprint = 0;
  int64_t ticks = 0;
  std::string fault;  // "", planner_timeout, planner_oom, planner_crash
  // One entry per planning tick: >0 on time (latency ticks), <0 late (the
  // number of ticks the planner stayed busy), 0 skipped because busy.
  std::vector<int32_t> latency_ticks;
  std::vector<int64_t> latency_ns;     // raw measurements
  int64_t planner_mem_high_water = 0;
  std::vector<int64_t> ipc_rtt_ns;
  double wall_seconds = 0.0;
  std::vector<uint8_t> trace;  // uncompressed trace if recorded
  std::string to_json() const;
};

RunResult simulate(const Scenario& sc, PlannerEndpoint& planner, const SimConfig& cfg);

}  // namespace crucible
