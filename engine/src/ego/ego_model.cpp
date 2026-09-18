#include "crucible/ego_model.hpp"

#include "crucible/dmath.hpp"
#include "crucible/lane_map.hpp"

namespace crucible {

namespace dm = dmath;

void BicycleModel::step(EgoState& s, const EgoCommand& cmd, double dt) const {
  // Actuator dynamics: rate-limit acceleration (jerk) and steering.
  const double a_target = dm::clamp(cmd.a, lim_.a_min, lim_.a_max);
  const double da = dm::clamp(a_target - s.a, -lim_.jerk_max * dt, lim_.jerk_max * dt);
  s.a = s.a + da;
  const double st_target = dm::clamp(cmd.steer, -lim_.steer_max, lim_.steer_max);
  const double dst = dm::clamp(st_target - s.steer, -lim_.steer_rate_max * dt, lim_.steer_rate_max * dt);
  s.steer = s.steer + dst;

  double sh, ch;
  dm::sincos(s.heading, sh, ch);
  const double v = s.v;
  s.x = s.x + v * ch * dt;
  s.y = s.y + v * sh * dt;
  s.heading = dm::wrap_angle(s.heading + v * dm::tan(s.steer) / wheelbase_ * dt);
  double nv = v + s.a * dt;
  if (nv < 0.0) {  // no reversing: the vehicle stops and holds
    nv = 0.0;
    if (s.a < 0.0) s.a = 0.0;
  }
  s.v = nv;
}

namespace {

// Interpolate the trajectory at `t_us` from its first point. Beyond the
// horizon the last point is held with its heading, zero acceleration.
void sample(const sdk::Trajectory& tr, int64_t t_us, double& v, double& a) {
  const int n = tr.num_points;
  if (n <= 0) { v = 0.0; a = 0.0; return; }
  if (t_us <= 0) { v = tr.points[0].v; a = tr.points[0].a; return; }
  const int64_t i = t_us / sdk::kTrajDtUs;
  if (i >= n - 1) { v = tr.points[n - 1].v; a = 0.0; return; }
  const double f = static_cast<double>(t_us - i * sdk::kTrajDtUs) / static_cast<double>(sdk::kTrajDtUs);
  const auto& p0 = tr.points[i];
  const auto& p1 = tr.points[i + 1];
  v = p0.v + (p1.v - p0.v) * f;
  a = p0.a + (p1.a - p0.a) * f;
}

double pure_pursuit(const EgoState& ego, double tx, double ty, double ld, double wheelbase) {
  double sh, ch;
  dm::sincos(ego.heading, sh, ch);
  const double dx = tx - ego.x, dy = ty - ego.y;
  const double ly = -sh * dx + ch * dy;  // lateral offset in ego frame
  const double d2 = dx * dx + dy * dy;
  const double l2 = d2 > 1e-6 ? d2 : ld * ld;
  const double curvature = 2.0 * ly / l2;
  return dm::atan(curvature * wheelbase);
}

}  // namespace

EgoCommand track_trajectory(const EgoState& ego, const sdk::Trajectory& tr, int64_t age_us, double wheelbase,
                            const TrackerGains& g) {
  EgoCommand cmd;
  if (tr.num_points <= 0) { cmd.a = -3.0; cmd.steer = ego.steer; return cmd; }
  // Feed-forward and speed error both at the current trajectory time, so a
  // new plan that starts from the measured state produces no command step.
  double v_ref, a_ref;
  sample(tr, age_us + static_cast<int64_t>(g.preview_s * 1e6), v_ref, a_ref);
  cmd.a = a_ref + g.kv * (v_ref - ego.v);

  // Closest trajectory point to the ego, then walk forward by the lookahead.
  const int n = tr.num_points;
  int best = 0;
  double best_d = 1e300;
  for (int i = 0; i < n; ++i) {
    const double dx = tr.points[i].x - ego.x, dy = tr.points[i].y - ego.y;
    const double d = dx * dx + dy * dy;
    if (d < best_d) { best_d = d; best = i; }
  }
  const double ld = dm::max(g.ld_min, g.ld_gain * ego.v);
  double acc = 0.0;
  double tx = tr.points[n - 1].x, ty = tr.points[n - 1].y;
  bool found = false;
  for (int i = best; i + 1 < n; ++i) {
    const double dx = tr.points[i + 1].x - tr.points[i].x, dy = tr.points[i + 1].y - tr.points[i].y;
    const double seg = dm::sqrt(dx * dx + dy * dy);
    if (acc + seg >= ld && seg > 1e-9) {
      const double f = (ld - acc) / seg;
      tx = tr.points[i].x + dx * f;
      ty = tr.points[i].y + dy * f;
      found = true;
      break;
    }
    acc += seg;
  }
  if (!found) {  // extend beyond the end along the final heading
    double sh, ch;
    dm::sincos(tr.points[n - 1].heading, sh, ch);
    const double rem = ld - acc;
    tx = tr.points[n - 1].x + ch * rem;
    ty = tr.points[n - 1].y + sh * rem;
  }
  cmd.steer = pure_pursuit(ego, tx, ty, ld, wheelbase);
  return cmd;
}

EgoCommand fallback_command(const EgoState& ego, const LaneMap& map, double wheelbase, double decel) {
  EgoCommand cmd;
  cmd.a = ego.v > 0.05 ? -decel : 0.0;
  const Frenet f = map.nearest(ego.x, ego.y, ego.heading, true);
  if (f.lane < 0) { cmd.steer = 0.0; return cmd; }
  const double ld = dm::max(4.0, 0.6 * ego.v);
  double tx, ty, th;
  map.eval(f.lane, f.s + ld, 0.0, tx, ty, th);
  cmd.steer = pure_pursuit(ego, tx, ty, ld, wheelbase);
  return cmd;
}

Box ego_box(const EgoState& s, double length, double width, double wheelbase) {
  double sh, ch;
  dm::sincos(s.heading, sh, ch);
  // The rear axle sits ~ (length - wheelbase)/2 behind the geometric centre
  // for a symmetric overhang; the box centre is half a wheelbase ahead.
  const double off = wheelbase * 0.5;
  return Box{s.x + ch * off, s.y + sh * off, s.heading, length, width};
}

}  // namespace crucible
