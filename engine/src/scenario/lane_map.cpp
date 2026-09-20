#include "crucible/lane_map.hpp"

#include <algorithm>
#include <stdexcept>

#include "crucible/dmath.hpp"

namespace crucible {

namespace dm = dmath;

void LaneMap::add_lane(Lane lane) {
  if (lane.pts.size() < 2) throw std::runtime_error("lane needs >= 2 points");
  lane.s.assign(lane.pts.size(), 0.0);
  lane.seg_hdg.assign(lane.pts.size() - 1, 0.0);
  for (size_t i = 1; i < lane.pts.size(); ++i) {
    const double dx = lane.pts[i].x - lane.pts[i - 1].x;
    const double dy = lane.pts[i].y - lane.pts[i - 1].y;
    lane.s[i] = lane.s[i - 1] + dm::sqrt(dx * dx + dy * dy);
    lane.seg_hdg[i - 1] = dm::atan2(dy, dx);
  }
  lane.length = lane.s.back();
  lanes_.push_back(std::move(lane));
}

void LaneMap::add_area(Area area) {
  if (area.pts.size() < 3) return;
  area.min_x = area.max_x = area.pts[0].x;
  area.min_y = area.max_y = area.pts[0].y;
  for (const Vec2& p : area.pts) {
    area.min_x = dm::min(area.min_x, p.x); area.max_x = dm::max(area.max_x, p.x);
    area.min_y = dm::min(area.min_y, p.y); area.max_y = dm::max(area.max_y, p.y);
  }
  areas_.push_back(std::move(area));
}

// Even-odd ray cast, in the horizontal direction from (x, y). Only IEEE
// comparisons, one subtraction and one division per crossing candidate, so
// the answer is the same on every platform.
bool LaneMap::point_in_area(const Area& a, double x, double y) const {
  if (x < a.min_x || x > a.max_x || y < a.min_y || y > a.max_y) return false;
  bool in = false;
  const size_t n = a.pts.size();
  for (size_t i = 0, j = n - 1; i < n; j = i++) {
    const Vec2& p = a.pts[i];
    const Vec2& q = a.pts[j];
    if ((p.y > y) == (q.y > y)) continue;
    if (x < (q.x - p.x) * (y - p.y) / (q.y - p.y) + p.x) in = !in;
  }
  return in;
}

void LaneMap::finalize(double cell_size) {
  std::sort(lanes_.begin(), lanes_.end(), [](const Lane& a, const Lane& b) { return a.id < b.id; });
  int32_t max_id = 0;
  for (auto& l : lanes_) max_id = std::max(max_id, l.id);
  id_to_idx_.assign(static_cast<size_t>(max_id) + 1, -1);
  for (size_t i = 0; i < lanes_.size(); ++i) id_to_idx_[static_cast<size_t>(lanes_[i].id)] = static_cast<int32_t>(i);

  cell_ = cell_size;
  bool first = true;
  for (auto& l : lanes_) {
    const double m = l.width;
    for (auto& p : l.pts) {
      if (first) { min_x_ = max_x_ = p.x; min_y_ = max_y_ = p.y; first = false; }
      min_x_ = dm::min(min_x_, p.x - m); max_x_ = dm::max(max_x_, p.x + m);
      min_y_ = dm::min(min_y_, p.y - m); max_y_ = dm::max(max_y_, p.y + m);
    }
  }
  for (const Area& a : areas_) {
    if (first) { min_x_ = a.min_x; max_x_ = a.max_x; min_y_ = a.min_y; max_y_ = a.max_y; first = false; }
    min_x_ = dm::min(min_x_, a.min_x); max_x_ = dm::max(max_x_, a.max_x);
    min_y_ = dm::min(min_y_, a.min_y); max_y_ = dm::max(max_y_, a.max_y);
  }
  nx_ = static_cast<int32_t>((max_x_ - min_x_) / cell_) + 1;
  ny_ = static_cast<int32_t>((max_y_ - min_y_) / cell_) + 1;

  // Two passes to build a CSR list of segments whose corridor bbox touches
  // each cell.
  std::vector<std::vector<SegRef>> tmp(static_cast<size_t>(nx_) * static_cast<size_t>(ny_));
  for (size_t li = 0; li < lanes_.size(); ++li) {
    const Lane& l = lanes_[li];
    const double m = l.width * 0.5 + kCandidateMargin;
    for (size_t i = 0; i + 1 < l.pts.size(); ++i) {
      const double x0 = dm::min(l.pts[i].x, l.pts[i + 1].x) - m;
      const double x1 = dm::max(l.pts[i].x, l.pts[i + 1].x) + m;
      const double y0 = dm::min(l.pts[i].y, l.pts[i + 1].y) - m;
      const double y1 = dm::max(l.pts[i].y, l.pts[i + 1].y) + m;
      const int32_t cx0 = std::max(0, static_cast<int32_t>((x0 - min_x_) / cell_));
      const int32_t cx1 = std::min(nx_ - 1, static_cast<int32_t>((x1 - min_x_) / cell_));
      const int32_t cy0 = std::max(0, static_cast<int32_t>((y0 - min_y_) / cell_));
      const int32_t cy1 = std::min(ny_ - 1, static_cast<int32_t>((y1 - min_y_) / cell_));
      for (int32_t cy = cy0; cy <= cy1; ++cy)
        for (int32_t cx = cx0; cx <= cx1; ++cx)
          tmp[static_cast<size_t>(cy) * static_cast<size_t>(nx_) + static_cast<size_t>(cx)].push_back(
              {static_cast<int32_t>(li), static_cast<int32_t>(i)});
    }
  }
  cell_start_.assign(tmp.size() + 1, 0);
  for (size_t c = 0; c < tmp.size(); ++c) cell_start_[c + 1] = cell_start_[c] + static_cast<uint32_t>(tmp[c].size());
  cell_segs_.clear();
  cell_segs_.reserve(cell_start_.back());
  for (auto& v : tmp) cell_segs_.insert(cell_segs_.end(), v.begin(), v.end());

  std::vector<std::vector<int32_t>> atmp(static_cast<size_t>(nx_) * static_cast<size_t>(ny_));
  for (size_t ai = 0; ai < areas_.size(); ++ai) {
    const Area& a = areas_[ai];
    const int32_t cx0 = std::max(0, static_cast<int32_t>((a.min_x - min_x_) / cell_));
    const int32_t cx1 = std::min(nx_ - 1, static_cast<int32_t>((a.max_x - min_x_) / cell_));
    const int32_t cy0 = std::max(0, static_cast<int32_t>((a.min_y - min_y_) / cell_));
    const int32_t cy1 = std::min(ny_ - 1, static_cast<int32_t>((a.max_y - min_y_) / cell_));
    for (int32_t cy = cy0; cy <= cy1; ++cy)
      for (int32_t cx = cx0; cx <= cx1; ++cx)
        atmp[static_cast<size_t>(cy) * static_cast<size_t>(nx_) + static_cast<size_t>(cx)].push_back(
            static_cast<int32_t>(ai));
  }
  area_start_.assign(atmp.size() + 1, 0);
  for (size_t c = 0; c < atmp.size(); ++c) area_start_[c + 1] = area_start_[c] + static_cast<uint32_t>(atmp[c].size());
  cell_areas_.clear();
  cell_areas_.reserve(area_start_.back());
  for (auto& v : atmp) cell_areas_.insert(cell_areas_.end(), v.begin(), v.end());

  rnx_ = static_cast<int32_t>((max_x_ - min_x_) / rcell_) + 1;
  rny_ = static_cast<int32_t>((max_y_ - min_y_) / rcell_) + 1;
  const size_t rn = static_cast<size_t>(rnx_) * static_cast<size_t>(rny_);
  raster_ = std::make_unique<std::atomic<uint8_t>[]>(rn);
  for (size_t i = 0; i < rn; ++i) raster_[i].store(0, std::memory_order_relaxed);
}

const Lane* LaneMap::lane(int32_t id) const {
  const int32_t i = lane_index(id);
  return i < 0 ? nullptr : &lanes_[static_cast<size_t>(i)];
}

int32_t LaneMap::lane_index(int32_t id) const {
  if (id < 0 || static_cast<size_t>(id) >= id_to_idx_.size()) return -1;
  return id_to_idx_[static_cast<size_t>(id)];
}

Frenet LaneMap::project(int32_t lane_id, double x, double y, int32_t hint) const {
  Frenet f;
  const Lane* l = lane(lane_id);
  if (!l) return f;
  f.lane = lane_id;
  const int32_t nseg = static_cast<int32_t>(l->pts.size()) - 1;
  int32_t lo = 0, hi = nseg - 1;
  if (hint >= 0 && nseg > 16) {  // local search window around the hint
    lo = std::max(0, hint - 8);
    hi = std::min(nseg - 1, hint + 8);
  }
  double best = 1e300;
  for (int32_t i = lo; i <= hi; ++i) {
    const Vec2& a = l->pts[static_cast<size_t>(i)];
    const Vec2& b = l->pts[static_cast<size_t>(i) + 1];
    const double ex = b.x - a.x, ey = b.y - a.y;
    const double len2 = ex * ex + ey * ey;
    double t = ((x - a.x) * ex + (y - a.y) * ey) / len2;
    const double seg_len = l->s[static_cast<size_t>(i) + 1] - l->s[static_cast<size_t>(i)];
    // Extrapolate past the polyline ends, clamp in between.
    if (i != 0) t = dm::max(t, 0.0);
    if (i != nseg - 1) t = dm::min(t, 1.0);
    const double px = a.x + t * ex, py = a.y + t * ey;
    const double dx = x - px, dy = y - py;
    const double dist2 = dx * dx + dy * dy;
    if (dist2 < best) {
      best = dist2;
      f.seg = i;
      f.s = l->s[static_cast<size_t>(i)] + t * seg_len;
      const double cross = ex * (y - a.y) - ey * (x - a.x);
      const double dist = dm::sqrt(dist2);
      f.d = cross >= 0.0 ? dist : -dist;
      f.heading = l->seg_hdg[static_cast<size_t>(i)];
    }
  }
  if (hint >= 0 && nseg > 16 && (f.seg == lo || f.seg == hi) && lo != 0 && hi != nseg - 1) {
    return project(lane_id, x, y, -1);  // hint was stale; fall back to a full scan
  }
  return f;
}

int32_t LaneMap::candidates(double x, double y, int32_t* out, int32_t cap) const {
  if (x < min_x_ || y < min_y_ || x > max_x_ || y > max_y_) return -1;
  const size_t cx = static_cast<size_t>((x - min_x_) / cell_);
  const size_t cy = static_cast<size_t>((y - min_y_) / cell_);
  if (cx >= static_cast<size_t>(nx_) || cy >= static_cast<size_t>(ny_)) return -1;
  const size_t c = cy * static_cast<size_t>(nx_) + cx;
  int32_t n = 0;
  for (uint32_t k = cell_start_[c]; k < cell_start_[c + 1]; ++k) {
    const int32_t li = cell_segs_[k].lane_idx;
    // Consecutive segments usually belong to the same lane: cheap check
    // first, then a full duplicate scan; insertion keeps the output sorted.
    if (n > 0 && out[n - 1] == li) continue;
    int32_t j = n;
    bool dup = false;
    for (int32_t q = 0; q < n; ++q) if (out[q] == li) { dup = true; break; }
    if (dup) continue;
    if (n == cap) break;
    while (j > 0 && out[j - 1] > li) { out[j] = out[j - 1]; --j; }
    out[j] = li;
    ++n;
  }
  return n;
}

Frenet LaneMap::nearest(double x, double y, double heading_hint, bool use_heading) const {
  Frenet best;
  double best_cost = 1e300;
  int32_t cand[64];
  const int32_t nc = candidates(x, y, cand, 64);
  const int32_t count = nc > 0 ? nc : static_cast<int32_t>(lanes_.size());
  for (int32_t ci = 0; ci < count; ++ci) {
    const Lane& l = lanes_[static_cast<size_t>(nc > 0 ? cand[ci] : ci)];  // ascending id order either way
    Frenet f = project(l.id, x, y);
    double cost = dm::abs(f.d);
    if (f.s < 0.0) cost += -f.s;
    if (f.s > l.length) cost += f.s - l.length;
    if (use_heading) cost += 4.0 * dm::abs(dm::wrap_angle(f.heading - heading_hint));
    if (cost < best_cost) { best_cost = cost; best = f; }
  }
  return best;
}

Frenet LaneMap::nearest_on_route(double x, double y, double heading, const std::vector<int32_t>& route) const {
  const Frenet f = nearest(x, y, heading, true);
  if (route.empty() || std::find(route.begin(), route.end(), f.lane) != route.end()) return f;
  Frenet best = f;
  double best_cost = 1e300;
  int32_t cand[64];
  const int32_t nc = candidates(x, y, cand, 64);
  for (int32_t ci = 0; ci < nc; ++ci) {
    const Lane& l = lanes_[static_cast<size_t>(cand[ci])];
    if (std::find(route.begin(), route.end(), l.id) == route.end()) continue;
    const Frenet g = project(l.id, x, y);
    const double dh = dm::abs(dm::wrap_angle(g.heading - heading));
    if (g.s < 0.0 || g.s > l.length || dm::abs(g.d) > l.width * 0.5 || dh > 0.5) continue;
    const double cost = dm::abs(g.d) + 4.0 * dh;
    if (cost < best_cost) { best_cost = cost; best = g; }
  }
  return best;
}

void LaneMap::eval(int32_t lane_id, double s, double d, double& x, double& y, double& heading) const {
  const Lane* l = lane(lane_id);
  if (!l) { x = y = heading = 0.0; return; }
  const size_t n = l->pts.size();
  size_t i;
  if (s <= 0.0) {
    i = 0;
  } else if (s >= l->length) {
    i = n - 2;
  } else {
    i = static_cast<size_t>(std::upper_bound(l->s.begin(), l->s.end(), s) - l->s.begin()) - 1;
    if (i > n - 2) i = n - 2;
  }
  const double h = l->seg_hdg[i];
  double sh, ch;
  dm::sincos(h, sh, ch);
  const double ds = s - l->s[i];
  x = l->pts[i].x + ds * ch - d * sh;
  y = l->pts[i].y + ds * sh + d * ch;
  heading = h;
}

bool LaneMap::in_segment_corridor(const Lane& l, int32_t seg, double x, double y) const {
  const Vec2& a = l.pts[static_cast<size_t>(seg)];
  const Vec2& b = l.pts[static_cast<size_t>(seg) + 1];
  const double ex = b.x - a.x, ey = b.y - a.y;
  const double len2 = ex * ex + ey * ey;
  double t = ((x - a.x) * ex + (y - a.y) * ey) / len2;
  if (t < 0.0 || t > 1.0) {
    // Allow the corridor to continue into the joint between segments, but
    // not past the lane ends.
    const bool end = (t < 0.0 && seg == 0) || (t > 1.0 && seg + 2 == static_cast<int32_t>(l.pts.size()));
    if (end) return false;
    t = dm::clamp(t, 0.0, 1.0);
  }
  const double px = a.x + t * ex - x, py = a.y + t * ey - y;
  const double hw = l.width * 0.5;
  return px * px + py * py <= hw * hw;
}

bool LaneMap::drivable(double x, double y) const {
  if (x < min_x_ || y < min_y_ || x > max_x_ || y > max_y_) return false;
  const int32_t rx = static_cast<int32_t>((x - min_x_) / rcell_);
  const int32_t ry = static_cast<int32_t>((y - min_y_) / rcell_);
  if (rx >= rnx_ || ry >= rny_) return false;
  std::atomic<uint8_t>& cell = raster_[static_cast<size_t>(ry) * static_cast<size_t>(rnx_) + static_cast<size_t>(rx)];
  uint8_t st = cell.load(std::memory_order_relaxed);
  if (st == 0) {
    const double x0 = min_x_ + rx * rcell_, y0 = min_y_ + ry * rcell_;
    const bool c[5] = {drivable_exact(x0, y0), drivable_exact(x0 + rcell_, y0), drivable_exact(x0, y0 + rcell_),
                       drivable_exact(x0 + rcell_, y0 + rcell_), drivable_exact(x0 + 0.5 * rcell_, y0 + 0.5 * rcell_)};
    const bool all_in = c[0] && c[1] && c[2] && c[3] && c[4];
    const bool all_out = !c[0] && !c[1] && !c[2] && !c[3] && !c[4];
    st = all_in ? 1 : (all_out ? 2 : 3);
    cell.store(st, std::memory_order_relaxed);
  }
  if (st == 1) return true;
  if (st == 2) return false;
  return drivable_exact(x, y);
}

bool LaneMap::drivable_exact(double x, double y) const {
  if (x < min_x_ || y < min_y_ || x > max_x_ || y > max_y_) return false;
  const size_t cx = static_cast<size_t>((x - min_x_) / cell_);
  const size_t cy = static_cast<size_t>((y - min_y_) / cell_);
  if (cx >= static_cast<size_t>(nx_) || cy >= static_cast<size_t>(ny_)) return false;
  const size_t c = cy * static_cast<size_t>(nx_) + cx;
  for (uint32_t k = cell_start_[c]; k < cell_start_[c + 1]; ++k) {
    const SegRef& r = cell_segs_[k];
    if (in_segment_corridor(lanes_[static_cast<size_t>(r.lane_idx)], r.seg, x, y)) return true;
  }
  for (uint32_t k = area_start_[c]; k < area_start_[c + 1]; ++k)
    if (point_in_area(areas_[static_cast<size_t>(cell_areas_[k])], x, y)) return true;
  return false;
}

double LaneMap::speed_limit_at(double x, double y) const {
  if (x < min_x_ || y < min_y_ || x > max_x_ || y > max_y_) return 0.0;
  const size_t cx = static_cast<size_t>((x - min_x_) / cell_);
  const size_t cy = static_cast<size_t>((y - min_y_) / cell_);
  if (cx >= static_cast<size_t>(nx_) || cy >= static_cast<size_t>(ny_)) return 0.0;
  const size_t c = cy * static_cast<size_t>(nx_) + cx;
  double lim = 0.0;
  for (uint32_t k = cell_start_[c]; k < cell_start_[c + 1]; ++k) {
    const SegRef& r = cell_segs_[k];
    const Lane& l = lanes_[static_cast<size_t>(r.lane_idx)];
    if (in_segment_corridor(l, r.seg, x, y)) lim = dm::max(lim, l.speed_limit);
  }
  return lim;
}

}  // namespace crucible
