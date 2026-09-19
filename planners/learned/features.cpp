#include "features.hpp"

#include <algorithm>

#include "crucible/dmath.hpp"

namespace crucible::learned {

namespace dm = dmath;

template <typename Red>
void RoutePath::build(const Scenario& sc, double x, double y, double heading, Red red) {
  const LaneMap& map = sc.map;
  const Frenet f = map.nearest_on_route(x, y, heading, sc.route);
  const Lane* lane = map.lane(f.lane);
  speed_limit = lane ? lane->speed_limit : 0.0;
  // Start 5 m behind the ego so projections of nearby points are interior.
  int32_t cur = f.lane;
  double s = f.s - 5.0;
  s0_ = 5.0;
  n_ = 0;
  stop_s = -1.0;
  {
    // As in the PDM planner: up to 5 m past a red line still means hold.
    const double ls = red(cur);
    const double front = f.s + sc.ego_wheelbase * 0.5 + sc.ego_length * 0.5;
    if (ls >= 0.0 && front - ls < 5.0) stop_s = std::max(ls, front) - f.s;
  }
  while (n_ < kMax && cur >= 0) {
    const Lane* l = map.lane(cur);
    while (l && s > l->length) {
      int32_t next = -1;
      for (int32_t c : l->successors)
        if (std::find(sc.route.begin(), sc.route.end(), c) != sc.route.end()) { next = c; break; }
      if (next < 0 && !l->successors.empty()) next = l->successors.front();
      if (next < 0) break;  // dead end: keep extrapolating along the last lane
      s -= l->length;
      cur = next;
      l = map.lane(cur);
      if (stop_s < 0.0) {
        const double ls = red(cur);
        if (ls >= 0.0) stop_s = static_cast<double>(n_) - s - s0_ + ls;
      }
    }
    map.eval(cur, s, 0.0, px_[n_], py_[n_], ph_[n_]);
    ++n_;
    s += 1.0;
  }
}

void RoutePath::project(double x, double y, double& s, double& d) const {
  double best = 1e300;
  int bi = 0;
  for (int i = 0; i < n_; ++i) {
    const double dx = x - px_[i], dy = y - py_[i];
    const double q = dx * dx + dy * dy;
    if (q < best) { best = q; bi = i; }
  }
  double sh, ch;
  dm::sincos(ph_[bi], sh, ch);
  const double dx = x - px_[bi], dy = y - py_[bi];
  s = static_cast<double>(bi) + dx * ch + dy * sh - s0_;
  d = -dx * sh + dy * ch;
}

void RoutePath::eval(double s, double d, double& x, double& y, double& h) const {
  double fi = s + s0_;
  if (fi < 0.0) fi = 0.0;
  int i = static_cast<int>(fi);
  if (i > n_ - 2) i = n_ - 2;
  const double f = fi - static_cast<double>(i);
  h = ph_[i] + dm::wrap_angle(ph_[i + 1] - ph_[i]) * dm::min(f, 1.0);
  double sh, ch;
  dm::sincos(h, sh, ch);
  const double over = fi - static_cast<double>(i);  // may exceed 1 past the end
  x = px_[i] + ch * over - sh * d;
  y = py_[i] + sh * over + ch * d;
}

void Featurizer::features(const sdk::EgoObs& ego, const sdk::AgentObs* agents, int n, const sdk::SignalObs* signals,
                          int n_signals, float* out) {
  for (int i = 0; i < kFeatures; ++i) out[i] = 0.0f;
  double sh, ch;
  dm::sincos(ego.heading, sh, ch);
  auto to_ego = [&](double x, double y, float& ex, float& ey) {
    const double dx = x - ego.x, dy = y - ego.y;
    ex = static_cast<float>((dx * ch + dy * sh) / kPosScale);
    ey = static_cast<float>((-dx * sh + dy * ch) / kPosScale);
  };
  route_.build(sc_, ego.x, ego.y, ego.heading, [&](int32_t lane) {
    for (int i = 0; i < n_signals; ++i)
      if (signals[i].lane == lane) return signals[i].state == sdk::kSignalRed ? signals[i].stop_s : -1.0;
    return -1.0;
  });
  float* sig = out + kEgoFeat + 2 * kRoutePts + kAgents * kAgentFeat;
  sig[0] = route_.stop_s >= 0.0 ? 1.0f : 0.0f;
  sig[1] = route_.stop_s >= 0.0 ? static_cast<float>(dm::min(1.0, route_.stop_s / kPosScale)) : 1.0f;
  out[0] = static_cast<float>(ego.v / 10.0);
  out[1] = static_cast<float>(ego.a / 3.0);
  out[2] = static_cast<float>(ego.steer);
  out[3] = static_cast<float>(route_.speed_limit / 10.0);
  double s0, d0;
  route_.project(ego.x, ego.y, s0, d0);
  for (int i = 0; i < kRoutePts; ++i) {
    double x, y, h;
    route_.eval(s0 + kRouteStep * i, 0.0, x, y, h);
    to_ego(x, y, out[kEgoFeat + 2 * i], out[kEgoFeat + 2 * i + 1]);
  }

  // Nearest agents, ties by id.
  int idx[sdk::kMaxAgents];
  int m = 0;
  for (int i = 0; i < n && m < sdk::kMaxAgents; ++i) {
    const double dx = agents[i].x - ego.x, dy = agents[i].y - ego.y;
    const double q = dx * dx + dy * dy;
    if (q > 60.0 * 60.0) continue;
    idx[m++] = i;
  }
  std::sort(idx, idx + m, [&](int a, int b) {
    const double qa = (agents[a].x - ego.x) * (agents[a].x - ego.x) + (agents[a].y - ego.y) * (agents[a].y - ego.y);
    const double qb = (agents[b].x - ego.x) * (agents[b].x - ego.x) + (agents[b].y - ego.y) * (agents[b].y - ego.y);
    return qa < qb || (qa == qb && agents[a].id < agents[b].id);
  });
  float* base = out + kEgoFeat + 2 * kRoutePts;
  for (int k = 0; k < std::min(m, kAgents); ++k) {
    const sdk::AgentObs& a = agents[idx[k]];
    float* o = base + k * kAgentFeat;
    to_ego(a.x, a.y, o[0], o[1]);
    const double dh = a.heading - ego.heading;
    o[2] = static_cast<float>(dm::cos(dh));
    o[3] = static_cast<float>(dm::sin(dh));
    o[4] = static_cast<float>((a.vx * ch + a.vy * sh) / 10.0);
    o[5] = static_cast<float>((-a.vx * sh + a.vy * ch) / 10.0);
    o[6] = static_cast<float>(a.length / 5.0);
    o[7] = static_cast<float>(a.width / 3.0);
    o[8] = a.type == 1 ? 1.0f : 0.0f;
    o[9] = 1.0f;
  }
}

}  // namespace crucible::learned
