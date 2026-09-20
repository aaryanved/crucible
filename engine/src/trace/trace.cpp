#include "crucible/trace.hpp"

#include <zstd.h>

#include <cmath>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <stdexcept>

namespace crucible {

TraceWriter::TraceWriter(const Scenario& sc, const std::string& meta_json, int64_t n_ticks) {
  const size_t n_agents = sc.agents.size();
  const size_t per_tick = 1 + 4 + 6 * 4;
  const size_t per_frame = 1 + 4 + 2 + n_agents * 20;
  const size_t per_plan = 1 + 4 + 4 + 8 + 1 + 1 + kTracePlanPoints * 8;
  const size_t frames = static_cast<size_t>(n_ticks / kAgentFrameEveryTicks + 2);
  buf_.reserve(64 + meta_json.size() + static_cast<size_t>(n_ticks) * (per_tick + 10) + frames * (per_frame + per_plan) +
               4096);
  put_u32(kTraceMagic);
  put_u32(kTraceVersion);
  put_u32(static_cast<uint32_t>(meta_json.size()));
  buf_.insert(buf_.end(), meta_json.begin(), meta_json.end());
}

void TraceWriter::put_u16(uint16_t v) {
  buf_.push_back(static_cast<uint8_t>(v));
  buf_.push_back(static_cast<uint8_t>(v >> 8));
}
void TraceWriter::put_u32(uint32_t v) {
  for (int i = 0; i < 4; ++i) buf_.push_back(static_cast<uint8_t>(v >> (8 * i)));
}
void TraceWriter::put_i64(int64_t v) {
  const uint64_t u = static_cast<uint64_t>(v);
  for (int i = 0; i < 8; ++i) buf_.push_back(static_cast<uint8_t>(u >> (8 * i)));
}
void TraceWriter::put_f32(double v) {
  const float f = static_cast<float>(v);
  uint32_t u;
  std::memcpy(&u, &f, 4);
  put_u32(u);
}

void TraceWriter::ego(int32_t tick, const EgoState& e) {
  put_u8(0x01);
  put_i32(tick);
  put_f32(e.x); put_f32(e.y); put_f32(e.heading);
  put_f32(e.v); put_f32(e.a); put_f32(e.steer);
}

void TraceWriter::agents(int32_t tick, const AgentSim& a, double ego_x, double ego_y) {
  auto near = [&](const AgentRuntime& ag) {
    const double dx = ag.st.x - ego_x, dy = ag.st.y - ego_y;
    return ag.st.valid && dx * dx + dy * dy <= kTraceAgentRadius * kTraceAgentRadius;
  };
  put_u8(0x02);
  put_i32(tick);
  uint16_t n = 0;
  for (int32_t i = 0; i < a.size(); ++i) n += near(a[i]) ? 1 : 0;
  put_u16(n);
  for (int32_t i = 0; i < a.size(); ++i) {
    const AgentRuntime& ag = a[i];
    if (!near(ag)) continue;
    put_i32(ag.id);
    put_f32(ag.st.x); put_f32(ag.st.y); put_f32(ag.st.heading);
    put_f32(std::sqrt(ag.st.vx * ag.st.vx + ag.st.vy * ag.st.vy));
  }
}

void TraceWriter::plan(int32_t tick_issued, int32_t tick_applied, int64_t latency_ns, uint8_t outcome,
                       const sdk::Trajectory& traj) {
  put_u8(0x03);
  put_i32(tick_issued);
  put_i32(tick_applied);
  put_i64(latency_ns);
  put_u8(outcome);
  const int n = traj.num_points;
  const int stride = n > kTracePlanPoints ? (n + kTracePlanPoints - 1) / kTracePlanPoints : 1;
  uint8_t m = 0;
  for (int i = 0; i < n; i += stride) ++m;
  if (tick_applied < 0) m = 0;  // a missed plan never drove the vehicle
  put_u8(m);
  if (m == 0) return;
  for (int i = 0; i < n; i += stride) {
    put_f32(traj.points[i].x);
    put_f32(traj.points[i].y);
  }
}

void TraceWriter::mode(int32_t tick, uint8_t mode) {
  put_u8(0x04);
  put_i32(tick);
  put_u8(mode);
}

const std::vector<uint8_t>& TraceWriter::finish(const std::string& footer_json) {
  put_u8(0xFF);
  put_u32(static_cast<uint32_t>(footer_json.size()));
  buf_.insert(buf_.end(), footer_json.begin(), footer_json.end());
  return buf_;
}

namespace {

// Douglas-Peucker: keep the points needed to stay within `tol` metres of the
// original polyline. Iterative so dense nuPlan lanes cannot overflow the stack.
void simplify(const std::vector<Vec2>& pts, double tol, std::vector<char>& keep) {
  keep.assign(pts.size(), 0);
  if (pts.empty()) return;
  keep.front() = keep.back() = 1;
  std::vector<std::pair<size_t, size_t>> stack{{0, pts.size() - 1}};
  while (!stack.empty()) {
    const auto [a, b] = stack.back();
    stack.pop_back();
    if (b <= a + 1) continue;
    const double ex = pts[b].x - pts[a].x, ey = pts[b].y - pts[a].y;
    const double len = std::sqrt(ex * ex + ey * ey);
    double worst = -1.0;
    size_t wi = a;
    for (size_t i = a + 1; i < b; ++i) {
      const double dx = pts[i].x - pts[a].x, dy = pts[i].y - pts[a].y;
      const double d = len > 1e-9 ? std::abs(ex * dy - ey * dx) / len : std::sqrt(dx * dx + dy * dy);
      if (d > worst) { worst = d; wi = i; }
    }
    if (worst > tol) {
      keep[wi] = 1;
      stack.push_back({a, wi});
      stack.push_back({wi, b});
    }
  }
}

}  // namespace

// Lane geometry for drawing the replay. Polylines are simplified to 5 cm,
// far below what is visible at any replay zoom; the simulation always uses
// the full-resolution map from the pack.
std::string map_json(const LaneMap& map) {
  std::string s = "[";
  char tmp[96];
  bool first_lane = true;
  std::vector<char> keep;
  for (const Lane& l : map.lanes()) {
    if (!first_lane) s += ',';
    first_lane = false;
    std::snprintf(tmp, sizeof tmp, "{\"id\":%d,\"width\":%.2f,\"speed_limit\":%.2f,\"pts\":[", l.id, l.width,
                  l.speed_limit);
    s += tmp;
    simplify(l.pts, 0.05, keep);
    bool first = true;
    for (size_t i = 0; i < l.pts.size(); ++i) {
      if (!keep[i]) continue;
      std::snprintf(tmp, sizeof tmp, "%s[%.2f,%.2f]", first ? "" : ",", l.pts[i].x, l.pts[i].y);
      s += tmp;
      first = false;
    }
    s += "]}";
  }
  s += ']';
  return s;
}

// Drivable polygons that are not lanes, for the replay's ground plane.
std::string areas_json(const LaneMap& map) {
  std::string s = "[";
  char tmp[96];
  std::vector<char> keep;
  bool first_area = true;
  for (const Area& a : map.areas()) {
    if (!first_area) s += ',';
    first_area = false;
    std::snprintf(tmp, sizeof tmp, "{\"kind\":%d,\"pts\":[", static_cast<int>(a.kind));
    s += tmp;
    simplify(a.pts, 0.15, keep);
    bool first = true;
    for (size_t i = 0; i < a.pts.size(); ++i) {
      if (!keep[i]) continue;
      std::snprintf(tmp, sizeof tmp, "%s[%.2f,%.2f]", first ? "" : ",", a.pts[i].x, a.pts[i].y);
      s += tmp;
      first = false;
    }
    s += "]}";
  }
  s += ']';
  return s;
}

std::vector<uint8_t> zstd_compress(const std::vector<uint8_t>& raw, int level) {
  std::vector<uint8_t> out(ZSTD_compressBound(raw.size()));
  const size_t n = ZSTD_compress(out.data(), out.size(), raw.data(), raw.size(), level);
  if (ZSTD_isError(n)) throw std::runtime_error(ZSTD_getErrorName(n));
  out.resize(n);
  return out;
}

std::vector<uint8_t> zstd_decompress(const std::vector<uint8_t>& comp) {
  const unsigned long long sz = ZSTD_getFrameContentSize(comp.data(), comp.size());
  if (sz == ZSTD_CONTENTSIZE_ERROR || sz == ZSTD_CONTENTSIZE_UNKNOWN) throw std::runtime_error("bad zstd frame");
  std::vector<uint8_t> out(static_cast<size_t>(sz));
  const size_t n = ZSTD_decompress(out.data(), out.size(), comp.data(), comp.size());
  if (ZSTD_isError(n)) throw std::runtime_error(ZSTD_getErrorName(n));
  return out;
}

void write_file(const std::string& path, const std::vector<uint8_t>& data) {
  const std::string tmp = path + ".tmp";
  {
    std::ofstream f(tmp, std::ios::binary);
    if (!f) throw std::runtime_error("cannot write " + tmp);
    f.write(reinterpret_cast<const char*>(data.data()), static_cast<std::streamsize>(data.size()));
  }
  if (std::rename(tmp.c_str(), path.c_str()) != 0) throw std::runtime_error("rename failed for " + path);
}

}  // namespace crucible
