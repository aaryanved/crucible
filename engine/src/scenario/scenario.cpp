#include "crucible/scenario.hpp"

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <stdexcept>

#include "scenario_generated.h"

namespace crucible {

std::vector<uint8_t> read_file(const std::string& path) {
  std::ifstream f(path, std::ios::binary | std::ios::ate);
  if (!f) throw std::runtime_error("cannot open " + path);
  const auto size = f.tellg();
  std::vector<uint8_t> buf(static_cast<size_t>(size));
  f.seekg(0);
  if (!f.read(reinterpret_cast<char*>(buf.data()), size)) throw std::runtime_error("short read " + path);
  return buf;
}

std::vector<uint8_t> write_scenario(const Scenario& sc) {
  // Each nested builder call gets its own statement: they append as they run
  // and argument evaluation order is unspecified, which would change the
  // byte layout between compilers (see docs/determinism.md).
  flatbuffers::FlatBufferBuilder fbb(64 * 1024);
  std::vector<flatbuffers::Offset<fb::Lane>> lanes;
  for (const Lane& l : sc.map.lanes()) {
    std::vector<fb::Vec2> pts;
    for (const Vec2& p : l.pts) pts.emplace_back(p.x, p.y);
    const auto centerline = fbb.CreateVectorOfStructs(pts);
    const auto succ = fbb.CreateVector(l.successors);
    lanes.push_back(fb::CreateLane(fbb, l.id, centerline, l.width, l.speed_limit, l.left, l.right, succ));
  }
  const auto lanes_vec = fbb.CreateVector(lanes);
  std::vector<flatbuffers::Offset<fb::Area>> areas;
  for (const Area& a : sc.map.areas()) {
    std::vector<fb::Vec2> pts;
    for (const Vec2& p : a.pts) pts.emplace_back(p.x, p.y);
    const auto ring = fbb.CreateVectorOfStructs(pts);
    areas.push_back(fb::CreateArea(fbb, ring, static_cast<fb::AreaKind>(a.kind)));
  }
  flatbuffers::Offset<flatbuffers::Vector<flatbuffers::Offset<fb::Area>>> areas_v = 0;
  if (!areas.empty()) areas_v = fbb.CreateVector(areas);
  const auto map = fb::CreateMap(fbb, lanes_vec, areas_v);
  std::vector<fb::EgoState> elog;
  for (const EgoState& e : sc.ego_log) elog.emplace_back(e.x, e.y, e.heading, e.v, e.a, e.steer);
  std::vector<flatbuffers::Offset<fb::Agent>> agents;
  for (const AgentTrack& a : sc.agents) {
    std::vector<fb::AgentState> st;
    for (const AgentState& s : a.states) st.emplace_back(s.x, s.y, s.heading, s.vx, s.vy, s.valid);
    const auto states = fbb.CreateVectorOfStructs(st);
    agents.push_back(fb::CreateAgent(fbb, a.id, static_cast<fb::AgentType>(a.type), a.length, a.width, states,
                                     a.reactive));
  }
  std::vector<flatbuffers::Offset<fb::Signal>> sigs;
  for (const SignalTrack& t : sc.signals) {
    const auto states = fbb.CreateVector(t.states);
    sigs.push_back(fb::CreateSignal(fbb, t.lane, states, t.stop_s));
  }
  const auto id_s = fbb.CreateString(sc.id);
  const auto cat_s = fbb.CreateString(sc.category);
  const auto src_s = fbb.CreateString(sc.source);
  const auto elog_v = fbb.CreateVectorOfStructs(elog);
  const auto route_v = fbb.CreateVector(sc.route);
  const auto agents_v = fbb.CreateVector(agents);
  flatbuffers::Offset<flatbuffers::Vector<flatbuffers::Offset<fb::Signal>>> signals_v = 0;
  if (!sigs.empty()) signals_v = fbb.CreateVector(sigs);
  const auto out = fb::CreateScenario(fbb, id_s, cat_s, src_s, sc.seed, sc.log_dt_us, sc.duration_us, map,
                                      sc.ego_length, sc.ego_width, sc.ego_wheelbase, elog_v, route_v, agents_v,
                                      signals_v);
  fb::FinishScenarioBuffer(fbb, out);
  return {fbb.GetBufferPointer(), fbb.GetBufferPointer() + fbb.GetSize()};
}

Scenario parse_scenario(const uint8_t* data, size_t size, const std::string& origin) {
  flatbuffers::Verifier verifier(data, size);
  if (!fb::VerifyScenarioBuffer(verifier)) throw std::runtime_error("corrupt scenario pack: " + origin);
  const fb::Scenario* s = fb::GetScenario(data);

  Scenario out;
  out.id = s->id()->str();
  out.category = s->category() ? s->category()->str() : "";
  out.source = s->source() ? s->source()->str() : "";
  out.seed = s->seed();
  out.log_dt_us = s->log_dt_us();
  out.duration_us = s->duration_us();
  out.ego_length = s->ego_length();
  out.ego_width = s->ego_width();
  out.ego_wheelbase = s->ego_wheelbase();
  out.pack_path = origin;
  if (out.log_dt_us <= 0 || out.duration_us <= 0) throw std::runtime_error("bad timing in " + origin);

  if (!s->map() || !s->map()->lanes() || s->map()->lanes()->size() == 0)
    throw std::runtime_error("scenario has no lanes: " + origin);
  for (const fb::Lane* fl : *s->map()->lanes()) {
    Lane l;
    l.id = fl->id();
    if (!fl->centerline()) throw std::runtime_error("lane without centerline");
    for (const fb::Vec2* p : *fl->centerline()) l.pts.push_back({p->x(), p->y()});
    l.width = fl->width();
    l.speed_limit = fl->speed_limit();
    l.left = fl->left_neighbor();
    l.right = fl->right_neighbor();
    if (fl->successors())
      for (int32_t v : *fl->successors()) l.successors.push_back(v);
    out.map.add_lane(std::move(l));
  }
  if (s->map()->areas()) {
    for (const fb::Area* a : *s->map()->areas()) {
      if (!a->boundary() || a->boundary()->size() < 3) continue;
      Area area;
      area.kind = static_cast<uint8_t>(a->kind());
      area.pts.reserve(a->boundary()->size());
      for (const fb::Vec2* p : *a->boundary()) area.pts.push_back({p->x(), p->y()});
      out.map.add_area(std::move(area));
    }
  }
  out.map.finalize();

  if (!s->ego_log() || s->ego_log()->size() < 2) throw std::runtime_error("ego log too short: " + origin);
  for (const fb::EgoState* e : *s->ego_log())
    out.ego_log.push_back({e->x(), e->y(), e->heading(), e->v(), e->a(), e->steer()});
  if (s->ego_route())
    for (int32_t v : *s->ego_route()) out.route.push_back(v);

  if (s->agents()) {
    for (const fb::Agent* fa : *s->agents()) {
      AgentTrack t;
      t.id = fa->id();
      t.type = static_cast<AgentType>(fa->type());
      t.length = fa->length();
      t.width = fa->width();
      t.reactive = fa->reactive();
      if (fa->states())
        for (const fb::AgentState* st : *fa->states())
          t.states.push_back({st->x(), st->y(), st->heading(), st->vx(), st->vy(), st->valid()});
      out.agents.push_back(std::move(t));
    }
  }
  if (s->signals()) {
    for (const fb::Signal* sg : *s->signals()) {
      SignalTrack t;
      t.lane = sg->lane();
      t.stop_s = sg->stop_s();
      if (sg->states())
        for (auto v : *sg->states()) t.states.push_back(static_cast<uint8_t>(v));
      out.signals.push_back(std::move(t));
    }
    std::sort(out.signals.begin(), out.signals.end(),
              [](const SignalTrack& a, const SignalTrack& b) { return a.lane < b.lane; });
  }
  std::sort(out.agents.begin(), out.agents.end(),
            [](const AgentTrack& a, const AgentTrack& b) { return a.id < b.id; });
  return out;
}

const SignalTrack* Scenario::signal(int32_t lane) const {
  auto it = std::lower_bound(signals.begin(), signals.end(), lane,
                             [](const SignalTrack& t, int32_t l) { return t.lane < l; });
  return it == signals.end() || it->lane != lane ? nullptr : &*it;
}

uint8_t Scenario::signal_state(int32_t lane, int64_t t_us) const {
  const SignalTrack* it = signal(lane);
  if (!it || it->states.empty()) return 0;
  int64_t i = t_us / log_dt_us;
  if (i < 0) i = 0;
  if (i >= static_cast<int64_t>(it->states.size())) i = static_cast<int64_t>(it->states.size()) - 1;
  return it->states[static_cast<size_t>(i)];
}

Scenario load_scenario(const std::string& path) {
  auto buf = read_file(path);
  // Absolute, so a sandboxed planner resolves the same path.
  return parse_scenario(buf.data(), buf.size(), std::filesystem::absolute(path).lexically_normal().string());
}

}  // namespace crucible
