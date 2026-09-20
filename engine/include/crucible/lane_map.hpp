// Lane-graph map with Frenet projection and a uniform spatial grid for
// constant-time drivable-area queries. Built once per scenario; queries do
// not allocate.
#pragma once

#include <atomic>
#include <cstdint>
#include <memory>
#include <vector>

#include "crucible/types.hpp"

namespace crucible {

struct Lane {
  int32_t id = -1;
  std::vector<Vec2> pts;
  std::vector<double> s;        // cumulative arc length at each point
  std::vector<double> seg_hdg;  // heading of segment i -> i+1
  double length = 0.0;
  double width = 3.6;
  double speed_limit = 13.9;
  int32_t left = -1, right = -1;
  std::vector<int32_t> successors;
};

// A drivable polygon that is not a lane (car park, pickup zone, junction
// interior). Stored as a closed ring with a bounding box for culling.
struct Area {
  std::vector<Vec2> pts;
  uint8_t kind = 0;
  double min_x = 0, min_y = 0, max_x = 0, max_y = 0;
};

struct Frenet {
  int32_t lane = -1;  // lane id
  double s = 0.0;     // arc length along centreline (may be <0 or >length)
  double d = 0.0;     // signed lateral offset, positive to the left
  double heading = 0.0;  // centreline heading at s
  int32_t seg = 0;    // segment index, usable as a hint for the next query
};

class LaneMap {
 public:
  void add_lane(Lane lane);
  void add_area(Area area);
  void finalize(double cell_size = 4.0);

  const std::vector<Lane>& lanes() const { return lanes_; }
  const std::vector<Area>& areas() const { return areas_; }
  const Lane* lane(int32_t id) const;
  int32_t lane_index(int32_t id) const;

  // Project onto a specific lane. `hint` is a segment index to start from.
  Frenet project(int32_t lane_id, double x, double y, int32_t hint = -1) const;
  // Project onto the lane that best contains the point; ties broken by lane
  // id so the result is independent of container order.
  Frenet nearest(double x, double y, double heading_hint = 0.0, bool use_heading = false) const;
  // As nearest(), but where lanes overlap (junction connectors share their
  // first metres) a lane on `route` that contains the pose wins.
  Frenet nearest_on_route(double x, double y, double heading, const std::vector<int32_t>& route) const;
  // Pose on a lane at arc length s and lateral offset d (s clamped/extended
  // linearly beyond the ends).
  void eval(int32_t lane_id, double s, double d, double& x, double& y, double& heading) const;

  // Exact test: inside any lane corridor.
  bool drivable_exact(double x, double y) const;
  // Same answer, answered from a lazily filled 1 m raster: cells whose four
  // corners and centre agree are resolved without touching geometry; only
  // cells straddling a corridor boundary fall back to the exact test.
  bool drivable(double x, double y) const;
  // Lane indices (into lanes()) whose corridor, widened by kCandidateMargin,
  // touches the grid cell containing (x, y). Sorted ascending, no duplicates.
  // Returns the count written (at most `cap`); -1 if (x, y) is off the grid.
  int32_t candidates(double x, double y, int32_t* out, int32_t cap) const;
  static constexpr double kCandidateMargin = 3.0;
  // Speed limit of the lane containing (x, y); 0 if off-map.
  double speed_limit_at(double x, double y) const;

  double min_x() const { return min_x_; }
  double min_y() const { return min_y_; }
  double max_x() const { return max_x_; }
  double max_y() const { return max_y_; }

 private:
  struct SegRef {
    int32_t lane_idx;
    int32_t seg;
  };
  std::vector<Lane> lanes_;
  std::vector<Area> areas_;
  // Areas whose bounding box touches each grid cell, as cell_areas_ indexed
  // by area_start_[cell] .. area_start_[cell + 1].
  std::vector<uint32_t> area_start_;
  std::vector<int32_t> cell_areas_;
  bool point_in_area(const Area& a, double x, double y) const;
  std::vector<int32_t> id_to_idx_;  // dense over [0, max_id]
  double cell_ = 4.0;
  double min_x_ = 0, min_y_ = 0, max_x_ = 0, max_y_ = 0;
  int32_t nx_ = 0, ny_ = 0;
  std::vector<uint32_t> cell_start_;  // CSR offsets, size nx*ny+1
  std::vector<SegRef> cell_segs_;
  // Drivable raster: 0 = unknown, 1 = inside, 2 = outside, 3 = boundary.
  // Atomic bytes so concurrent readers may fill it; the value computed for a
  // cell is a pure function of the map, so races are benign.
  double rcell_ = 1.0;
  int32_t rnx_ = 0, rny_ = 0;
  std::unique_ptr<std::atomic<uint8_t>[]> raster_;

  bool in_segment_corridor(const Lane& l, int32_t seg, double x, double y) const;
};

}  // namespace crucible
