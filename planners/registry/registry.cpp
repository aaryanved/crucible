#include "registry.hpp"

#include <chrono>
#include <stdexcept>

#include "../pdm_baseline/pdm_planner.hpp"

namespace crucible::planners {

std::vector<std::string> planner_names() { return {"straight", "pdm", "learned"}; }

std::unique_ptr<sdk::Planner> make_planner(const std::string& spec) {
  const auto colon = spec.find(':');
  const std::string name = spec.substr(0, colon);
  const std::string config = colon == std::string::npos ? "" : spec.substr(colon + 1);
  if (name == "straight") return make_straight();
  if (name == "pdm") return make_pdm(config);
  if (name == "learned") {
#if defined(CRUCIBLE_HAVE_ONNX)
    return make_learned(config);
#else
    throw std::runtime_error("learned planner not built (configure with ONNX Runtime)");
#endif
  }
  if (name == "sleep" || name == "hog" || name == "crash" || name == "spin" ||
      name == "nondet" || name == "probe") return make_fault_planner(name, config);
  throw std::runtime_error("unknown planner: " + name);
}

InProcessEndpoint::InProcessEndpoint(std::string spec) : spec_(std::move(spec)), planner_(make_planner(spec_)) {}

PlanResult InProcessEndpoint::plan(const sdk::Observation& obs, sdk::Trajectory& out, int64_t budget_ns) {
  const auto t0 = std::chrono::steady_clock::now();
  planner_->plan(obs, out);
  const auto t1 = std::chrono::steady_clock::now();
  PlanResult r;
  r.elapsed_ns = std::chrono::duration_cast<std::chrono::nanoseconds>(t1 - t0).count();
  r.outcome = r.elapsed_ns <= budget_ns ? PlanOutcome::OnTime : PlanOutcome::Late;
  return r;
}

}  // namespace crucible::planners
