#include "crucible/metrics.hpp"

#include <cstdio>

#include "crucible/dmath.hpp"
#include "crucible/ego_model.hpp"

namespace crucible {

namespace dm = dmath;

namespace {
constexpr double kDt = static_cast<double>(kTickUs) * 1e-6;
// Comfort bounds (same as the nuPlan closed-loop comfort metric).
constexpr double kMaxJerk = 4.13;
constexpr double kMaxLatAccel = 4.89;
constexpr double kMaxYawRate = 0.95;
constexpr double kMaxLonAccel = 2.40;
constexpr double kMinLonAccel = -4.05;
constexpr double kSpeedTolerance = 0.5;  // m/s grace above the limit
constexpr int kTtcEveryTicks = 10;
}  // namespace

MetricsAccumulator::MetricsAccumulator(const Scenario& sc, Arena& arena) : sc_(sc) {
  const size_t na = sc.agents.size();
  collided_ = arena.alloc_array<bool>(na > 0 ? na : 1);
  n_expert_ = static_cast<int32_t>(sc.ego_log.size());
  expert_s_ = arena.alloc_array<double>(static_cast<size_t>(n_expert_));
  for (int32_t i = 1; i < n_expert_; ++i) {
    const double dx = sc.ego_log[static_cast<size_t>(i)].x - sc.ego_log[static_cast<size_t>(i - 1)].x;
    const double dy = sc.ego_log[static_cast<size_t>(i)].y - sc.ego_log[static_cast<size_t>(i - 1)].y;
    expert_s_[i] = expert_s_[i - 1] + dm::sqrt(dx * dx + dy * dy);
  }
  m_.expert_progress_m = expert_s_[n_expert_ - 1];
  n_stops_ = static_cast<int32_t>(sc.signals.size());
  stop_x_ = arena.alloc_array<double>(static_cast<size_t>(n_stops_ > 0 ? n_stops_ : 1));
  stop_y_ = arena.alloc_array<double>(static_cast<size_t>(n_stops_ > 0 ? n_stops_ : 1));
  for (int32_t i = 0; i < n_stops_; ++i) {
    double h;
    sc.map.eval(sc.signals[static_cast<size_t>(i)].lane, sc.signals[static_cast<size_t>(i)].stop_s, 0.0,
                stop_x_[i], stop_y_[i], h);
  }
}

double MetricsAccumulator::expert_arclength(double x, double y) {
  // Windowed projection onto the expert polyline, moving forward from the
  // previous match (the ego cannot reverse). The window spans at least 40
  // samples and 40 m of path, so it reaches past an expert that waited in
  // place (a long stationary run is many samples at one point).
  double best = 1e300, best_s = expert_s_[expert_hint_];
  int32_t best_i = expert_hint_;
  const int32_t lo = expert_hint_ > 2 ? expert_hint_ - 2 : 0;
  int32_t hi = expert_hint_ + 40 < n_expert_ - 1 ? expert_hint_ + 40 : n_expert_ - 1;
  while (hi < n_expert_ - 1 && expert_s_[hi] < expert_s_[expert_hint_] + 40.0) ++hi;
  for (int32_t i = lo; i < hi; ++i) {
    const auto& a = sc_.ego_log[static_cast<size_t>(i)];
    const auto& b = sc_.ego_log[static_cast<size_t>(i + 1)];
    const double ex = b.x - a.x, ey = b.y - a.y;
    const double len2 = ex * ex + ey * ey;
    double t = len2 > 1e-12 ? ((x - a.x) * ex + (y - a.y) * ey) / len2 : 0.0;
    t = dm::clamp(t, 0.0, 1.0);
    const double px = a.x + t * ex - x, py = a.y + t * ey - y;
    const double d2 = px * px + py * py;
    if (d2 < best) {
      best = d2;
      best_i = i;
      best_s = expert_s_[i] + t * (expert_s_[i + 1] - expert_s_[i]);
    }
  }
  expert_hint_ = best_i;
  return best_s;
}

double MetricsAccumulator::compute_ttc(const EgoState& ego, const AgentSim& agents) const {
  if (ego.v < 0.5) return kTtcHorizon;
  const Box eb0 = ego_box(ego, sc_.ego_length, sc_.ego_width, sc_.ego_wheelbase);
  double eh_s, eh_c;
  dm::sincos(ego.heading, eh_s, eh_c);
  const double evx = ego.v * eh_c, evy = ego.v * eh_s;
  const double radius = ego.v * kTtcHorizon + 30.0;
  double ttc = kTtcHorizon;
  for (int32_t i = 0; i < agents.size(); ++i) {
    const AgentRuntime& ag = agents[i];
    if (!ag.st.valid) continue;
    const double rx = ag.st.x - eb0.cx, ry = ag.st.y - eb0.cy;
    if (rx * rx + ry * ry > radius * radius) continue;
    if (rx * eh_c + ry * eh_s < 0.0) continue;  // behind the ego centre: not ego's conflict
    for (int step = 0; step * 0.1 < ttc; ++step) {
      const double tau = step * 0.1;
      const Box eb{eb0.cx + evx * tau, eb0.cy + evy * tau, eb0.heading, eb0.length, eb0.width};
      const Box ab{ag.st.x + ag.st.vx * tau, ag.st.y + ag.st.vy * tau, ag.st.heading, ag.length, ag.width};
      if (boxes_overlap(eb, ab)) {
        ttc = tau;
        break;
      }
    }
  }
  return ttc;
}

void MetricsAccumulator::observe(int64_t k, const EgoState& ego, const AgentSim& agents) {
  ++ticks_;
  const Box eb = ego_box(ego, sc_.ego_length, sc_.ego_width, sc_.ego_wheelbase);

  // Collisions, counted once per agent, with an at-fault heuristic.
  for (int32_t i = 0; i < agents.size(); ++i) {
    const AgentRuntime& ag = agents[i];
    if (!ag.st.valid || collided_[i]) continue;
    const Box ab{ag.st.x, ag.st.y, ag.st.heading, ag.length, ag.width};
    if (!boxes_overlap(eb, ab)) continue;
    collided_[i] = true;
    m_.collisions++;
    if (m_.first_collision_s < 0.0) m_.first_collision_s = static_cast<double>(k) * kDt;
    double sh, ch;
    dm::sincos(ego.heading, sh, ch);
    const double rel_fwd = (ab.cx - eb.cx) * ch + (ab.cy - eb.cy) * sh;
    const double rel_lat = -(ab.cx - eb.cx) * sh + (ab.cy - eb.cy) * ch;
    const bool ego_stopped = ego.v < 0.5;  // walking pace or slower: not the striking party
    const bool rear_hit = rel_fwd < -0.25 * sc_.ego_length;
    // Lateral approach rates towards each other in the ego frame.
    const double ego_lat_v = ego.v * dm::sin(ego.steer) * (rel_lat > 0.0 ? 1.0 : -1.0);
    const double ag_lat_v = -(-ag.st.vx * sh + ag.st.vy * ch) * (rel_lat > 0.0 ? 1.0 : -1.0);
    const bool side_hit = dm::abs(rel_fwd) < 0.25 * sc_.ego_length;
    bool at_fault;
    if (ego_stopped || rear_hit) at_fault = false;
    else if (side_hit) at_fault = ego_lat_v > ag_lat_v;
    else at_fault = true;  // frontal / rear-ending by the ego
    if (at_fault) m_.at_fault_collisions++;
  }

  // Drivable area: all four corners of the footprint must be on a lane.
  double xs[4], ys[4];
  box_corners(eb, xs, ys);
  bool on_road = true;
  for (int i = 0; i < 4 && on_road; ++i) on_road = sc_.map.drivable(xs[i], ys[i]);
  if (!on_road) ++offroad_ticks_;

  // Red lights: the front bumper crosses a signalled lane's stop line while
  // the signal is red (moving along the lane, or entering it already past
  // the line).
  // Only worth projecting when a stop line is within reach: at 10 ms a tick,
  // a line 30 m away cannot be crossed before the next one.
  bool near_stop = false;
  for (int32_t i = 0; i < n_stops_ && !near_stop; ++i) {
    const double dx = stop_x_[i] - ego.x, dy = stop_y_[i] - ego.y;
    near_stop = dx * dx + dy * dy < 30.0 * 30.0;
  }
  if (!near_stop) have_front_ = false;
  if (near_stop) {
    double sh, ch;
    dm::sincos(ego.heading, sh, ch);
    const double fx = eb.cx + ch * sc_.ego_length * 0.5, fy = eb.cy + sh * sc_.ego_length * 0.5;
    const Frenet f = sc_.map.nearest_on_route(fx, fy, ego.heading, sc_.route);
    const Lane* l = sc_.map.lane(f.lane);
    const bool inside = l && f.s >= 0.0 && f.s <= l->length && dm::abs(f.d) <= l->width * 0.5;
    const int32_t lane = inside ? f.lane : -1;
    const SignalTrack* sig = inside ? sc_.signal(lane) : nullptr;
    if (sig && have_front_ && sc_.signal_state(lane, static_cast<int64_t>(k) * kTickUs) == sdk::kSignalRed) {
      const bool crossed = lane == prev_front_lane_ ? prev_front_s_ < sig->stop_s && f.s >= sig->stop_s
                                                    : f.s >= sig->stop_s && f.s < sig->stop_s + 3.0;
      if (crossed) m_.red_light_violations++;
    }
    prev_front_lane_ = lane;
    prev_front_s_ = f.s;
    have_front_ = true;
  }

  // Time to collision, evaluated at 10 Hz.
  if (k % kTtcEveryTicks == 0) {
    const double ttc = compute_ttc(ego, agents);
    ++ttc_ticks_;
    if (ttc < kTtcThreshold) ++ttc_viol_;
    m_.min_ttc_s = dm::min(m_.min_ttc_s, ttc);
    int bin = ttc >= kTtcHorizon ? kTtcBins - 1 : static_cast<int>(ttc * 10.0 + 1e-9);
    if (bin > kTtcBins - 1) bin = kTtcBins - 1;
    m_.ttc_hist[static_cast<size_t>(bin)]++;
  }

  // Progress along the expert path.
  const double s = expert_arclength(ego.x, ego.y);
  if (k == 0) start_s_ = s;
  last_s_ = s;

  // Comfort. Jerk is differenced over 100 ms to suppress actuator-step noise.
  a_hist_[k % 11] = ego.a;
  if (have_prev_) {
    const double yaw_rate = dm::wrap_angle(ego.heading - prev_heading_) / kDt;
    const double lat = ego.v * yaw_rate;
    m_.max_abs_yaw_rate = dm::max(m_.max_abs_yaw_rate, dm::abs(yaw_rate));
    m_.max_abs_lat_accel = dm::max(m_.max_abs_lat_accel, dm::abs(lat));
    double jerk = 0.0;
    if (k >= 10) {
      jerk = (ego.a - a_hist_[(k - 10) % 11]) / 0.1;
      m_.max_abs_jerk = dm::max(m_.max_abs_jerk, dm::abs(jerk));
    }
    ++comfort_ticks_;
    if (dm::abs(jerk) > kMaxJerk || dm::abs(lat) > kMaxLatAccel || dm::abs(yaw_rate) > kMaxYawRate ||
        ego.a > kMaxLonAccel || ego.a < kMinLonAccel)
      ++comfort_viol_;
    prev_yaw_rate_ = yaw_rate;
  }
  prev_heading_ = ego.heading;
  have_prev_ = true;

  // Speed limit compliance.
  const double lim = sc_.map.speed_limit_at(eb.cx, eb.cy);
  if (lim > 0.0 && ego.v > lim + kSpeedTolerance) {
    ++speeding_ticks_;
    m_.max_overspeed = dm::max(m_.max_overspeed, ego.v - lim);
  }
}

Metrics MetricsAccumulator::finish() {
  const double n = ticks_ > 0 ? static_cast<double>(ticks_) : 1.0;
  m_.sim_seconds = static_cast<double>(ticks_) * kDt;
  m_.drivable_violation_fraction = static_cast<double>(offroad_ticks_) / n;
  m_.ttc_violation_fraction = ttc_ticks_ > 0 ? static_cast<double>(ttc_viol_) / static_cast<double>(ttc_ticks_) : 0.0;
  m_.comfort_violation_fraction =
      comfort_ticks_ > 0 ? static_cast<double>(comfort_viol_) / static_cast<double>(comfort_ticks_) : 0.0;
  m_.speeding_fraction = static_cast<double>(speeding_ticks_) / n;
  m_.stale_decision_fraction = static_cast<double>(stale_ticks_) / n;
  m_.ego_progress_m = dm::max(0.0, last_s_ - start_s_);
  if (m_.expert_progress_m < 1.0) {
    m_.progress_ratio = 1.0;  // expert did not move; any non-negative progress is full credit
  } else {
    m_.progress_ratio = dm::clamp(m_.ego_progress_m / m_.expert_progress_m, 0.0, 2.0);
  }
  m_.deadline_miss_rate =
      m_.plan_cycles > 0 ? static_cast<double>(m_.deadline_misses) / static_cast<double>(m_.plan_cycles) : 0.0;
  return m_;
}

std::string Metrics::to_json() const {
  char buf[2048];
  int n = std::snprintf(
      buf, sizeof buf,
      "{\"collisions\":%d,\"at_fault_collisions\":%d,\"first_collision_s\":%.3f,\"min_ttc_s\":%.3f,"
      "\"ttc_violation_fraction\":%.6f,\"drivable_violation_fraction\":%.6f,\"red_light_violations\":%d,"
      "\"ego_progress_m\":%.4f,"
      "\"expert_progress_m\":%.4f,\"progress_ratio\":%.6f,\"max_abs_jerk\":%.4f,\"max_abs_lat_accel\":%.4f,"
      "\"max_abs_yaw_rate\":%.4f,\"comfort_violation_fraction\":%.6f,\"speeding_fraction\":%.6f,"
      "\"max_overspeed\":%.4f,\"plan_cycles\":%d,\"deadline_misses\":%d,\"deadline_miss_rate\":%.6f,"
      "\"stale_decision_fraction\":%.6f,\"sim_seconds\":%.2f,\"ttc_hist\":[",
      collisions, at_fault_collisions, first_collision_s, min_ttc_s, ttc_violation_fraction,
      drivable_violation_fraction, red_light_violations, ego_progress_m, expert_progress_m, progress_ratio, max_abs_jerk,
      max_abs_lat_accel, max_abs_yaw_rate, comfort_violation_fraction, speeding_fraction, max_overspeed, plan_cycles,
      deadline_misses, deadline_miss_rate, stale_decision_fraction, sim_seconds);
  std::string s(buf, static_cast<size_t>(n));
  for (int i = 0; i < kTtcBins; ++i) {
    s += std::to_string(ttc_hist[static_cast<size_t>(i)]);
    if (i + 1 < kTtcBins) s += ',';
  }
  s += "]}";
  return s;
}

}  // namespace crucible
