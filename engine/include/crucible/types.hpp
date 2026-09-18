#pragma once

#include <cstdint>

namespace crucible {

struct Vec2 {
  double x = 0.0, y = 0.0;
};

// Rear-axle kinematic state of the ego vehicle.
struct EgoState {
  double x = 0.0, y = 0.0, heading = 0.0;
  double v = 0.0;      // m/s, >= 0
  double a = 0.0;      // realised longitudinal acceleration, m/s^2
  double steer = 0.0;  // front wheel angle, rad
};

struct AgentState {
  double x = 0.0, y = 0.0, heading = 0.0;  // box centre
  double vx = 0.0, vy = 0.0;
  bool valid = false;
};

// Oriented bounding box.
struct Box {
  double cx, cy, heading, length, width;
};

inline constexpr int64_t kTickUs = 10'000;  // the virtual clock step

}  // namespace crucible
