// Built-in planner registry and the in-process planner endpoint.
#pragma once

#include <memory>
#include <string>
#include <vector>

#include "crucible/planner_sdk.hpp"
#include "crucible/simulator.hpp"

namespace crucible::planners {

// `spec` is "name" or "name:key=value,key=value".
std::unique_ptr<sdk::Planner> make_planner(const std::string& spec);
std::vector<std::string> planner_names();

std::unique_ptr<sdk::Planner> make_straight();
std::unique_ptr<sdk::Planner> make_learned(const std::string& config);
std::unique_ptr<sdk::Planner> make_fault_planner(const std::string& kind, const std::string& cfg);

// Runs a planner object on the simulator's own thread and measures the call
// with the monotonic clock.
class InProcessEndpoint final : public PlannerEndpoint {
 public:
  explicit InProcessEndpoint(std::string spec);
  std::string name() const override { return spec_; }
  void reset(const sdk::EpisodeContext& ctx) override { planner_->reset(ctx); }
  PlanResult plan(const sdk::Observation& obs, sdk::Trajectory& out, int64_t budget_ns) override;

 private:
  std::string spec_;
  std::unique_ptr<sdk::Planner> planner_;
};

}  // namespace crucible::planners
