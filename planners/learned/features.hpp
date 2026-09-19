// Feature extraction for the learned planner. Used identically at training
// time (crucible-sim features, from logged states) and at run time (from
// the planner's observation), so the model never sees a train/serve skew.
//
// Layout (all in the ego frame: rear axle origin, x forward, y left):
//   [0..3]    ego speed/10, accel/3, steer, lane speed limit/10
//   [4..67]   32 route centreline points every 2 m ahead, (x, y)/50
//   [68..227] 16 nearest agents within 60 m, 10 values each:
//             x/50, y/50, cos dh, sin dh, vx/10, vy/10, length/5, width/3,
//             is_pedestrian, valid
//   [228..229] red stop line ahead on the route (1/0), its distance/50
//             (1.0 when there is none within the route)
// Target: 16 future rear-axle positions at 0.5 s spacing in route
// coordinates: arc length along the route from the ego's projection /50, and
// signed lateral offset from the centreline. Decoding onto the route keeps
// closed-loop plans on the lane geometry.
#pragma once

#include <cstdint>

#include "crucible/planner_sdk.hpp"
#include "crucible/scenario.hpp"

namespace crucible::learned {

inline constexpr int kRoutePts = 32;
inline constexpr double kRouteStep = 2.0;
inline constexpr int kAgents = 16;
inline constexpr int kAgentFeat = 10;
inline constexpr int kEgoFeat = 4;
inline constexpr int kSignalFeat = 2;
inline constexpr int kFeatures = kEgoFeat + 2 * kRoutePts + kAgents * kAgentFeat + kSignalFeat;  // 230
inline constexpr int kOutPts = 16;
inline constexpr double kOutDt = 0.5;
inline constexpr double kPosScale = 50.0;
inline constexpr double kLatScale = 5.0;  // lateral offset target scale

// Dense route polyline (1 m spacing) from the ego's lane through
// successors, preferring the logged route.
class RoutePath {
 public:
  static constexpr int kMax = 260;
  // `red(lane)` returns the stop line (metres along `lane`) if its signal is
  // red, else -1; the first red stop line ahead on the route sets stop_s.
  template <typename Red>
  void build(const Scenario& sc, double x, double y, double heading, Red red);
  double stop_s = -1.0;  // arc length from the ego's projection to a red stop line, or -1
  // Arc length (from the ego's projection) and signed lateral offset.
  void project(double x, double y, double& s, double& d) const;
  void eval(double s, double d, double& x, double& y, double& h) const;
  double speed_limit = 0.0;

 private:
  double px_[kMax], py_[kMax], ph_[kMax];
  int n_ = 0;
  double s0_ = 0.0;  // arc length of the ego's projection within the polyline
};

class Featurizer {
 public:
  explicit Featurizer(const Scenario& sc) : sc_(sc) {}
  // Also leaves the route used for the features in route().
  void features(const sdk::EgoObs& ego, const sdk::AgentObs* agents, int n, const sdk::SignalObs* signals,
                int n_signals, float* out);
  const RoutePath& route() const { return route_; }

 private:
  const Scenario& sc_;
  RoutePath route_;
};

}  // namespace crucible::learned
