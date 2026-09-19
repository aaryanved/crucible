// Background agent simulation.
//
// Two modes per agent:
//  * log replay: the logged state is interpolated to the tick;
//  * reactive: the agent tracks its logged speed profile along the lane
//    graph, bounded by IDM against whatever is actually ahead of it (the
//    ego included), with MOBIL discretionary lane changes. Lane changes
//    present in the log are kept as intents so scripted cut-ins still
//    happen, but their spacing and speed respond to the ego.
//
// Updates are Jacobi-style: every agent reads the world as it was at the
// start of the tick, so results do not depend on update order.
#pragma once

#include <cstdint>

#include "crucible/scenario.hpp"
#include "crucible/util.hpp"

namespace crucible {

struct IdmParams {
  double v0 = 13.0;  // desired speed, m/s
  double T = 1.5;    // time headway, s
  double s0 = 2.0;   // jam distance, m
  double a = 1.5;    // max acceleration, m/s^2
  double b = 2.0;    // comfortable deceleration, m/s^2
};

double idm_accel(const IdmParams& p, double v, double gap, double dv_to_leader, bool has_leader);

struct AgentRuntime {
  int32_t id = 0;
  AgentType type = AgentType::Vehicle;
  double length = 4.5, width = 1.9;
  AgentState st;                // output: box centre pose + velocity
  bool simulated = false;       // true once under IDM/MOBIL control
  bool can_react = false;
  // reactive state
  int32_t lane = -1;
  double s = 0.0, d = 0.0, v = 0.0, acc = 0.0;
  IdmParams idm;
  double politeness = 0.3, lc_threshold = 0.2;
  double lc_elapsed = 0.0, lc_d0 = 0.0;
  bool lc_active = false;
  int32_t lc_cooldown_ticks = 0;
  int32_t hint = -1;
  const int32_t* intent = nullptr;  // logged lane per log sample
  int32_t num_intent = 0;
  const AgentTrack* track = nullptr;
  // Replayed pedestrians, cyclists and objects yield: log playback pauses while
  // the next logged pose would step into the ego, and resumes `lag_us` late.
  bool yields = false;
  int64_t lag_us = 0;
};

struct AgentSimConfig {
  bool reactive = true;
  uint64_t seed = 0;
  double jitter = 0.1;          // relative std-dev of IDM parameter jitter
  double lc_duration_s = 3.0;
  double intent_lead_s = 1.5;   // start a logged lane change this early
  int32_t mobil_period_ticks = 100;
};

class AgentSim {
 public:
  AgentSim(const Scenario& sc, const AgentSimConfig& cfg, Arena& arena);
  // Advance from tick `k` to `k+1`. `ego_box` is the ego at tick k.
  void step(int64_t k, const Box& ego_box, double ego_v);
  // Set agent states for tick k without advancing (used at t = 0).
  void init_states();

  int32_t size() const { return n_; }
  const AgentRuntime& operator[](int32_t i) const { return a_[i]; }
  AgentRuntime* data() { return a_; }

 private:
  struct Occ {
    double s, v, length;
    int32_t who;  // agent index, or -1 for the ego
  };
  const Scenario& sc_;
  AgentSimConfig cfg_;
  AgentRuntime* a_;
  int32_t n_;
  int32_t n_lanes_;
  Occ* occ_;         // n_lanes * (n_ + 1)
  int32_t* occ_n_;   // per lane count
  uint8_t* lane_used_;  // lanes some simulated agent reads this tick
  int32_t* proj_hint_;  // (n_ + 1) * n_lanes
  AgentState* next_;

  void replay_state(const AgentTrack& t, int64_t time_us, AgentState& out) const;
  void start_reactive(AgentRuntime& ag);
  void logged_speed(const AgentTrack& t, int64_t time_us, double& v, double& a) const;
  void build_occupancy(const Box& ego_box, double ego_v);
  void add_occ(int32_t lane_idx, double s, double v, double length, int32_t who);
  bool leader_in(int32_t lane_idx, double s, int32_t self, double& gap, double& lead_v, double self_len) const;
  bool follower_in(int32_t lane_idx, double s, int32_t self, double& gap, double& fol_v, int32_t& fol_who,
                   double self_len) const;
  void maybe_mobil(AgentRuntime& ag, int64_t k);
  void pose_from_frenet(AgentRuntime& ag, double lateral_rate);
};

}  // namespace crucible
