// Synthetic scenario generator.
//
// Produces scenario packs without any external dataset. Each category builds
// a lane-graph map, places traffic, scripts an event (a hard brake, a
// cut-in, a crossing pedestrian, ...) and then runs a small traffic
// simulation at 10 ms to produce the logged trajectories, including the
// "expert" ego drive that progress is measured against. The generator uses
// the engine's deterministic math and RNG, so a (category, seed) pair maps
// to the same bytes on every platform.
#include "generator.hpp"

#include <algorithm>
#include <cstdio>
#include <stdexcept>

#include "crucible/agents.hpp"
#include "crucible/dmath.hpp"
#include "crucible/lane_map.hpp"
#include "crucible/util.hpp"
#include "scenario_generated.h"

namespace crucible::synth {

namespace dm = dmath;

namespace {

constexpr double kDt = 0.01;
constexpr int64_t kLogDtUs = 100'000;
constexpr int kLogEvery = 10;

struct LaneSpec {
  int32_t id;
  std::vector<Vec2> pts;
  double width = 3.6;
  double limit = 13.9;
  int32_t left = -1, right = -1;
  std::vector<int32_t> succ;
};

struct Veh {
  int32_t id = 0;
  bool ego = false;
  int32_t lane = 0;
  double s = 0, d = 0, v = 0, a = 0;
  double length = 4.6, width = 1.9;
  IdmParams idm;
  bool parked = false;
  bool alive = true;
  // scripted events
  double brake_at = -1, brake_decel = 0, brake_to = 0, resume_at = -1;
  bool braking = false;
  double lc_at = -1;
  int32_t lc_target = -1;
  double lc_trigger_s = -1;      // lane change when s passes this (merges)
  double lc_when_blocked = -1;   // lane change if leader is a stopped obstacle within this gap
  bool lc_active = false;
  double lc_t = 0, lc_d0 = 0, lc_dur = 3.0;
  double osc_period = 0, osc_amp = 0, osc_base = 0;  // stop-and-go head vehicle
  bool yields_to_peds = false;
  std::vector<AgentState> log;
  std::vector<EgoState> elog;
  std::vector<int32_t> route;
  double prev_heading = 0;
};

struct Ped {
  int32_t id;
  double x, y, vx, vy, start_t;
  std::vector<AgentState> log;
};

struct World {
  LaneMap map;
  std::vector<LaneSpec> specs;
  std::vector<Veh> veh;  // veh[0] is the ego
  std::vector<Ped> peds;
  double duration = 15.0;
  // Signalled lanes: lane id and the time its signal turns green (red before).
  std::vector<std::pair<int32_t, double>> signals;
  double t = 0.0;  // current simulation time, for signal state
};

bool red_at(const World& w, int32_t lane) {
  for (const auto& [l, t_green] : w.signals)
    if (l == lane) return w.t < t_green;
  return false;
}

LaneSpec straight_lane(int32_t id, double y, double x0, double x1, double limit) {
  LaneSpec l;
  l.id = id;
  l.pts = {{x0, y}, {x1, y}};
  l.limit = limit;
  return l;
}

LaneSpec arc_lane(int32_t id, double cx, double cy, double r, double a0, double a1, double limit) {
  LaneSpec l;
  l.id = id;
  l.limit = limit;
  const int n = static_cast<int>(dm::abs(a1 - a0) * r / 2.0) + 2;  // ~2 m spacing
  for (int i = 0; i <= n; ++i) {
    const double a = a0 + (a1 - a0) * static_cast<double>(i) / static_cast<double>(n);
    double s, c;
    dm::sincos(a, s, c);
    // Counter-clockwise travel: position on circle.
    l.pts.push_back({cx + r * c, cy + r * s});
  }
  return l;
}

void build_map(World& w) {
  for (auto& s : w.specs) {
    Lane l;
    l.id = s.id;
    l.pts = s.pts;
    l.width = s.width;
    l.speed_limit = s.limit;
    l.left = s.left;
    l.right = s.right;
    l.successors = s.succ;
    w.map.add_lane(std::move(l));
  }
  w.map.finalize();
}

double lane_len(const World& w, int32_t id) { return w.map.lane(id)->length; }

// Distance-ordered leader search: any vehicle whose footprint overlaps our
// lane corridor ahead of us.
bool find_leader(const World& w, const Veh& me, double& gap, double& lead_v, bool& lead_is_obstacle) {
  const Lane* l = w.map.lane(me.lane);
  double best = 1e300;
  bool found = false;
  for (const Veh& o : w.veh) {
    if (&o == &me || !o.alive) continue;
    double ox, oy, oh;
    w.map.eval(o.lane, o.s, o.d, ox, oy, oh);
    const Frenet f = w.map.project(me.lane, ox, oy);
    if (dm::abs(f.d) > l->width * 0.5 + o.width * 0.5 - 0.3) continue;
    const double ds = f.s - me.s;
    if (ds <= 0.0 || ds > 200.0) continue;
    if (ds < best) {
      best = ds;
      gap = ds - 0.5 * (me.length + o.length);
      lead_v = o.v;
      lead_is_obstacle = o.parked;
      found = true;
    }
  }
  // A red signal on the next lane: its stop line (our lane's end) is a
  // stationary leader.
  if (!l->successors.empty() && red_at(w, l->successors.front())) {
    const double ds = l->length - me.s;
    if (ds > 0.0 && ds < best) {
      best = ds;
      gap = ds - 0.5 * me.length;
      lead_v = 0.0;
      lead_is_obstacle = false;
      found = true;
    }
  }
  if (me.yields_to_peds) {
    for (const Ped& p : w.peds) {
      const Frenet f = w.map.project(me.lane, p.x, p.y);
      // Treat a pedestrian on or about to step onto the lane as a stopped leader.
      if (dm::abs(f.d) > l->width * 0.5 + 1.5) continue;
      const double ds = f.s - me.s;
      if (ds <= 0.0 || ds > 80.0) continue;
      if (ds < best) {
        best = ds;
        gap = ds - 0.5 * me.length - 1.0;
        lead_v = 0.0;
        lead_is_obstacle = false;
        found = true;
      }
    }
  }
  return found;
}

bool target_lane_clear(const World& w, const Veh& me, int32_t target) {
  double x, y, h;
  w.map.eval(me.lane, me.s, me.d, x, y, h);
  const Frenet tf = w.map.project(target, x, y);
  for (const Veh& o : w.veh) {
    if (&o == &me || !o.alive) continue;
    double ox, oy, oh;
    w.map.eval(o.lane, o.s, o.d, ox, oy, oh);
    const Frenet f = w.map.project(target, ox, oy);
    if (dm::abs(f.d) > 3.0) continue;
    const double ds = f.s - tf.s;
    const double need_front = 6.0 + me.v * 0.8, need_back = 8.0 + o.v * 1.0;
    if (ds > -need_back && ds < need_front) return false;
  }
  return true;
}

void start_lc(World& w, Veh& v, int32_t target) {
  double x, y, h;
  w.map.eval(v.lane, v.s, v.d, x, y, h);
  const Frenet tf = w.map.project(target, x, y);
  v.lane = target;
  v.s = tf.s;
  v.d = tf.d;
  v.lc_active = true;
  v.lc_d0 = tf.d;
  v.lc_t = 0.0;
}

void log_state(World& w, Veh& v) {
  if (!v.alive) {
    if (v.ego) v.elog.push_back(v.elog.back());
    else v.log.push_back(AgentState{});
    return;
  }
  double x, y, h;
  w.map.eval(v.lane, v.s, v.d, x, y, h);
  double lat_rate = 0.0;
  if (v.lc_active) {
    const double tau = v.lc_t / v.lc_dur;
    lat_rate = -v.lc_d0 * 0.5 * dm::kPi / v.lc_dur * dm::sin(dm::kPi * dm::min(tau, 1.0));
  }
  const double heading = dm::wrap_angle(h + (v.v > 0.5 ? dm::atan2(lat_rate, v.v) : 0.0));
  if (v.ego) {
    // The ego is logged at its rear axle; convert from the box centre.
    double sh, ch;
    dm::sincos(heading, sh, ch);
    const double off = 2.9 * 0.5;
    v.elog.push_back({x - ch * off, y - sh * off, heading, v.v, v.a, 0.0});
    if (v.route.empty() || v.route.back() != v.lane) v.route.push_back(v.lane);
  } else {
    double sh, ch;
    dm::sincos(heading, sh, ch);
    v.log.push_back({x, y, heading, v.v * ch, v.v * sh, true});
  }
}

void simulate(World& w) {
  const int n_steps = static_cast<int>(w.duration / kDt + 0.5);
  for (auto& v : w.veh) log_state(w, v);
  for (auto& p : w.peds) {
    const bool active = p.start_t <= 0.0;
    p.log.push_back({p.x, p.y, dm::atan2(p.vy, p.vx), active ? p.vx : 0.0, active ? p.vy : 0.0, true});
  }
  for (int step = 1; step <= n_steps; ++step) {
    const double t = step * kDt;
    w.t = t;
    // Accelerations from a snapshot of the world (Jacobi update).
    std::vector<double> acc(w.veh.size(), 0.0);
    for (size_t i = 0; i < w.veh.size(); ++i) {
      Veh& v = w.veh[i];
      if (!v.alive || v.parked) continue;
      IdmParams p = v.idm;
      if (v.osc_period > 0.0) p.v0 = dm::max(0.5, v.osc_base + v.osc_amp * dm::sin(dm::kTwoPi * t / v.osc_period));
      double gap = 1e9, lv = 0.0;
      bool obstacle = false;
      const bool has = find_leader(w, v, gap, lv, obstacle);
      double a = idm_accel(p, v.v, gap, has ? v.v - lv : 0.0, has);
      if (v.brake_at >= 0.0 && t >= v.brake_at && (v.resume_at < 0.0 || t < v.resume_at)) {
        v.braking = true;
        a = v.v > v.brake_to ? -v.brake_decel : dm::min(a, 0.0);
      }
      // Planned lane changes: blocked by a stopped obstacle, or at a trigger point.
      if (!v.lc_active && v.lc_target >= 0) {
        const bool blocked = v.lc_when_blocked > 0.0 && has && obstacle && gap < v.lc_when_blocked;
        const bool timed = v.lc_at >= 0.0 && t >= v.lc_at;
        const bool at_point = v.lc_trigger_s >= 0.0 && v.s >= v.lc_trigger_s;
        if ((blocked || timed || at_point) && (timed || target_lane_clear(w, v, v.lc_target))) {
          start_lc(w, v, v.lc_target);
          v.lc_target = -1;
        }
      }
      acc[i] = a;
    }
    for (size_t i = 0; i < w.veh.size(); ++i) {
      Veh& v = w.veh[i];
      if (!v.alive || v.parked) continue;
      v.a = acc[i];
      v.v = dm::max(0.0, v.v + v.a * kDt);
      v.s += v.v * kDt;
      if (v.lc_active) {
        v.lc_t += kDt;
        const double tau = dm::min(1.0, v.lc_t / v.lc_dur);
        v.d = v.lc_d0 * 0.5 * (1.0 + dm::cos(dm::kPi * tau));
        if (tau >= 1.0) { v.lc_active = false; v.d = 0.0; }
      }
      const Lane* l = w.map.lane(v.lane);
      if (v.s > l->length) {
        if (!l->successors.empty()) {
          v.s -= l->length;
          v.lane = l->successors.front();
        } else if (!v.ego) {
          v.alive = false;
        }
      }
    }
    for (auto& p : w.peds) {
      if (t >= p.start_t) { p.x += p.vx * kDt; p.y += p.vy * kDt; }
    }
    if (step % kLogEvery == 0) {
      for (auto& v : w.veh) log_state(w, v);
      for (auto& p : w.peds) {
        const bool active = t >= p.start_t;
        p.log.push_back({p.x, p.y, dm::atan2(p.vy, p.vx), active ? p.vx : 0.0, active ? p.vy : 0.0, true});
      }
    }
  }
}

Veh make_vehicle(Rng& rng, int32_t id, int32_t lane, double s, double v, double v0) {
  Veh x;
  x.id = id;
  x.lane = lane;
  x.s = s;
  x.v = v;
  x.length = rng.uniform(4.2, 5.2);
  x.width = rng.uniform(1.8, 2.05);
  x.idm.v0 = v0;
  x.idm.T = rng.uniform(1.1, 1.8);
  x.idm.s0 = rng.uniform(1.5, 2.5);
  x.idm.a = rng.uniform(1.2, 2.0);
  x.idm.b = rng.uniform(1.8, 2.6);
  return x;
}

Veh make_ego(Rng& rng, int32_t lane, double s, double v, double v0) {
  Veh e = make_vehicle(rng, -1, lane, s, v, v0);
  e.ego = true;
  e.length = 4.8;
  e.width = 2.0;
  e.idm.T = 1.4;
  e.idm.s0 = 2.5;
  e.idm.a = 1.5;
  e.idm.b = 2.5;
  e.yields_to_peds = true;
  return e;
}

// Scatter background vehicles in the given lanes, avoiding overlaps.
void scatter(World& w, Rng& rng, const std::vector<int32_t>& lanes, int count, double s_lo, double s_hi,
             double v_lo, double v_hi, int32_t& next_id) {
  int placed = 0, attempts = 0;
  while (placed < count && attempts < count * 40) {
    ++attempts;
    const int32_t lane = lanes[static_cast<size_t>(rng.uniform_int(0, static_cast<int32_t>(lanes.size()) - 1))];
    const double s = rng.uniform(s_lo, s_hi);
    bool ok = s > 0.0 && s < lane_len(w, lane) - 10.0;
    for (const Veh& o : w.veh) {
      if (!ok) break;
      double ox, oy, oh;
      w.map.eval(o.lane, o.s, o.d, ox, oy, oh);
      const Frenet f = w.map.project(lane, ox, oy);
      if (dm::abs(f.d) < 2.5 && dm::abs(f.s - s) < 14.0) ok = false;
    }
    if (!ok) continue;
    const double v0 = rng.uniform(v_lo, v_hi);
    w.veh.push_back(make_vehicle(rng, next_id++, lane, s, v0 * rng.uniform(0.85, 1.0), v0));
    ++placed;
  }
}

void multi_lane_straight(World& w, int n_lanes, double length, double limit) {
  for (int i = 0; i < n_lanes; ++i) {
    LaneSpec l = straight_lane(i, 3.6 * static_cast<double>(i), 0.0, length, limit);
    l.left = i + 1 < n_lanes ? i + 1 : -1;
    l.right = i > 0 ? i - 1 : -1;
    w.specs.push_back(l);
  }
  build_map(w);
}

void gen_follow_lead(World& w, Rng& rng, bool brake) {
  const double limit = rng.uniform(13.0, 20.0);
  multi_lane_straight(w, 3, 600.0, limit);
  const double v = rng.uniform(8.0, limit * 0.9);
  w.veh.push_back(make_ego(rng, 1, 40.0, v, limit * 0.95));
  int32_t id = 1;
  const double lead_gap = rng.uniform(18.0, 40.0);
  // Every draw is its own statement: argument evaluation order is
  // unspecified and differs between compilers/targets.
  const double lead_v = v * rng.uniform(0.85, 1.05);
  const double lead_v0 = v * rng.uniform(0.9, 1.1);
  Veh lead = make_vehicle(rng, id++, 1, 40.0 + lead_gap, lead_v, lead_v0);
  if (brake) {
    lead.brake_at = rng.uniform(3.0, 8.0);
    lead.brake_decel = rng.uniform(3.0, 7.0);
    lead.brake_to = rng.uniform(0.0, 4.0);
    lead.resume_at = lead.brake_at + rng.uniform(3.0, 5.0);
  }
  w.veh.push_back(lead);
  scatter(w, rng, {0, 2}, rng.uniform_int(3, 9), 0.0, 260.0, 8.0, limit, id);
  scatter(w, rng, {1}, rng.uniform_int(0, 2), 140.0, 260.0, 8.0, limit, id);
}

void gen_cut_in(World& w, Rng& rng) {
  const double limit = rng.uniform(13.0, 20.0);
  multi_lane_straight(w, 3, 600.0, limit);
  const double v = rng.uniform(8.0, limit * 0.9);
  w.veh.push_back(make_ego(rng, 1, 40.0, v, limit * 0.95));
  int32_t id = 1;
  const int32_t from = rng.uniform(0.0, 1.0) < 0.5 ? 0 : 2;
  const double c_s = 40.0 + rng.uniform(4.0, 16.0);
  const double c_v = v * rng.uniform(0.8, 1.0);
  const double c_v0 = v * rng.uniform(0.8, 1.05);
  Veh c = make_vehicle(rng, id++, from, c_s, c_v, c_v0);
  c.lc_at = rng.uniform(1.5, 6.0);
  c.lc_target = 1;
  c.lc_dur = rng.uniform(1.8, 3.2);
  w.veh.push_back(c);
  scatter(w, rng, {0, 2}, rng.uniform_int(2, 7), 0.0, 260.0, 8.0, limit, id);
  scatter(w, rng, {1}, 1, 90.0, 220.0, 8.0, limit, id);
}

void gen_stationary(World& w, Rng& rng) {
  const double limit = rng.uniform(11.0, 16.0);
  multi_lane_straight(w, 2, 500.0, limit);
  const double v = rng.uniform(7.0, limit * 0.9);
  Veh e = make_ego(rng, 0, 30.0, v, limit * 0.95);
  e.lc_target = 1;
  e.lc_when_blocked = rng.uniform(25.0, 45.0);
  w.veh.push_back(e);
  int32_t id = 1;
  Veh parked = make_vehicle(rng, id++, 0, 30.0 + rng.uniform(55.0, 110.0), 0.0, 0.0);
  parked.parked = true;
  parked.d = rng.uniform(-0.4, 0.4);
  w.veh.push_back(parked);
  scatter(w, rng, {1}, rng.uniform_int(1, 4), 0.0, 250.0, 7.0, limit, id);
}

void gen_stop_and_go(World& w, Rng& rng) {
  const double limit = rng.uniform(11.0, 15.0);
  multi_lane_straight(w, 2, 500.0, limit);
  const double v = rng.uniform(4.0, 9.0);
  w.veh.push_back(make_ego(rng, 0, 30.0, v, limit * 0.95));
  int32_t id = 1;
  const int n = rng.uniform_int(3, 7);
  double s = 30.0;
  for (int i = 0; i < n; ++i) {
    s += rng.uniform(12.0, 20.0);
    Veh q = make_vehicle(rng, id++, 0, s, v, limit * 0.9);
    if (i == n - 1) {
      q.osc_period = rng.uniform(6.0, 10.0);
      q.osc_amp = rng.uniform(3.0, 5.0);
      q.osc_base = rng.uniform(4.0, 7.0);
    }
    w.veh.push_back(q);
  }
  scatter(w, rng, {1}, rng.uniform_int(2, 6), 0.0, 200.0, 4.0, 10.0, id);
}

void gen_curved(World& w, Rng& rng) {
  const double r = rng.uniform(60.0, 160.0);
  const double limit = dm::min(16.0, dm::sqrt(2.5 * r));  // ~2.5 m/s^2 lateral
  const double sweep = 320.0 / r;
  const double a0 = -dm::kHalfPi;
  LaneSpec inner = arc_lane(0, 0.0, 0.0, r, a0, a0 + sweep, limit);
  LaneSpec outer = arc_lane(1, 0.0, 0.0, r + 3.6, a0, a0 + sweep, limit);
  // Counter-clockwise travel: the inner lane is on the left.
  inner.right = 1;
  outer.left = 0;
  w.specs = {inner, outer};
  build_map(w);
  const int32_t ego_lane = rng.uniform(0.0, 1.0) < 0.5 ? 0 : 1;
  const double v = rng.uniform(6.0, limit * 0.9);
  w.veh.push_back(make_ego(rng, ego_lane, 20.0, v, limit * 0.95));
  int32_t id = 1;
  scatter(w, rng, {0, 1}, rng.uniform_int(2, 6), 0.0, 180.0, 6.0, limit, id);
}

void gen_merge(World& w, Rng& rng) {
  const double limit = rng.uniform(13.0, 20.0);
  const double aux_len = rng.uniform(140.0, 220.0);
  LaneSpec left = straight_lane(1, 3.6, 0.0, 600.0, limit);
  LaneSpec main = straight_lane(0, 0.0, 0.0, 600.0, limit);
  LaneSpec aux = straight_lane(2, -3.6, 0.0, aux_len, limit);
  main.left = 1; main.right = 2;
  left.right = 0;
  aux.left = 0;
  w.specs = {main, left, aux};
  build_map(w);
  const double v = rng.uniform(8.0, limit * 0.9);
  w.veh.push_back(make_ego(rng, 0, 40.0, v, limit * 0.95));
  int32_t id = 1;
  const int n = rng.uniform_int(1, 3);
  for (int i = 0; i < n; ++i) {
    const double m_s = 40.0 + rng.uniform(-10.0, 40.0) + 18.0 * i;
    const double m_v = v * rng.uniform(0.7, 1.0);
    Veh m = make_vehicle(rng, id++, 2, m_s, m_v, v);
    m.lc_target = 0;
    m.lc_trigger_s = aux_len - rng.uniform(50.0, 90.0);
    m.lc_dur = rng.uniform(2.0, 3.5);
    w.veh.push_back(m);
  }
  scatter(w, rng, {1}, rng.uniform_int(1, 4), 0.0, 250.0, 8.0, limit, id);
  scatter(w, rng, {0}, 1, 120.0, 250.0, 8.0, limit, id);
}

void gen_pedestrian(World& w, Rng& rng) {
  const double limit = rng.uniform(8.0, 13.0);
  multi_lane_straight(w, 2, 400.0, limit);
  const double v = rng.uniform(6.0, limit * 0.9);
  w.veh.push_back(make_ego(rng, 0, 30.0, v, limit * 0.95));
  int32_t id = 1;
  const double px = 30.0 + rng.uniform(35.0, 70.0);
  const bool from_right = rng.uniform(0.0, 1.0) < 0.5;
  const double speed = rng.uniform(1.1, 1.7);
  Ped p;
  p.id = 100;
  p.x = px;
  p.y = from_right ? -3.2 : 3.6 + 3.2;
  p.vx = 0.0;
  p.vy = from_right ? speed : -speed;
  p.start_t = rng.uniform(0.5, 4.0);
  w.peds.push_back(p);
  scatter(w, rng, {1}, rng.uniform_int(0, 3), 0.0, 200.0, 5.0, limit, id);
}

void gen_dense(World& w, Rng& rng) {
  const double limit = rng.uniform(15.0, 25.0);
  const int lanes = rng.uniform_int(3, 4);
  multi_lane_straight(w, lanes, 700.0, limit);
  const int32_t ego_lane = rng.uniform_int(1, lanes - 2);
  const double v = rng.uniform(10.0, limit * 0.85);
  w.veh.push_back(make_ego(rng, ego_lane, 60.0, v, limit * 0.95));
  int32_t id = 1;
  std::vector<int32_t> all;
  for (int i = 0; i < lanes; ++i) all.push_back(i);
  scatter(w, rng, all, rng.uniform_int(15, 30), 0.0, 380.0, 10.0, limit, id);
  // A few scripted lane changes among background traffic.
  for (size_t i = 1; i < w.veh.size(); ++i) {
    Veh& o = w.veh[i];
    if (rng.uniform(0.0, 1.0) < 0.25) {
      const Lane* l = w.map.lane(o.lane);
      const int32_t tgt = rng.uniform(0.0, 1.0) < 0.5 ? l->left : l->right;
      if (tgt >= 0) {
        o.lc_target = tgt;
        o.lc_at = rng.uniform(1.0, 12.0);
        o.lc_dur = rng.uniform(2.5, 4.0);
      }
    }
  }
}

void gen_speed_drop(World& w, Rng& rng) {
  const double hi = rng.uniform(16.0, 22.0), lo = rng.uniform(8.0, 12.0);
  const double split = rng.uniform(90.0, 160.0);
  for (int i = 0; i < 2; ++i) {
    const double y = 3.6 * i;
    LaneSpec a = straight_lane(i, y, 0.0, split, hi);
    LaneSpec b = straight_lane(2 + i, y, split, 600.0, lo);
    a.succ = {2 + i};
    a.left = i == 0 ? 1 : -1; a.right = i == 1 ? 0 : -1;
    b.left = i == 0 ? 3 : -1; b.right = i == 1 ? 2 : -1;
    w.specs.push_back(a);
    w.specs.push_back(b);
  }
  build_map(w);
  const double v = rng.uniform(12.0, hi * 0.95);
  Veh e = make_ego(rng, 0, 20.0, v, hi * 0.95);
  w.veh.push_back(e);
  int32_t id = 1;
  scatter(w, rng, {1}, rng.uniform_int(1, 4), 0.0, split - 15.0, 10.0, hi, id);
  scatter(w, rng, {2, 3}, rng.uniform_int(1, 4), 10.0, 200.0, 7.0, lo, id);
}

// The expert never targets more than the limit of its starting lane.
void apply_limits(World& w) {
  for (auto& v : w.veh)
    if (v.ego) v.idm.v0 = dm::min(v.idm.v0, w.map.lane(v.lane)->speed_limit * 0.97);
}

}  // namespace

// A signalised junction: an approach lane, a signalled junction lane that
// is red for the first 4-9 s, and an exit lane. The expert and the other
// traffic stop at the line and go on green.
void gen_signal_stop(World& w, Rng& rng) {
  const double limit = rng.uniform(11.0, 15.0);
  const double approach = rng.uniform(80.0, 140.0);
  LaneSpec a = straight_lane(0, 0.0, 0.0, approach, limit);
  LaneSpec j = straight_lane(1, 0.0, approach, approach + 30.0, limit);
  LaneSpec x = straight_lane(2, 0.0, approach + 30.0, approach + 400.0, limit);
  a.succ = {1};
  j.succ = {2};
  w.specs = {a, j, x};
  build_map(w);
  const double t_green = rng.uniform(4.0, 9.0);
  w.signals.push_back({1, t_green});
  const double v = rng.uniform(7.0, limit * 0.9);
  w.veh.push_back(make_ego(rng, 0, 10.0, v, limit * 0.95));
  int32_t id = 1;
  scatter(w, rng, {0}, rng.uniform_int(0, 2), 30.0, approach - 20.0, 5.0, limit, id);
  scatter(w, rng, {2}, rng.uniform_int(1, 3), 20.0, 150.0, 8.0, limit, id);
}

const std::vector<std::string>& extra_categories() {
  static const std::vector<std::string> c = {"signal_stop"};
  return c;
}

const std::vector<std::string>& categories() {
  static const std::vector<std::string> c = {"follow_lead",  "lead_brake", "cut_in",        "stationary_obstacle",
                                             "stop_and_go",  "curved_road", "merge",        "pedestrian_crossing",
                                             "dense_traffic", "speed_limit_drop"};
  return c;
}

std::vector<uint8_t> generate(const std::string& category, uint64_t seed, std::string* id_out) {
  World w;
  uint64_t cat_hash = 1469598103934665603ULL;  // FNV-1a of the category name
  for (char ch : category) { cat_hash ^= static_cast<uint8_t>(ch); cat_hash *= 1099511628211ULL; }
  Rng rng(mix_seed(seed, cat_hash));

  if (category == "follow_lead") gen_follow_lead(w, rng, false);
  else if (category == "lead_brake") gen_follow_lead(w, rng, true);
  else if (category == "cut_in") gen_cut_in(w, rng);
  else if (category == "stationary_obstacle") gen_stationary(w, rng);
  else if (category == "stop_and_go") gen_stop_and_go(w, rng);
  else if (category == "curved_road") gen_curved(w, rng);
  else if (category == "merge") gen_merge(w, rng);
  else if (category == "pedestrian_crossing") gen_pedestrian(w, rng);
  else if (category == "dense_traffic") gen_dense(w, rng);
  else if (category == "speed_limit_drop") gen_speed_drop(w, rng);
  else if (category == "signal_stop") gen_signal_stop(w, rng);
  else throw std::runtime_error("unknown category " + category);

  apply_limits(w);
  if (category == "speed_limit_drop") {
    // The expert anticipates the lower limit: it starts a gentle brake so it
    // reaches the new limit ~40 m before the change and then holds it.
    Veh& e = w.veh[0];
    const double split = w.map.lane(0)->length;
    e.brake_at = dm::max(0.0, (split - 40.0 - e.s) / dm::max(1.0, e.v));
    e.brake_decel = 1.5;
    e.brake_to = w.map.lane(2)->speed_limit * 0.95;
    e.resume_at = -1.0;
  }
  simulate(w);

  char idbuf[96];
  std::snprintf(idbuf, sizeof idbuf, "syn-%s-%06llu", category.c_str(), static_cast<unsigned long long>(seed));
  if (id_out) *id_out = idbuf;

  // Nested builder calls each get their own statement: they append to the
  // buffer as they run, and argument evaluation order is unspecified (GCC
  // on x86-64 goes right to left), which would change the byte layout.
  flatbuffers::FlatBufferBuilder fbb(64 * 1024);
  std::vector<flatbuffers::Offset<fb::Lane>> lanes;
  for (const LaneSpec& s : w.specs) {
    std::vector<fb::Vec2> pts;
    for (auto& p : s.pts) pts.emplace_back(p.x, p.y);
    const auto centerline = fbb.CreateVectorOfStructs(pts);
    const auto succ = fbb.CreateVector(s.succ);
    lanes.push_back(fb::CreateLane(fbb, s.id, centerline, s.width, s.limit, s.left, s.right, succ));
  }
  const auto lanes_vec = fbb.CreateVector(lanes);
  auto map = fb::CreateMap(fbb, lanes_vec);
  const Veh& ego = w.veh[0];
  std::vector<fb::EgoState> elog;
  for (auto& e : ego.elog) elog.emplace_back(e.x, e.y, e.heading, e.v, e.a, e.steer);
  std::vector<flatbuffers::Offset<fb::Agent>> agents;
  for (size_t i = 1; i < w.veh.size(); ++i) {
    const Veh& v = w.veh[i];
    std::vector<fb::AgentState> st;
    for (auto& s : v.log) st.emplace_back(s.x, s.y, s.heading, s.vx, s.vy, s.valid);
    const auto states = fbb.CreateVectorOfStructs(st);
    agents.push_back(fb::CreateAgent(fbb, v.id, v.parked ? fb::AgentType_Static : fb::AgentType_Vehicle, v.length,
                                     v.width, states, !v.parked));
  }
  for (const Ped& p : w.peds) {
    std::vector<fb::AgentState> st;
    for (auto& s : p.log) st.emplace_back(s.x, s.y, s.heading, s.vx, s.vy, s.valid);
    const auto states = fbb.CreateVectorOfStructs(st);
    agents.push_back(fb::CreateAgent(fbb, p.id, fb::AgentType_Pedestrian, 0.6, 0.6, states, false));
  }
  const auto id_s = fbb.CreateString(idbuf);
  const auto cat_s = fbb.CreateString(category);
  const auto src_s = fbb.CreateString("synthetic");
  const auto elog_v = fbb.CreateVectorOfStructs(elog);
  const auto route_v = fbb.CreateVector(ego.route);
  const auto agents_v = fbb.CreateVector(agents);
  // Signals only for categories that have them, so other packs keep their bytes.
  flatbuffers::Offset<flatbuffers::Vector<flatbuffers::Offset<fb::Signal>>> signals_v = 0;
  if (!w.signals.empty()) {
    std::vector<flatbuffers::Offset<fb::Signal>> sigs;
    const size_t n = w.veh[0].elog.size();
    for (const auto& [lane, t_green] : w.signals) {
      std::vector<uint8_t> st(n);
      for (size_t i = 0; i < n; ++i) st[i] = static_cast<double>(i) * 0.1 < t_green ? fb::SignalState_Red : fb::SignalState_Green;
      const auto states = fbb.CreateVector(st);
      sigs.push_back(fb::CreateSignal(fbb, lane, states));
    }
    signals_v = fbb.CreateVector(sigs);
  }
  auto sc = fb::CreateScenario(fbb, id_s, cat_s, src_s, seed, kLogDtUs, static_cast<int64_t>(w.duration * 1e6), map,
                               4.8, 2.0, 2.9, elog_v, route_v, agents_v, signals_v);
  fb::FinishScenarioBuffer(fbb, sc);
  return {fbb.GetBufferPointer(), fbb.GetBufferPointer() + fbb.GetSize()};
}

}  // namespace crucible::synth
