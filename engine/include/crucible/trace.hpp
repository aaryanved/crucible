// Binary trace format (little-endian), zstd-compressed on disk.
//
//   u32 magic 'CRTR'  u32 version
//   u32 len, JSON metadata (scenario, planner, config, map polylines)
//   records...
//   u8 0xFF, u32 len, JSON footer (metrics, fingerprint, faults)
//
// Records:
//   0x01 EGO     i32 tick, f32 x y heading v a steer
//   0x02 AGENTS  i32 tick, u16 n, n x {i32 id, f32 x y heading v}  (agents within 100 m of the ego)
//   0x03 PLAN    i32 tick_issued, i32 tick_applied (-1 = missed), i64 latency_ns,
//                u8 outcome, u8 n, n x {f32 x y}
//   0x04 MODE    i32 tick, u8 mode (0 track, 1 reuse_last, 2 hold, 3 fallback)
//
// The buffer is reserved up front from the scenario length so appending in
// the tick loop never reallocates.
#pragma once

#include <cstdint>
#include <string>
#include <vector>

#include "crucible/agents.hpp"
#include "crucible/planner_sdk.hpp"
#include "crucible/scenario.hpp"

namespace crucible {

inline constexpr uint32_t kTraceMagic = 0x52545243;  // "CRTR"
inline constexpr uint32_t kTraceVersion = 1;
inline constexpr int kAgentFrameEveryTicks = 10;
inline constexpr int kTracePlanPoints = 20;
inline constexpr double kTraceAgentRadius = 100.0;

class TraceWriter {
 public:
  TraceWriter(const Scenario& sc, const std::string& meta_json, int64_t n_ticks);
  void ego(int32_t tick, const EgoState& e);
  // Agents within kTraceAgentRadius of the ego (the replay's field of view).
  void agents(int32_t tick, const AgentSim& a, double ego_x, double ego_y);
  void plan(int32_t tick_issued, int32_t tick_applied, int64_t latency_ns, uint8_t outcome,
            const sdk::Trajectory& traj);
  void mode(int32_t tick, uint8_t mode);
  // Appends the footer and returns the raw (uncompressed) trace.
  const std::vector<uint8_t>& finish(const std::string& footer_json);
  size_t size() const { return buf_.size(); }

 private:
  std::vector<uint8_t> buf_;
  void put_u8(uint8_t v) { buf_.push_back(v); }
  void put_u16(uint16_t v);
  void put_u32(uint32_t v);
  void put_i32(int32_t v) { put_u32(static_cast<uint32_t>(v)); }
  void put_i64(int64_t v);
  void put_f32(double v);
};

std::string map_json(const LaneMap& map);
std::string areas_json(const LaneMap& map);
// zstd helpers.
std::vector<uint8_t> zstd_compress(const std::vector<uint8_t>& raw, int level = 9);
std::vector<uint8_t> zstd_decompress(const std::vector<uint8_t>& comp);
void write_file(const std::string& path, const std::vector<uint8_t>& data);

}  // namespace crucible
