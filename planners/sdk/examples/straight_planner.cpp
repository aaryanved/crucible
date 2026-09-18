// The simplest possible planner: hold the current heading and speed. Used as
// a smoke test of the planning loop and as the SDK's worked example.
#include "crucible/dmath.hpp"
#include "crucible/planner_sdk.hpp"
#include "registry.hpp"

namespace crucible::planners {

namespace {

class StraightPlanner final : public sdk::Planner {
 public:
  const char* name() const override { return "straight"; }
  void reset(const sdk::EpisodeContext&) override {}
  void plan(const sdk::Observation& obs, sdk::Trajectory& out) override {
    double sh, ch;
    dmath::sincos(obs.ego.heading, sh, ch);
    out.seq = obs.seq;
    out.status = 0;
    out.num_points = sdk::kTrajPoints;
    for (int i = 0; i < sdk::kTrajPoints; ++i) {
      const double t = static_cast<double>(i) * static_cast<double>(sdk::kTrajDtUs) * 1e-6;
      out.points[i] = {obs.ego.x + ch * obs.ego.v * t, obs.ego.y + sh * obs.ego.v * t, obs.ego.heading, obs.ego.v, 0.0};
    }
  }
};

}  // namespace

std::unique_ptr<sdk::Planner> make_straight() { return std::make_unique<StraightPlanner>(); }

}  // namespace crucible::planners
