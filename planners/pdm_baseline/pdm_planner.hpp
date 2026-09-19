#pragma once

#include <memory>
#include <string>
#include <vector>

#include "crucible/agents.hpp"
#include "crucible/planner_sdk.hpp"

namespace crucible {
struct Scenario;
}

namespace crucible::planners {

struct PdmConfig {
  int num_speeds = 5;           // IDM target speed fractions of the limit
  int num_offsets = 3;          // lateral offsets inside the lane
  bool lane_changes = true;     // add full lane-change proposals
  double check_horizon_s = 4.0; // collision / drivable check horizon
  int check_substeps = 1;       // collision checks per 0.1 s rollout step
  double idm_T = 1.5;
  double aggressiveness = 1.0;  // scales IDM max acceleration
  double ttc_threshold_s = 1.0;
  double max_lat_accel = 2.5;   // curve speed limit
  bool obey_signals = true;     // `signals=0`: ignore traffic lights (ablation)
  // Injected regression (validation only): in a deterministic fraction
  // `affect` of scenarios (by scenario id hash) the planner sees agents as
  // they were `stale_ms` ago, like a perception latency bug.
  double affect = 0.0;
  double stale_ms = 0.0;
  static PdmConfig parse(const std::string& cfg);  // "speeds=5,offsets=3,..."
};

class PdmPlanner final : public sdk::Planner {
 public:
  explicit PdmPlanner(PdmConfig cfg);
  ~PdmPlanner() override;
  const char* name() const override { return "pdm"; }
  void reset(const sdk::EpisodeContext& ctx) override;
  void plan(const sdk::Observation& obs, sdk::Trajectory& out) override;
  int last_choice() const { return last_choice_; }

 private:
  struct Proposal {
    double speed_frac = 1.0, target_d = 0.0, d0 = 0.0;
    double x[sdk::kTrajPoints + 1], y[sdk::kTrajPoints + 1], h[sdk::kTrajPoints + 1];
    double v[sdk::kTrajPoints + 1], a[sdk::kTrajPoints + 1], s[sdk::kTrajPoints + 1], d[sdk::kTrajPoints + 1];
    bool collision = false, offroad = false, comfortable = true;
    double min_ttc = 1e9, progress = 0.0, score = 0.0;
  };

  PdmConfig cfg_;
  std::unique_ptr<Scenario> scenario_;
  double ego_length_ = 4.8, ego_width_ = 2.0, wheelbase_ = 2.9;
  int32_t lane_hint_ = -1;
  int32_t lane_ = -1, left_ = -1, right_ = -1;
  double lane_width_ = 3.6, ego_d_ = 0.0, path_s0_ = 0.0;
  double stop_s_ = -1.0;  // path arc length of a red stop line ahead, or -1
  bool stop_feasible_ = false;
  int n_path_ = 0, n_agents_ = 0, last_choice_ = -1;
  std::vector<double> path_x_, path_y_, path_h_, path_k_, path_vlim_, path_sin_, path_cos_;
  std::vector<char> agent_relevant_;
  std::vector<int> band_, band_n_;
  bool affected_ = false;
  std::vector<sdk::Observation> history_;  // ring of past observations
  int hist_head_ = 0, hist_count_ = 0;
  sdk::Observation delayed_;
  std::vector<double> agent_s_, agent_d_;
  std::vector<Proposal> props_;

  void build_path(const sdk::Observation& obs);
  void path_pose(double s, double d, double& x, double& y, double& h) const;
  double vlim_at(double s) const;
  void project(double x, double y, int& hint, double& s, double& d) const;
  void forecast_agents(const sdk::Observation& obs);
  void rollout(const sdk::Observation& obs, Proposal& p) const;
  void score(const sdk::Observation& obs, Proposal& p) const;
};

std::unique_ptr<sdk::Planner> make_pdm(const std::string& config);

}  // namespace crucible::planners
