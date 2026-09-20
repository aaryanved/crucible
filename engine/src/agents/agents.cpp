#include "crucible/agents.hpp"

#include "crucible/dmath.hpp"

namespace crucible {

namespace dm = dmath;

namespace {
constexpr double kDt = static_cast<double>(kTickUs) * 1e-6;
constexpr double kBSafe = 4.0;  // MOBIL safety limit on imposed braking
}  // namespace

double idm_accel(const IdmParams& p, double v, double gap, double dv, bool has_leader) {
  const double r = v / p.v0;
  const double r2 = r * r;
  double acc = p.a * (1.0 - r2 * r2);
  if (has_leader) {
    if (gap <= 0.1) return -9.0;
    const double s_star = p.s0 + dm::max(0.0, v * p.T + v * dv / (2.0 * dm::sqrt(p.a * p.b)));
    const double q = s_star / gap;
    acc -= p.a * q * q;
  }
  return dm::clamp(acc, -9.0, p.a);
}

AgentSim::AgentSim(const Scenario& sc, const AgentSimConfig& cfg, Arena& arena) : sc_(sc), cfg_(cfg) {
  n_ = static_cast<int32_t>(sc.agents.size());
  n_lanes_ = static_cast<int32_t>(sc.map.lanes().size());
  a_ = arena.alloc_array<AgentRuntime>(static_cast<size_t>(n_ > 0 ? n_ : 1));
  next_ = arena.alloc_array<AgentState>(static_cast<size_t>(n_ > 0 ? n_ : 1));
  occ_ = arena.alloc_array<Occ>(static_cast<size_t>(n_lanes_) * static_cast<size_t>(n_ + 1));
  occ_n_ = arena.alloc_array<int32_t>(static_cast<size_t>(n_lanes_));
  lane_used_ = arena.alloc_array<uint8_t>(static_cast<size_t>(n_lanes_));
  proj_hint_ = arena.alloc_array<int32_t>(static_cast<size_t>(n_lanes_) * static_cast<size_t>(n_ + 1));
  for (size_t i = 0; i < static_cast<size_t>(n_lanes_) * static_cast<size_t>(n_ + 1); ++i) proj_hint_[i] = -1;

  for (int32_t i = 0; i < n_; ++i) {
    const AgentTrack& t = sc.agents[static_cast<size_t>(i)];
    AgentRuntime& ag = a_[i];
    ag.id = t.id;
    ag.type = t.type;
    ag.length = t.length;
    ag.width = t.width;
    ag.track = &t;

    double vmax = 0.0;
    for (const auto& s : t.states)
      if (s.valid) vmax = dm::max(vmax, dm::sqrt(s.vx * s.vx + s.vy * s.vy));
    ag.can_react = cfg.reactive && t.reactive && t.type == AgentType::Vehicle && vmax > 0.3;
    ag.yields = cfg.reactive && t.type != AgentType::Vehicle;

    // Seeded parameter jitter, independent of agent order.
    Rng rng(mix_seed(mix_seed(sc.seed, cfg.seed), static_cast<uint64_t>(t.id) + 1));
    auto jit = [&](double base) { return base * dm::clamp(1.0 + cfg.jitter * rng.normal(), 0.6, 1.4); };
    ag.idm.v0 = dm::max(1.0, jit(vmax * 1.02));
    ag.idm.T = jit(1.4);
    ag.idm.s0 = jit(2.0);
    ag.idm.a = jit(1.6);
    ag.idm.b = jit(2.2);
    ag.politeness = dm::clamp(jit(0.3), 0.0, 1.0);
    ag.lc_threshold = jit(0.2);

    if (ag.can_react) {
      const size_t m = t.states.size();
      int32_t* intent = arena.alloc_array<int32_t>(m > 0 ? m : 1);
      for (size_t k = 0; k < m; ++k) {
        const AgentState& s = t.states[k];
        intent[k] = s.valid ? sc.map.nearest(s.x, s.y, s.heading, true).lane : -1;
      }
      ag.intent = intent;
      ag.num_intent = static_cast<int32_t>(m);
    }
  }
}

void AgentSim::replay_state(const AgentTrack& t, int64_t time_us, AgentState& out) const {
  const int64_t m = static_cast<int64_t>(t.states.size());
  if (m == 0) { out.valid = false; return; }
  const int64_t i = time_us / sc_.log_dt_us;
  if (i >= m - 1) { out = t.states[static_cast<size_t>(m - 1)]; return; }
  const AgentState& p0 = t.states[static_cast<size_t>(i)];
  const AgentState& p1 = t.states[static_cast<size_t>(i + 1)];
  if (!p0.valid || !p1.valid) { out = p0.valid && time_us == i * sc_.log_dt_us ? p0 : AgentState{}; return; }
  const double f = static_cast<double>(time_us - i * sc_.log_dt_us) / static_cast<double>(sc_.log_dt_us);
  out.x = p0.x + (p1.x - p0.x) * f;
  out.y = p0.y + (p1.y - p0.y) * f;
  out.heading = dm::wrap_angle(p0.heading + dm::wrap_angle(p1.heading - p0.heading) * f);
  out.vx = p0.vx + (p1.vx - p0.vx) * f;
  out.vy = p0.vy + (p1.vy - p0.vy) * f;
  out.valid = true;
}

void AgentSim::logged_speed(const AgentTrack& t, int64_t time_us, double& v, double& a) const {
  const int64_t m = static_cast<int64_t>(t.states.size());
  int64_t i = time_us / sc_.log_dt_us;
  if (i > m - 2) i = m - 2;
  // Hold the last valid sample once the agent has left the logged scene.
  while (i > 0 && !t.states[static_cast<size_t>(i + 1)].valid) --i;
  const AgentState& p0 = t.states[static_cast<size_t>(i)];
  const AgentState& p1 = t.states[static_cast<size_t>(i + 1)];
  const double v0 = dm::sqrt(p0.vx * p0.vx + p0.vy * p0.vy);
  const double v1 = p1.valid ? dm::sqrt(p1.vx * p1.vx + p1.vy * p1.vy) : v0;
  const double f = dm::clamp(static_cast<double>(time_us - i * sc_.log_dt_us) / static_cast<double>(sc_.log_dt_us), 0.0, 1.0);
  v = v0 + (v1 - v0) * f;
  a = (v1 - v0) / (static_cast<double>(sc_.log_dt_us) * 1e-6);
}

void AgentSim::start_reactive(AgentRuntime& ag) {
  const Frenet f = sc_.map.nearest(ag.st.x, ag.st.y, ag.st.heading, true);
  ag.lane = f.lane;
  ag.s = f.s;
  ag.d = f.d;
  ag.hint = f.seg;
  ag.v = dm::sqrt(ag.st.vx * ag.st.vx + ag.st.vy * ag.st.vy);
  ag.lc_active = dm::abs(f.d) > 0.3;
  ag.lc_d0 = f.d;
  ag.lc_elapsed = 0.0;
  ag.simulated = f.lane >= 0;
}

void AgentSim::init_states() {
  for (int32_t i = 0; i < n_; ++i) {
    AgentRuntime& ag = a_[i];
    replay_state(*ag.track, 0, ag.st);
    if (ag.can_react && ag.st.valid) start_reactive(ag);
  }
}

void AgentSim::add_occ(int32_t li, double s, double v, double length, int32_t who) {
  Occ& o = occ_[static_cast<size_t>(li) * static_cast<size_t>(n_ + 1) + static_cast<size_t>(occ_n_[li]++)];
  o.s = s;
  o.v = v;
  o.length = length;
  o.who = who;
}

void AgentSim::build_occupancy(const Box& ego, double ego_v) {
  for (int32_t li = 0; li < n_lanes_; ++li) { occ_n_[li] = 0; lane_used_[li] = 0; }
  const auto& lanes = sc_.map.lanes();
  // Occupancy is only consumed by simulated agents' leader and follower
  // searches, which look at their own lane and its neighbours.
  for (int32_t i = 0; i < n_; ++i) {
    const AgentRuntime& ag = a_[i];
    if (!ag.simulated) continue;
    const int32_t li = sc_.map.lane_index(ag.lane);
    if (li < 0) continue;
    lane_used_[li] = 1;
    const Lane& l = lanes[static_cast<size_t>(li)];
    const int32_t nl = sc_.map.lane_index(l.left), nr = sc_.map.lane_index(l.right);
    if (nl >= 0) lane_used_[nl] = 1;
    if (nr >= 0) lane_used_[nr] = 1;
  }
  // Ego and replayed agents: occupancy from projection onto each lane.
  for (int32_t who = -1; who < n_; ++who) {
    double x, y, len, w, v;
    if (who < 0) {
      x = ego.cx; y = ego.cy; len = ego.length; w = ego.width; v = ego_v;
    } else {
      const AgentRuntime& ag = a_[who];
      if (!ag.st.valid || ag.simulated) continue;
      x = ag.st.x; y = ag.st.y; len = ag.length; w = ag.width;
      v = dm::sqrt(ag.st.vx * ag.st.vx + ag.st.vy * ag.st.vy);
    }
    // Only lanes registered in this grid cell can be within reach.
    int32_t cand[64];
    const int32_t nc = sc_.map.candidates(x, y, cand, 64);
    for (int32_t ci = 0; ci < nc; ++ci) {
      const int32_t li = cand[ci];
      if (!lane_used_[li]) continue;
      const Lane& l = lanes[static_cast<size_t>(li)];
      int32_t& hint = proj_hint_[static_cast<size_t>(who + 1) * static_cast<size_t>(n_lanes_) + static_cast<size_t>(li)];
      const Frenet f = sc_.map.project(l.id, x, y, hint);
      hint = f.seg;
      if (f.s < -len || f.s > l.length + len) continue;
      if (dm::abs(f.d) < l.width * 0.5 + w * 0.5 - 0.2) add_occ(li, f.s, v, len, who);
    }
  }
  // Simulated agents occupy their lane, plus the neighbour they straddle.
  for (int32_t i = 0; i < n_; ++i) {
    const AgentRuntime& ag = a_[i];
    if (!ag.simulated || !ag.st.valid) continue;
    const int32_t li = sc_.map.lane_index(ag.lane);
    if (li < 0) continue;
    add_occ(li, ag.s, ag.v, ag.length, i);
    const Lane& l = lanes[static_cast<size_t>(li)];
    if (dm::abs(ag.d) > l.width * 0.5 - ag.width * 0.5 + 0.2) {
      const int32_t nb = ag.d > 0.0 ? l.left : l.right;
      const int32_t ni = sc_.map.lane_index(nb);
      if (ni >= 0) add_occ(ni, ag.s, ag.v, ag.length, i);
    }
  }
}

bool AgentSim::leader_in(int32_t li, double s, int32_t self, double& gap, double& lead_v, double self_len) const {
  bool found = false;
  double best = 1e300;
  const Occ* o = occ_ + static_cast<size_t>(li) * static_cast<size_t>(n_ + 1);
  for (int32_t k = 0; k < occ_n_[li]; ++k) {
    if (o[k].who == self) continue;
    const double ds = o[k].s - s;
    if (ds <= 0.0) continue;
    // Tie-break equal distances by id so the choice is order independent.
    if (ds < best || (ds == best && found && o[k].who < self)) {
      best = ds;
      gap = ds - 0.5 * (o[k].length + self_len);
      lead_v = o[k].v;
      found = true;
    }
  }
  return found;
}

bool AgentSim::follower_in(int32_t li, double s, int32_t self, double& gap, double& fol_v, int32_t& fol_who,
                           double self_len) const {
  bool found = false;
  double best = 1e300;
  const Occ* o = occ_ + static_cast<size_t>(li) * static_cast<size_t>(n_ + 1);
  for (int32_t k = 0; k < occ_n_[li]; ++k) {
    if (o[k].who == self) continue;
    const double ds = s - o[k].s;
    if (ds < 0.0) continue;
    if (ds < best) {
      best = ds;
      gap = ds - 0.5 * (o[k].length + self_len);
      fol_v = o[k].v;
      fol_who = o[k].who;
      found = true;
    }
  }
  return found;
}

void AgentSim::maybe_mobil(AgentRuntime& ag, int64_t k) {
  if (ag.lc_active || ag.lc_cooldown_ticks > 0) return;
  if ((k + ag.id) % cfg_.mobil_period_ticks != 0) return;
  const int32_t li = sc_.map.lane_index(ag.lane);
  if (li < 0) return;
  const int32_t self = static_cast<int32_t>(&ag - a_);
  const Lane& cur = sc_.map.lanes()[static_cast<size_t>(li)];

  double g, lv;
  const bool hl = leader_in(li, ag.s, self, g, lv, ag.length);
  const double a_cur = idm_accel(ag.idm, ag.v, hl ? g : 1e9, hl ? ag.v - lv : 0.0, hl);

  // Old follower gain from our departure.
  double of_gap, of_v;
  int32_t of_who;
  double of_delta = 0.0;
  if (follower_in(li, ag.s, self, of_gap, of_v, of_who, ag.length) && of_who >= 0 && a_[of_who].simulated) {
    const IdmParams& fp = a_[of_who].idm;
    const double before = idm_accel(fp, of_v, of_gap, of_v - ag.v, true);
    double g2, lv2;
    const bool h2 = leader_in(li, ag.s, self, g2, lv2, ag.length);
    const double gap_after = h2 ? g2 + of_gap + ag.length : 1e9;
    const double after = idm_accel(fp, of_v, gap_after, h2 ? of_v - lv2 : 0.0, h2);
    of_delta = after - before;
  }

  int32_t best_lane = -1;
  double best_gain = 0.0;
  const int32_t cand[2] = {cur.left, cur.right};
  for (int32_t c : cand) {
    const int32_t ci = sc_.map.lane_index(c);
    if (ci < 0) continue;
    const Lane& tl = sc_.map.lanes()[static_cast<size_t>(ci)];
    double x, y, h;
    sc_.map.eval(ag.lane, ag.s, ag.d, x, y, h);
    const Frenet tf = sc_.map.project(tl.id, x, y);
    double tg, tv;
    const bool th = leader_in(ci, tf.s, self, tg, tv, ag.length);
    const double a_new = idm_accel(ag.idm, ag.v, th ? tg : 1e9, th ? ag.v - tv : 0.0, th);
    double nf_gap, nf_v;
    int32_t nf_who;
    double nf_delta = 0.0;
    if (follower_in(ci, tf.s, self, nf_gap, nf_v, nf_who, ag.length)) {
      if (nf_gap < 1.0) continue;
      IdmParams fp = nf_who >= 0 ? a_[nf_who].idm : IdmParams{};
      const double after = idm_accel(fp, nf_v, nf_gap, nf_v - ag.v, true);
      if (after < -kBSafe) continue;  // safety criterion
      const double before = th ? idm_accel(fp, nf_v, nf_gap + tg + ag.length, nf_v - tv, true)
                               : idm_accel(fp, nf_v, 1e9, 0.0, false);
      nf_delta = after - before;
    }
    const double gain = a_new - a_cur + ag.politeness * (nf_delta + of_delta);
    if (gain > ag.lc_threshold && gain > best_gain) {
      best_gain = gain;
      best_lane = tl.id;
    }
  }
  if (best_lane >= 0) {
    double x, y, h;
    sc_.map.eval(ag.lane, ag.s, ag.d, x, y, h);
    const Frenet tf = sc_.map.project(best_lane, x, y);
    ag.lane = best_lane;
    ag.s = tf.s;
    ag.d = tf.d;
    ag.hint = tf.seg;
    ag.lc_active = true;
    ag.lc_d0 = tf.d;
    ag.lc_elapsed = 0.0;
  }
}

void AgentSim::pose_from_frenet(AgentRuntime& ag, double lateral_rate) {
  double x, y, h;
  sc_.map.eval(ag.lane, ag.s, ag.d, x, y, h);
  const double slip = ag.v > 0.5 ? dm::atan2(lateral_rate, ag.v) : 0.0;
  const double heading = dm::wrap_angle(h + slip);
  double sh, ch;
  dm::sincos(heading, sh, ch);
  ag.st.x = x;
  ag.st.y = y;
  ag.st.heading = heading;
  ag.st.vx = ag.v * ch;
  ag.st.vy = ag.v * sh;
  ag.st.valid = true;
}

void AgentSim::step(int64_t k, const Box& ego, double ego_v) {
  const int64_t t_next = (k + 1) * kTickUs;
  bool any_simulated = false;
  for (int32_t i = 0; i < n_ && !any_simulated; ++i) any_simulated = a_[i].simulated || a_[i].can_react;
  if (any_simulated) build_occupancy(ego, ego_v);

  for (int32_t i = 0; i < n_; ++i) {
    AgentRuntime& ag = a_[i];
    if (!ag.simulated) {
      AgentState ns;
      replay_state(*ag.track, t_next - ag.lag_us, ns);
      const double edx = ns.x - ego.cx, edy = ns.y - ego.cy;
      if (ag.yields && ns.valid && ag.st.valid && edx * edx + edy * edy < 100.0) {
        // Wait if the next pose enters the ego (with 0.5 m clearance) and the
        // current one does not; an agent already overlapping keeps moving.
        const Box margin{ego.cx, ego.cy, ego.heading, ego.length + 1.0, ego.width + 1.0};
        const Box nb{ns.x, ns.y, ns.heading, ag.length, ag.width};
        const Box cb{ag.st.x, ag.st.y, ag.st.heading, ag.length, ag.width};
        if (boxes_overlap(nb, margin) && !boxes_overlap(cb, margin)) {
          ag.lag_us += kTickUs;
          ns = ag.st;
          ns.vx = ns.vy = 0.0;
        }
      }
      next_[i] = ns;
      continue;
    }
    const int32_t li = sc_.map.lane_index(ag.lane);
    // Longitudinal: IDM against the leader in the current lane, and while
    // changing lanes also against the leader in the lane being left.
    double gap = 1e9, lv = 0.0;
    const bool hl = li >= 0 && leader_in(li, ag.s, i, gap, lv, ag.length);
    // Track the logged speed profile (so scripted events such as a hard
    // brake survive), but never faster than IDM allows given the actual
    // leader: the log is the intent, IDM is the interaction constraint.
    double v_log, a_log;
    logged_speed(*ag.track, t_next, v_log, a_log);
    IdmParams free = ag.idm;
    free.v0 = dm::max(v_log, 1.0) * 1.5;
    const double a_track = dm::clamp(a_log + 1.5 * (v_log - ag.v), -9.0, ag.idm.a);
    double acc = dm::min(a_track, idm_accel(free, ag.v, gap, hl ? ag.v - lv : 0.0, hl));
    if (ag.lc_active && ag.lc_elapsed < 0.5 * cfg_.lc_duration_s && li >= 0) {
      const Lane& l = sc_.map.lanes()[static_cast<size_t>(li)];
      const int32_t from = sc_.map.lane_index(ag.lc_d0 > 0.0 ? l.left : l.right);
      double g2, lv2;
      if (from >= 0 && leader_in(from, ag.s, i, g2, lv2, ag.length))
        acc = dm::min(acc, idm_accel(ag.idm, ag.v, g2, ag.v - lv2, true));
    }
    ag.acc = acc;
    double v = ag.v + acc * kDt;
    if (v < 0.0) v = 0.0;
    ag.s = ag.s + v * kDt;
    ag.v = v;

    // Lateral: smooth cosine blend of the lateral offset towards zero.
    double lat_rate = 0.0;
    if (ag.lc_active) {
      ag.lc_elapsed += kDt;
      const double tau = dm::min(1.0, ag.lc_elapsed / cfg_.lc_duration_s);
      const double nd = ag.lc_d0 * 0.5 * (1.0 + dm::cos(dm::kPi * tau));
      lat_rate = (nd - ag.d) / kDt;
      ag.d = nd;
      if (tau >= 1.0) {
        ag.lc_active = false;
        ag.d = 0.0;
        ag.lc_cooldown_ticks = 300;
      }
    }
    if (ag.lc_cooldown_ticks > 0) --ag.lc_cooldown_ticks;

    // Lane end: continue on the first successor if there is one.
    const Lane* l = sc_.map.lane(ag.lane);
    if (l && ag.s > l->length && !l->successors.empty()) {
      ag.s -= l->length;
      ag.lane = l->successors.front();
      ag.hint = -1;
    }

    // Logged lane-change intent.
    if (!ag.lc_active && ag.num_intent > 0) {
      const int64_t idx = (t_next + static_cast<int64_t>(cfg_.intent_lead_s * 1e6)) / sc_.log_dt_us;
      const int32_t want = ag.intent[idx < ag.num_intent ? idx : ag.num_intent - 1];
      const Lane* cl = sc_.map.lane(ag.lane);
      if (want >= 0 && cl && want != ag.lane && (want == cl->left || want == cl->right)) {
        double x, y, h;
        sc_.map.eval(ag.lane, ag.s, ag.d, x, y, h);
        const Frenet tf = sc_.map.project(want, x, y);
        ag.lane = want;
        ag.s = tf.s;
        ag.d = tf.d;
        ag.lc_active = true;
        ag.lc_d0 = tf.d;
        ag.lc_elapsed = 0.0;
      }
    }
    maybe_mobil(ag, k);
    // Pose is computed into a staging copy; the committed state becomes
    // visible to other agents only on the next tick.
    AgentRuntime tmp = ag;
    pose_from_frenet(tmp, lat_rate);
    next_[i] = tmp.st;
  }
  for (int32_t i = 0; i < n_; ++i) {
    AgentRuntime& ag = a_[i];
    const bool was_valid = ag.st.valid;
    ag.st = next_[i];
    if (!ag.simulated && ag.can_react && ag.st.valid && !was_valid) start_reactive(ag);
  }
}

}  // namespace crucible
