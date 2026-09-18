// Kinematic bicycle model of the ego vehicle (rear-axle reference) with
// actuator limits: bounded acceleration, jerk, steering angle and steering
// rate. Integrated with explicit Euler at the fixed virtual tick.
#pragma once

#include "crucible/planner_sdk.hpp"
#include "crucible/types.hpp"

namespace crucible {

struct EgoLimits {
  double a_min = -9.0;          // m/s^2 (full braking)
  double a_max = 3.5;           // m/s^2
  double jerk_max = 20.0;       // m/s^3, bounds |da/dt|
  double steer_max = 0.6;       // rad
  double steer_rate_max = 0.8;  // rad/s
};

struct EgoCommand {
  double a = 0.0;      // requested acceleration
  double steer = 0.0;  // requested wheel angle
};

class BicycleModel {
 public:
  BicycleModel(double wheelbase, EgoLimits limits = {}) : wheelbase_(wheelbase), lim_(limits) {}
  void step(EgoState& s, const EgoCommand& cmd, double dt) const;
  double wheelbase() const { return wheelbase_; }
  const EgoLimits& limits() const { return lim_; }

 private:
  double wheelbase_;
  EgoLimits lim_;
};

// Trajectory tracker: proportional speed tracking with acceleration
// feed-forward plus pure-pursuit steering. Stateless; all inputs explicit.
struct TrackerGains {
  double kv = 1.2;              // speed error gain, 1/s
  double preview_s = 0.0;       // longitudinal preview; >0 double-counts feed-forward
  double ld_min = 4.0;          // pure-pursuit lookahead floor, m
  double ld_gain = 0.6;         // lookahead per m/s
};

// `age_us` is virtual time elapsed since the trajectory's first point.
EgoCommand track_trajectory(const EgoState& ego, const sdk::Trajectory& traj, int64_t age_us,
                            double wheelbase, const TrackerGains& g = {});

class LaneMap;

// Conservative fallback: comfortable deceleration to a stop while keeping
// the lane the ego currently occupies.
EgoCommand fallback_command(const EgoState& ego, const LaneMap& map, double wheelbase, double decel = 3.0);

// Transform between the rear-axle reference and the geometric box centre.
Box ego_box(const EgoState& s, double length, double width, double wheelbase);

}  // namespace crucible
