// Crucible planner SDK.
//
// A planner implements `crucible::sdk::Planner`. The engine calls `reset`
// once per scenario with static context (map, route, vehicle geometry) and
// then `plan` at the planning rate with a fixed-size observation. The planner
// writes a trajectory into a caller-owned buffer. Every type crossing the
// engine/planner boundary is trivially copyable and fixed-size so the same
// structs travel unchanged through the shared-memory ring buffer when the
// planner runs out of process.
#pragma once

#include <cstdint>
#include <type_traits>

namespace crucible::sdk {

inline constexpr int kMaxAgents = 64;
inline constexpr int kTrajPoints = 80;          // 8 s horizon
inline constexpr int64_t kTrajDtUs = 100'000;   // 0.1 s spacing
inline constexpr uint32_t kAbiVersion = 5;
inline constexpr int kMaxSignals = 64;

struct EgoObs {
  double x, y, heading;  // rear-axle pose, m / rad
  double v, a, steer;    // m/s, m/s^2, rad
};

struct AgentObs {
  int32_t id;
  int32_t type;          // matches fb::AgentType
  double x, y, heading;  // box centre
  double vx, vy;
  double length, width;
};

// Traffic signal state for a lane (see the scenario schema): the stop line
// is `stop_s` metres along `lane` from its start.
enum SignalStateCode : int32_t { kSignalUnknown = 0, kSignalGreen = 1, kSignalYellow = 2, kSignalRed = 3 };
struct SignalObs {
  int32_t lane;
  int32_t state;
  double stop_s;
};

struct Observation {
  uint64_t seq;          // monotonically increasing per episode
  int64_t sim_time_us;   // virtual time at which the observation was taken
  int64_t budget_us;     // compute budget granted for this call
  EgoObs ego;
  int32_t num_agents;
  int32_t _pad;
  AgentObs agents[kMaxAgents];
  int32_t num_signals;
  int32_t _pad2;
  SignalObs signals[kMaxSignals];  // nearest signalled lanes, ascending lane id
};

struct TrajPoint {
  double x, y, heading, v, a;
};

struct Trajectory {
  uint64_t seq;          // echoes Observation::seq
  int32_t num_points;    // <= kTrajPoints, points at kTrajDtUs spacing from t0
  int32_t status;        // 0 = ok, nonzero = planner-reported failure
  TrajPoint points[kTrajPoints];
};

static_assert(std::is_trivially_copyable_v<Observation>);
static_assert(std::is_trivially_copyable_v<Trajectory>);

// Static per-scenario context. `pack_path` points at the scenario pack so a
// planner can build whatever map representation it wants; the SDK ships a
// ready-made lane map (crucible/lane_map.hpp) most planners should use.
struct EpisodeContext {
  char scenario_id[64];
  char pack_path[512];
  double ego_length, ego_width, ego_wheelbase;
  uint64_t seed;
  int64_t budget_us;
};
static_assert(std::is_trivially_copyable_v<EpisodeContext>);

class Planner {
 public:
  virtual ~Planner() = default;
  virtual const char* name() const = 0;
  // Called once per scenario. May allocate.
  virtual void reset(const EpisodeContext& ctx) = 0;
  // Called at the planning rate. Must be deterministic given the sequence
  // of observations since reset. Should not allocate.
  virtual void plan(const Observation& obs, Trajectory& out) = 0;
};

}  // namespace crucible::sdk

