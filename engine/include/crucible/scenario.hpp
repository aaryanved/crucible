#pragma once

#include <cstdint>
#include <string>
#include <vector>

#include "crucible/lane_map.hpp"
#include "crucible/types.hpp"

namespace crucible {

enum class AgentType : int32_t { Vehicle = 0, Pedestrian = 1, Cyclist = 2, Static = 3 };

struct AgentTrack {
  int32_t id = 0;
  AgentType type = AgentType::Vehicle;
  double length = 4.5, width = 1.9;
  bool reactive = true;
  std::vector<AgentState> states;  // at Scenario::log_dt_us spacing
};

struct SignalTrack {
  int32_t lane = -1;
  std::vector<uint8_t> states;  // sdk::SignalStateCode per logged sample
  double stop_s = 0.0;          // stop line, metres along the lane
};

struct Scenario {
  std::string id, category, source;
  uint64_t seed = 0;
  int64_t log_dt_us = 100'000;
  int64_t duration_us = 0;
  LaneMap map;
  double ego_length = 4.8, ego_width = 2.0, ego_wheelbase = 2.9;
  std::vector<EgoState> ego_log;
  std::vector<int32_t> route;
  std::vector<AgentTrack> agents;  // sorted by id
  std::vector<SignalTrack> signals;  // sorted by lane id
  std::string pack_path;

  // Signal state of `lane` at time t (0 = unknown / unsignalled).
  uint8_t signal_state(int32_t lane, int64_t t_us) const;
  const SignalTrack* signal(int32_t lane) const;
};

// Loads and verifies a scenario pack. Throws std::runtime_error on a
// malformed or truncated pack.
Scenario load_scenario(const std::string& path);
// Serialises a scenario back to a pack. parse_scenario(write_scenario(sc))
// reproduces `sc`; the synthetic generator writes its own packs directly.
std::vector<uint8_t> write_scenario(const Scenario& sc);
Scenario parse_scenario(const uint8_t* data, size_t size, const std::string& origin);
std::vector<uint8_t> read_file(const std::string& path);

}  // namespace crucible
