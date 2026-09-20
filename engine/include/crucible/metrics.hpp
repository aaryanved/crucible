// Per-scenario metric accumulation. Formulas are documented in
// docs/metrics.md; any change here must be reflected there.
#pragma once

#include <array>
#include <cstdint>
#include <string>

#include "crucible/agents.hpp"
#include "crucible/scenario.hpp"
#include "crucible/util.hpp"

namespace crucible {

inline constexpr int kTtcBins = 41;          // 0.0 .. 4.0 s in 0.1 s bins, last bin = no conflict
inline constexpr double kTtcHorizon = 4.0;
inline constexpr double kTtcThreshold = 1.5;  // s, for the violation fraction

struct Metrics {
  // Safety
  int32_t collisions = 0;             // distinct agents contacted
  int32_t at_fault_collisions = 0;
  double first_collision_s = -1.0;
  double min_ttc_s = kTtcHorizon;     // over evaluated ticks, capped at horizon
  double ttc_violation_fraction = 0.0;  // evaluated ticks with TTC < 1.5 s
  std::array<int32_t, kTtcBins> ttc_hist{};
  double drivable_violation_fraction = 0.0;
  int32_t red_light_violations = 0;   // entries into a lane while its signal is red
  // Progress
  double ego_progress_m = 0.0;
  double expert_progress_m = 0.0;
  double progress_ratio = 0.0;
  // Comfort
  double max_abs_jerk = 0.0;
  double max_abs_lat_accel = 0.0;
  double max_abs_yaw_rate = 0.0;
  double comfort_violation_fraction = 0.0;
  // Rules
  double speeding_fraction = 0.0;
  double max_overspeed = 0.0;
  // Compute in the loop
  int32_t plan_cycles = 0;
  int32_t deadline_misses = 0;
  double deadline_miss_rate = 0.0;
  double stale_decision_fraction = 0.0;
  // Outcome
  double sim_seconds = 0.0;

  std::string to_json() const;
};

class MetricsAccumulator {
 public:
  MetricsAccumulator(const Scenario& sc, Arena& arena);
  // Called once per tick after the world advanced to tick k.
  void observe(int64_t k, const EgoState& ego, const AgentSim& agents);
  void record_plan_cycle(bool missed) { m_.plan_cycles++; if (missed) m_.deadline_misses++; }
  void record_stale(bool stale) { stale_ticks_ += stale ? 1 : 0; }
  Metrics finish();
  const Metrics& current() const { return m_; }

 private:
  const Scenario& sc_;
  Metrics m_;
  bool* collided_;       // per agent
  double* expert_s_;     // cumulative arc length of the expert path
  int32_t n_expert_;
  int64_t ticks_ = 0, offroad_ticks_ = 0, ttc_ticks_ = 0, ttc_viol_ = 0, comfort_ticks_ = 0;
  int64_t comfort_viol_ = 0, speeding_ticks_ = 0, stale_ticks_ = 0;
  double prev_heading_ = 0.0, prev_yaw_rate_ = 0.0;
  double a_hist_[11] = {};  // ring of realised accel at 10 ms, for 100 ms jerk
  int32_t expert_hint_ = 0;
  double start_s_ = 0.0, last_s_ = 0.0;
  bool have_prev_ = false;
  int32_t prev_front_lane_ = -1;
  double prev_front_s_ = 0.0;
  bool have_front_ = false;  // the start position never counts as a crossing
  double* stop_x_;           // stop-line positions, precomputed per signal
  double* stop_y_;
  int32_t n_stops_ = 0;

  double expert_arclength(double x, double y);
  double compute_ttc(const EgoState& ego, const AgentSim& agents) const;
};

}  // namespace crucible
