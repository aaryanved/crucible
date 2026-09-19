// Learned planner: a small MLP trained by imitation on nuPlan logs
// (planners/learned/train.py), exported to ONNX and run with ONNX Runtime's
// C++ API. The network maps the ego-frame features of features.hpp to 16
// future waypoints at 0.5 s spacing; the planner turns them into the SDK's
// 80-point trajectory. Inference is single-threaded so its cost is a
// property of the model, not of how many cores the worker happens to have.
#include <onnxruntime_cxx_api.h>

#include <memory>
#include <string>

#include "crucible/dmath.hpp"
#include "features.hpp"
#include "registry.hpp"

namespace crucible::planners {

namespace dm = dmath;

namespace {

std::string opt(const std::string& cfg, const std::string& key, const std::string& def) {
  const size_t p = cfg.find(key + "=");
  if (p == std::string::npos) return def;
  const size_t e = cfg.find(',', p);
  return cfg.substr(p + key.size() + 1, e == std::string::npos ? std::string::npos : e - p - key.size() - 1);
}

Ort::Env& env() {
  static Ort::Env e(ORT_LOGGING_LEVEL_WARNING, "crucible");
  return e;
}

class LearnedPlanner final : public sdk::Planner {
 public:
  explicit LearnedPlanner(const std::string& cfg) {
    std::string model = opt(cfg, "model", "");
    if (model.empty()) {
      const char* env_model = std::getenv("CRUCIBLE_LEARNED_MODEL");
      model = env_model ? env_model : "planners/learned/model/planner.onnx";
    }
    Ort::SessionOptions so;
    so.SetIntraOpNumThreads(1);
    so.SetInterOpNumThreads(1);
    so.SetExecutionMode(ExecutionMode::ORT_SEQUENTIAL);
    so.SetGraphOptimizationLevel(GraphOptimizationLevel::ORT_ENABLE_ALL);
    session_ = std::make_unique<Ort::Session>(env(), model.c_str(), so);
    mem_ = Ort::MemoryInfo::CreateCpu(OrtArenaAllocator, OrtMemTypeDefault);
  }
  const char* name() const override { return "learned"; }

  void reset(const sdk::EpisodeContext& ctx) override {
    scenario_ = std::make_unique<Scenario>(load_scenario(ctx.pack_path));
    feat_ = std::make_unique<learned::Featurizer>(*scenario_);
  }

  void plan(const sdk::Observation& obs, sdk::Trajectory& out) override {
    out.seq = obs.seq;
    out.status = 0;
    feat_->features(obs.ego, obs.agents, obs.num_agents, obs.signals, obs.num_signals, in_);
    const int64_t in_shape[2] = {1, learned::kFeatures};
    const int64_t out_shape[2] = {1, 2 * learned::kOutPts};
    Ort::Value in = Ort::Value::CreateTensor<float>(mem_, in_, learned::kFeatures, in_shape, 2);
    Ort::Value res = Ort::Value::CreateTensor<float>(mem_, wp_, 2 * learned::kOutPts, out_shape, 2);
    const char* in_names[] = {"features"};
    const char* out_names[] = {"waypoints"};
    session_->Run(Ort::RunOptions{nullptr}, in_names, &in, 1, out_names, &res, 1);

    // Route-relative waypoints: arc length along the route (from the ego's
    // projection) and lateral offset, at 0.5 s spacing.
    const learned::RoutePath& route = feat_->route();
    double s0, d0;
    route.project(obs.ego.x, obs.ego.y, s0, d0);
    constexpr int N = learned::kOutPts + 1;
    double ts[N], ss[N], ds[N];
    ts[0] = 0.0; ss[0] = 0.0; ds[0] = d0;
    for (int j = 1; j < N; ++j) {
      ts[j] = j * learned::kOutDt;
      // Vehicles do not reverse: arc length is non-decreasing.
      ss[j] = dm::max(ss[j - 1], static_cast<double>(wp_[2 * (j - 1)]) * learned::kPosScale);
      ds[j] = static_cast<double>(wp_[2 * (j - 1) + 1]) * learned::kLatScale;
    }
    // Monotone cubic Hermite slopes (Fritsch-Carlson), anchored at the
    // current speed so the plan starts where the vehicle is.
    double m[N], sec[N - 1];
    for (int j = 0; j + 1 < N; ++j) sec[j] = (ss[j + 1] - ss[j]) / learned::kOutDt;
    m[0] = dm::max(0.0, obs.ego.v);
    for (int j = 1; j + 1 < N; ++j) m[j] = sec[j - 1] * sec[j] <= 0.0 ? 0.0 : 0.5 * (sec[j - 1] + sec[j]);
    m[N - 1] = sec[N - 2];
    for (int j = 0; j + 1 < N; ++j) {
      if (sec[j] == 0.0) { m[j] = 0.0; m[j + 1] = 0.0; continue; }
      const double a = m[j] / sec[j], b = m[j + 1] / sec[j];
      const double r = a * a + b * b;
      if (r > 9.0) { const double t = 3.0 / dm::sqrt(r); m[j] = t * a * sec[j]; m[j + 1] = t * b * sec[j]; }
    }
    out.num_points = sdk::kTrajPoints;
    const double h = learned::kOutDt;
    for (int k = 0; k < sdk::kTrajPoints; ++k) {
      const double t = k * 0.1;
      int j = static_cast<int>(t / h);
      if (j > N - 2) j = N - 2;
      const double u = (t - ts[j]) / h, u2 = u * u, u3 = u2 * u;
      const double s = (2 * u3 - 3 * u2 + 1) * ss[j] + (u3 - 2 * u2 + u) * h * m[j] + (-2 * u3 + 3 * u2) * ss[j + 1] +
                       (u3 - u2) * h * m[j + 1];
      const double v = ((6 * u2 - 6 * u) * ss[j] + (3 * u2 - 4 * u + 1) * h * m[j] + (-6 * u2 + 6 * u) * ss[j + 1] +
                        (3 * u2 - 2 * u) * h * m[j + 1]) / h;
      const double acc = ((12 * u - 6) * ss[j] + (6 * u - 4) * h * m[j] + (-12 * u + 6) * ss[j + 1] +
                          (6 * u - 2) * h * m[j + 1]) / (h * h);
      const double d = ds[j] + (ds[j + 1] - ds[j]) * u;
      double x, y, hd;
      route.eval(s0 + s, d, x, y, hd);
      out.points[k] = {x, y, hd, dm::max(0.0, v), acc};
    }
  }

 private:
  std::unique_ptr<Ort::Session> session_;
  Ort::MemoryInfo mem_{nullptr};
  std::unique_ptr<Scenario> scenario_;
  std::unique_ptr<learned::Featurizer> feat_;
  float in_[learned::kFeatures];
  float wp_[2 * learned::kOutPts];
};

}  // namespace

std::unique_ptr<sdk::Planner> make_learned(const std::string& config) {
  return std::make_unique<LearnedPlanner>(config);
}

}  // namespace crucible::planners
