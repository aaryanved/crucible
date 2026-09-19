// PDM-style rule-based planner.
//
// Follows the approach of PDM-Closed (Dauner et al., 2023):
//   1. Build a reference path along the centreline of the ego's lane,
//      continuing through successor lanes.
//   2. Generate proposals: a grid of IDM target speeds x lateral offsets.
//      Offsets include small in-lane nudges and, where a neighbour lane
//      exists, a full lane change. Offsets ramp in smoothly from the ego's
//      current lateral position.
//   3. Roll every proposal forward with IDM against constant-velocity
//      forecasts of the agents.
//   4. Score: multiplicative gates (no at-fault collision, stays on the
//      drivable area) times a weighted mix of progress, time-to-collision,
//      comfort and lane keeping. The best proposal becomes the trajectory.
//
// Everything is deterministic (fixed proposal order, dmath, no containers
// with unspecified iteration order) and allocation-free after reset().
#include "pdm_planner.hpp"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>

#include "crucible/dmath.hpp"
#include "crucible/scenario.hpp"
#include "crucible/util.hpp"

namespace crucible::planners {

namespace dm = dmath;

namespace {

constexpr double kStep = 0.1;          // rollout step, s (matches trajectory spacing)
constexpr int kHorizon = sdk::kTrajPoints;  // 80 steps = 8 s
constexpr double kPathDs = 1.0;        // reference path resolution, m
constexpr int kMaxPath = 400;
constexpr int kMaxProposals = 64;

}  // namespace

PdmConfig PdmConfig::parse(const std::string& cfg) {
  PdmConfig c;
  size_t start = 0;
  while (start < cfg.size()) {
    size_t end = cfg.find(',', start);
    if (end == std::string::npos) end = cfg.size();
    const std::string kv = cfg.substr(start, end - start);
    const size_t eq = kv.find('=');
    if (eq != std::string::npos) {
      const std::string k = kv.substr(0, eq);
      const double v = std::strtod(kv.c_str() + eq + 1, nullptr);
      if (k == "speeds") c.num_speeds = static_cast<int>(v);
      else if (k == "offsets") c.num_offsets = static_cast<int>(v);
      else if (k == "check_horizon") c.check_horizon_s = v;
      else if (k == "check_substeps") c.check_substeps = static_cast<int>(v);
      else if (k == "lane_change") c.lane_changes = v != 0.0;
      else if (k == "headway") c.idm_T = v;
      else if (k == "aggr") c.aggressiveness = v;
      else if (k == "ttc") c.ttc_threshold_s = v;
      else if (k == "affect") c.affect = v;
      else if (k == "signals") c.obey_signals = v != 0.0;
      else if (k == "stale_ms") c.stale_ms = v;
    }
    start = end + 1;
  }
  c.num_speeds = std::clamp(c.num_speeds, 1, 8);
  c.num_offsets = std::clamp(c.num_offsets, 1, 5);
  c.check_substeps = std::clamp(c.check_substeps, 1, 10);
  return c;
}

PdmPlanner::PdmPlanner(PdmConfig cfg) : cfg_(cfg) {
  path_x_.resize(kMaxPath);
  path_y_.resize(kMaxPath);
  path_h_.resize(kMaxPath);
  path_k_.resize(kMaxPath);
  path_vlim_.resize(kMaxPath);
  path_sin_.resize(kMaxPath);
  path_cos_.resize(kMaxPath);
  agent_relevant_.resize(sdk::kMaxAgents);
  band_.resize(static_cast<size_t>(kHorizon + 1) * sdk::kMaxAgents);
  band_n_.resize(kHorizon + 1);
  agent_s_.resize(static_cast<size_t>(sdk::kMaxAgents) * (kHorizon + 1));
  agent_d_.resize(static_cast<size_t>(sdk::kMaxAgents) * (kHorizon + 1));
  props_.resize(kMaxProposals);
}

PdmPlanner::~PdmPlanner() = default;

void PdmPlanner::reset(const sdk::EpisodeContext& ctx) {
  scenario_ = std::make_unique<Scenario>(load_scenario(ctx.pack_path));
  ego_length_ = ctx.ego_length;
  ego_width_ = ctx.ego_width;
  wheelbase_ = ctx.ego_wheelbase;
  lane_hint_ = -1;
  uint64_t h = 1469598103934665603ULL;  // FNV-1a of the scenario id
  for (const char* c = ctx.scenario_id; *c; ++c) { h ^= static_cast<uint8_t>(*c); h *= 1099511628211ULL; }
  affected_ = cfg_.affect > 0.0 && static_cast<double>(h % 10000) < cfg_.affect * 10000.0;
  const int depth = static_cast<int>(cfg_.stale_ms / 100.0) + 1;
  if (affected_ && static_cast<int>(history_.size()) != depth) history_.resize(static_cast<size_t>(depth));
  hist_head_ = hist_count_ = 0;
}

// Reference path: centreline of the current lane from a little behind the
// ego, continuing through first successors (preferring the logged route).
void PdmPlanner::build_path(const sdk::Observation& obs) {
  const LaneMap& map = scenario_->map;
  const Frenet f = map.nearest_on_route(obs.ego.x, obs.ego.y, obs.ego.heading, scenario_->route);
  lane_ = f.lane;
  ego_d_ = f.d;
  const Lane* lane = map.lane(f.lane);
  left_ = lane ? lane->left : -1;
  right_ = lane ? lane->right : -1;
  lane_width_ = lane ? lane->width : 3.6;

  // Stop line of `lane` if its signal is red, else -1.
  auto red_stop = [&](int32_t lane) {
    for (int32_t i = 0; i < obs.num_signals; ++i)
      if (obs.signals[i].lane == lane) return obs.signals[i].state == sdk::kSignalRed ? obs.signals[i].stop_s : -1.0;
    return -1.0;
  };
  int32_t cur = f.lane;
  double s = f.s - 5.0;
  n_path_ = 0;
  path_s0_ = 5.0;  // ego sits 5 m into the path
  stop_s_ = -1.0;
  // The current lane's own stop line, if the front bumper has not passed it.
  if (cfg_.obey_signals) {
    // Logged stop polygons are deep, so a queued car often sits a few metres
    // past the line's centre: a slow ego up to 5 m past it holds where it is.
    const double ls = red_stop(f.lane);
    const double front = f.s + wheelbase_ * 0.5 + ego_length_ * 0.5;
    if (ls >= 0.0 && (ls > front - 0.5 || (front - ls < 5.0 && obs.ego.v < 3.0)))
      stop_s_ = path_s0_ + (std::max(ls, front) - f.s);
  }
  while (n_path_ < kMaxPath && cur >= 0) {
    const Lane* l = map.lane(cur);
    double x, y, h;
    map.eval(cur, s, 0.0, x, y, h);
    path_x_[n_path_] = x;
    path_y_[n_path_] = y;
    path_h_[n_path_] = h;
    dm::sincos(h, path_sin_[n_path_], path_cos_[n_path_]);
    path_vlim_[n_path_] = l->speed_limit;
    ++n_path_;
    s += kPathDs;
    if (s > l->length) {
      int32_t next = -1;
      for (int32_t sc : l->successors) {
        if (std::find(scenario_->route.begin(), scenario_->route.end(), sc) != scenario_->route.end()) { next = sc; break; }
      }
      if (next < 0 && !l->successors.empty()) next = l->successors.front();
      if (next < 0) {
        // Dead end: extend straight so rollouts beyond the map still have a path
        // (the drivable-area gate will reject them).
        if (s > l->length + 60.0) break;
        continue;
      }
      s -= l->length;
      cur = next;
      // Entering a lane whose signal is red: its start is a stop line.
      if (cfg_.obey_signals && stop_s_ < 0.0) {
        const double ls = red_stop(cur);
        if (ls >= 0.0) stop_s_ = static_cast<double>(n_path_) * kPathDs - s + ls;
      }
    }
  }
  // Curvature from heading differences; curve speed limit v^2 * k <= a_lat.
  for (int i = 0; i < n_path_; ++i) {
    const int a = i > 0 ? i - 1 : 0, b = i + 1 < n_path_ ? i + 1 : n_path_ - 1;
    const double dh = dm::wrap_angle(path_h_[b] - path_h_[a]);
    const double k = b > a ? dm::abs(dh) / (static_cast<double>(b - a) * kPathDs) : 0.0;
    path_k_[i] = k;
    if (k > 1e-4) path_vlim_[i] = dm::min(path_vlim_[i], dm::sqrt(cfg_.max_lat_accel / k));
  }
}

void PdmPlanner::path_pose(double s, double d, double& x, double& y, double& h) const {
  double fi = s / kPathDs;
  if (fi < 0.0) fi = 0.0;
  int i = static_cast<int>(fi);
  if (i >= n_path_ - 1) i = n_path_ - 2;
  if (i < 0) i = 0;
  const double f = fi - static_cast<double>(i);
  const double hx = path_h_[i];
  double sh, ch;
  dm::sincos(hx, sh, ch);
  const double bx = path_x_[i] + (path_x_[i + 1] - path_x_[i]) * f;
  const double by = path_y_[i] + (path_y_[i + 1] - path_y_[i]) * f;
  // Past the end: continue straight.
  const double over = s - static_cast<double>(n_path_ - 1) * kPathDs;
  const double ex = over > 0.0 ? over * ch : 0.0, ey = over > 0.0 ? over * sh : 0.0;
  x = bx + ex - d * sh;
  y = by + ey + d * ch;
  h = hx;
}

double PdmPlanner::vlim_at(double s) const {
  int i = static_cast<int>(s / kPathDs);
  if (i < 0) i = 0;
  if (i >= n_path_) i = n_path_ - 1;
  return path_vlim_[i];
}

// Project a point onto the reference path, searching a window around `hint`
// (or coarse-to-fine over the whole path without one).
void PdmPlanner::project(double x, double y, int& hint, double& s, double& d) const {
  int lo, hi;
  if (hint < 0) {
    double best = 1e300;
    int bi = 0;
    for (int i = 0; i < n_path_; i += 8) {
      const double dx = x - path_x_[i], dy = y - path_y_[i];
      const double q = dx * dx + dy * dy;
      if (q < best) { best = q; bi = i; }
    }
    lo = std::max(0, bi - 8);
    hi = std::min(n_path_ - 1, bi + 8);
  } else {
    // Consecutive forecast steps move an agent at most a few path points.
    lo = std::max(0, hint - 8);
    hi = std::min(n_path_ - 1, hint + 8);
  }
  double best = 1e300;
  int bi = lo;
  for (int i = lo; i <= hi; ++i) {
    const double dx = x - path_x_[i], dy = y - path_y_[i];
    const double q = dx * dx + dy * dy;
    if (q < best) { best = q; bi = i; }
  }
  hint = bi;
  const double sh = path_sin_[bi], ch = path_cos_[bi];
  const double dx = x - path_x_[bi], dy = y - path_y_[bi];
  s = static_cast<double>(bi) * kPathDs + dx * ch + dy * sh;
  d = -dx * sh + dy * ch;
}

// Constant-velocity forecasts of every observed agent, in path coordinates.
// Agents that cannot come within reach of the ego inside the horizon are
// marked irrelevant and skipped by rollouts and scoring.
void PdmPlanner::forecast_agents(const sdk::Observation& obs) {
  n_agents_ = obs.num_agents;
  const double horizon = kHorizon * kStep;
  for (int a = 0; a < n_agents_; ++a) {
    const sdk::AgentObs& ag = obs.agents[a];
    const double dx = ag.x - obs.ego.x, dy = ag.y - obs.ego.y;
    const double reach = (obs.ego.v + dm::sqrt(ag.vx * ag.vx + ag.vy * ag.vy) + 3.0) * horizon + 15.0;
    agent_relevant_[static_cast<size_t>(a)] = dx * dx + dy * dy <= reach * reach;
    if (!agent_relevant_[static_cast<size_t>(a)]) continue;
    int hint = -1;
    for (int k = 0; k <= kHorizon; ++k) {
      const double t = k * kStep;
      double s, d;
      project(ag.x + ag.vx * t, ag.y + ag.vy * t, hint, s, d);
      agent_s_[static_cast<size_t>(a) * (kHorizon + 1) + k] = s;
      agent_d_[static_cast<size_t>(a) * (kHorizon + 1) + k] = d;
    }
  }
  // Per step, the agents inside the lateral band any proposal can occupy.
  const double band = lane_width_ + 1.5 + ego_width_ * 0.5 + 2.5 + dm::abs(ego_d_);
  for (int k = 0; k <= kHorizon; ++k) {
    int n = 0;
    for (int a = 0; a < n_agents_; ++a) {
      if (!agent_relevant_[static_cast<size_t>(a)]) continue;
      if (dm::abs(agent_d_[static_cast<size_t>(a) * (kHorizon + 1) + k]) > band + obs.agents[a].width * 0.5) continue;
      band_[static_cast<size_t>(k) * sdk::kMaxAgents + static_cast<size_t>(n++)] = a;
    }
    band_n_[static_cast<size_t>(k)] = n;
  }
}

void PdmPlanner::rollout(const sdk::Observation& obs, Proposal& p) const {
  const double v_start = obs.ego.v;
  double s = path_s0_, v = v_start, a_prev = obs.ego.a;
  const double ramp = dm::max(20.0, 2.5 * v_start);
  const double half_ego = ego_width_ * 0.5;
  IdmParams idm;
  idm.T = cfg_.idm_T;
  idm.s0 = 2.5;
  idm.a = 1.5 * cfg_.aggressiveness;
  idm.b = 3.0;

  for (int k = 0; k <= kHorizon; ++k) {
    // Lateral offset ramps from the current offset to the target with a
    // smoothstep in arc length.
    const double u = dm::clamp((s - path_s0_) / ramp, 0.0, 1.0);
    const double blend = u * u * (3.0 - 2.0 * u);
    const double d = p.d0 + (p.target_d - p.d0) * blend;
    double x, y, h;
    path_pose(s, d, x, y, h);
    // Heading includes the lateral ramp slope.
    const double dd_ds = (p.target_d - p.d0) * 6.0 * u * (1.0 - u) / ramp;
    h = dm::wrap_angle(h + dm::atan(dd_ds));
    p.x[k] = x; p.y[k] = y; p.h[k] = h; p.v[k] = v; p.s[k] = s; p.d[k] = d;

    if (k == kHorizon) { p.a[k] = 0.0; break; }
    // Leader: nearest forecast agent ahead within our lateral corridor.
    double gap = 1e9, lead_v = 0.0;
    bool has = false;
    const int nb = band_n_[static_cast<size_t>(k)];
    for (int bi = 0; bi < nb; ++bi) {
      const int ai = band_[static_cast<size_t>(k) * sdk::kMaxAgents + static_cast<size_t>(bi)];
      const double as = agent_s_[static_cast<size_t>(ai) * (kHorizon + 1) + k];
      const double ad = agent_d_[static_cast<size_t>(ai) * (kHorizon + 1) + k];
      const sdk::AgentObs& ag = obs.agents[ai];
      const double lat_margin = half_ego + ag.width * 0.5 + (ag.type == 1 ? 1.0 : 0.3);
      if (dm::abs(ad - d) > lat_margin) continue;
      const double ds = as - s;
      if (ds <= 0.0) continue;
      // Bumper gap: s is the rear axle, half a wheelbase behind the ego centre.
      const double g = ds - 0.5 * (ego_length_ + ag.length) - wheelbase_ * 0.5;
      if (g < gap) {
        gap = g;
        // Speed of the agent along the path.
        double sh, ch;
        dm::sincos(h, sh, ch);
        lead_v = ag.vx * ch + ag.vy * sh;
        has = true;
      }
    }
    // A red stop line ahead acts as a stationary leader, unless the vehicle
    // could not stop for it at a hard 6 m/s^2 from where it started
    // (dilemma zone: stopping would be the more dangerous choice).
    if (stop_s_ >= 0.0 && stop_feasible_) {
      const double g = stop_s_ - (s + wheelbase_ * 0.5 + ego_length_ * 0.5);
      if (g > -1.0 && g < gap) {
        gap = dm::max(0.05, g);
        lead_v = 0.0;
        has = true;
      }
    }
    idm.v0 = dm::max(0.1, p.speed_frac * vlim_at(s + v * 1.5));
    double acc = idm_accel(idm, v, gap, has ? v - lead_v : 0.0, has);
    // Respect the vehicle's jerk limit so the plan is trackable.
    const double jmax = 4.0 * kStep;
    acc = dm::clamp(acc, a_prev - jmax, a_prev + jmax);
    acc = dm::clamp(acc, -7.0, 2.5);
    p.a[k] = acc;
    a_prev = acc;
    const double nv = dm::max(0.0, v + acc * kStep);
    s += 0.5 * (v + nv) * kStep;
    v = nv;
  }
}

void PdmPlanner::score(const sdk::Observation& obs, Proposal& p) const {
  const LaneMap& map = scenario_->map;
  p.collision = false;
  p.offroad = false;
  p.min_ttc = 1e9;
  const int check_steps = static_cast<int>(cfg_.check_horizon_s / kStep + 0.5);
  const double off = wheelbase_ * 0.5;
  for (int k = 1; k <= check_steps && k <= kHorizon; ++k) {
    for (int sub = 0; sub < cfg_.check_substeps; ++sub) {
      // Sub-steps interpolate between rollout samples (a finer collision check).
      const double f = static_cast<double>(sub + 1) / static_cast<double>(cfg_.check_substeps);
      const double x = p.x[k - 1] + (p.x[k] - p.x[k - 1]) * f;
      const double y = p.y[k - 1] + (p.y[k] - p.y[k - 1]) * f;
      const double h = p.h[k - 1] + dm::wrap_angle(p.h[k] - p.h[k - 1]) * f;
      const double t = (static_cast<double>(k - 1) + f) * kStep;
      double sh, ch;
      dm::sincos(h, sh, ch);
      // Rollout poses are rear-axle referenced like the ego state.
      const Box eb{x + ch * off, y + sh * off, h, ego_length_, ego_width_};
      if (sub + 1 == cfg_.check_substeps) {
        double xs[4], ys[4];
        box_corners(eb, xs, ys);
        for (int c = 0; c < 4; ++c)
          if (!map.drivable(xs[c], ys[c])) p.offroad = true;
      }
      for (int ai = 0; ai < n_agents_; ++ai) {
        if (!agent_relevant_[static_cast<size_t>(ai)]) continue;
        const sdk::AgentObs& ag = obs.agents[ai];
        const double ax = ag.x + ag.vx * t, ay = ag.y + ag.vy * t;
        const double dx = ax - eb.cx, dy = ay - eb.cy;
        if (dx * dx + dy * dy > 144.0) continue;
        const Box ab{ax, ay, ag.heading, ag.length, ag.width};
        if (!boxes_overlap(eb, ab)) continue;
        // At fault unless the agent is behind us, closing from the rear.
        const double rel = dx * ch + dy * sh;
        if (rel > -0.5 * ego_length_) p.collision = true;
        if (t < p.min_ttc && rel > 0.0) p.min_ttc = t;
      }
    }
  }
  double max_jerk = 0.0, max_lat = 0.0;
  for (int k = 1; k < kHorizon; ++k) {
    max_jerk = dm::max(max_jerk, dm::abs(p.a[k] - p.a[k - 1]) / kStep);
    const double yaw = dm::wrap_angle(p.h[k] - p.h[k - 1]) / kStep;
    max_lat = dm::max(max_lat, dm::abs(yaw * p.v[k]));
  }
  p.progress = p.s[kHorizon] - p.s[0];
  p.comfortable = max_jerk < 4.13 && max_lat < 4.0;
}

void PdmPlanner::plan(const sdk::Observation& obs_now, sdk::Trajectory& out) {
  // With the injected regression, agents come from an older observation
  // while the ego state stays current.
  const sdk::Observation* obs_ptr = &obs_now;
  if (affected_) {
    const int depth = static_cast<int>(history_.size());
    history_[static_cast<size_t>(hist_head_)] = obs_now;
    hist_head_ = (hist_head_ + 1) % depth;
    if (hist_count_ < depth) ++hist_count_;
    const int oldest = hist_count_ < depth ? 0 : hist_head_;
    std::memcpy(&delayed_, &history_[static_cast<size_t>(oldest)], sizeof(sdk::Observation));
    delayed_.ego = obs_now.ego;
    delayed_.seq = obs_now.seq;
    delayed_.sim_time_us = obs_now.sim_time_us;
    obs_ptr = &delayed_;
  }
  const sdk::Observation& obs = *obs_ptr;
  out.seq = obs.seq;
  out.status = 0;
  build_path(obs);
  forecast_agents(obs);
  stop_feasible_ = false;
  if (stop_s_ >= 0.0) {
    // A vehicle already waiting at (or nosed just over) the line stays put;
    // otherwise stop only if it takes no more than 6 m/s^2.
    const double gap0 = stop_s_ - (path_s0_ + wheelbase_ * 0.5 + ego_length_ * 0.5);
    stop_feasible_ = gap0 > -0.5 && (obs.ego.v < 1.0 || (gap0 > 0.0 && obs.ego.v * obs.ego.v / (2.0 * gap0) <= 6.0));
  }

  // Proposal grid.
  static const double kSpeedFracs[8] = {1.0, 0.8, 0.6, 0.4, 0.2, 0.9, 0.7, 0.5};
  static const double kOffsets[5] = {0.0, -0.8, 0.8, -1.5, 1.5};
  int n = 0;
  auto add = [&](double frac, double target_d) {
    if (n >= kMaxProposals) return;
    Proposal& p = props_[static_cast<size_t>(n++)];
    p.speed_frac = frac;
    p.target_d = target_d;
    p.d0 = ego_d_;
    rollout(obs, p);
    score(obs, p);
  };
  for (int si = 0; si < cfg_.num_speeds; ++si)
    for (int oi = 0; oi < cfg_.num_offsets; ++oi) add(kSpeedFracs[si], kOffsets[oi]);
  if (cfg_.lane_changes) {
    for (int si = 0; si < cfg_.num_speeds && si < 3; ++si) {
      if (left_ >= 0) add(kSpeedFracs[si], lane_width_);
      if (right_ >= 0) add(kSpeedFracs[si], -lane_width_);
    }
  }

  double max_progress = 1e-3;
  for (int i = 0; i < n; ++i)
    if (!props_[static_cast<size_t>(i)].collision && !props_[static_cast<size_t>(i)].offroad)
      max_progress = dm::max(max_progress, props_[static_cast<size_t>(i)].progress);

  int best = -1;
  double best_score = -1.0;
  for (int i = 0; i < n; ++i) {
    Proposal& p = props_[static_cast<size_t>(i)];
    const double gate = (p.collision ? 0.0 : 1.0) * (p.offroad ? 0.0 : 1.0);
    const double progress = dm::clamp(p.progress / max_progress, 0.0, 1.0);
    const double ttc = p.min_ttc > cfg_.ttc_threshold_s ? 1.0 : 0.0;
    const double comfort = p.comfortable ? 1.0 : 0.0;
    const double keep = 1.0 - dm::min(1.0, dm::abs(p.target_d) / (lane_width_ + 1e-9));
    const double weighted = (5.0 * progress + 5.0 * ttc + 2.0 * comfort + 1.0 * keep) / 13.0;
    p.score = gate * weighted;
    // Strictly greater: ties keep the earlier proposal (fixed order).
    if (p.score > best_score) { best_score = p.score; best = i; }
  }
  // If every proposal fails a gate, take the slowest in-lane proposal:
  // braking in lane is the least-bad action.
  if (best_score <= 0.0) {
    best = 0;
    for (int i = 0; i < n; ++i)
      if (props_[static_cast<size_t>(i)].target_d == 0.0 &&
          props_[static_cast<size_t>(i)].progress < props_[static_cast<size_t>(best)].progress)
        best = i;
  }
  const Proposal& p = props_[static_cast<size_t>(best)];
  out.num_points = kHorizon;
  for (int k = 0; k < kHorizon; ++k) out.points[k] = {p.x[k], p.y[k], p.h[k], p.v[k], p.a[k]};
  last_choice_ = best;
}

std::unique_ptr<sdk::Planner> make_pdm(const std::string& config) {
  return std::make_unique<PdmPlanner>(PdmConfig::parse(config));
}

}  // namespace crucible::planners
