#include <gtest/gtest.h>

#include "crucible/lane_map.hpp"
#include "crucible/util.hpp"

using namespace crucible;

namespace {
LaneMap two_lanes() {
  LaneMap m;
  Lane a; a.id = 0; a.pts = {{0, 0}, {100, 0}}; a.width = 3.6; a.left = 1;
  Lane b; b.id = 1; b.pts = {{0, 3.6}, {100, 3.6}}; b.width = 3.6; b.right = 0;
  m.add_lane(a);
  m.add_lane(b);
  m.finalize();
  return m;
}
}  // namespace

TEST(LaneMap, ProjectAndEvalRoundTrip) {
  LaneMap m = two_lanes();
  const Frenet f = m.project(0, 42.0, 1.0);
  EXPECT_NEAR(f.s, 42.0, 1e-12);
  EXPECT_NEAR(f.d, 1.0, 1e-12);
  double x, y, h;
  m.eval(0, f.s, f.d, x, y, h);
  EXPECT_NEAR(x, 42.0, 1e-12);
  EXPECT_NEAR(y, 1.0, 1e-12);
}

TEST(LaneMap, NearestPicksContainingLane) {
  LaneMap m = two_lanes();
  EXPECT_EQ(m.nearest(50.0, 3.0).lane, 1);
  EXPECT_EQ(m.nearest(50.0, 0.4).lane, 0);
}

TEST(LaneMap, Drivable) {
  LaneMap m = two_lanes();
  EXPECT_TRUE(m.drivable(10.0, 0.0));
  EXPECT_TRUE(m.drivable(10.0, 5.3));
  EXPECT_FALSE(m.drivable(10.0, 5.5));
  EXPECT_FALSE(m.drivable(10.0, -2.0));
  EXPECT_FALSE(m.drivable(-1.0, 0.0));
}

TEST(Geometry, BoxOverlap) {
  Box a{0, 0, 0, 4, 2};
  EXPECT_TRUE(boxes_overlap(a, Box{3.9, 0, 0, 4, 2}));
  EXPECT_FALSE(boxes_overlap(a, Box{4.1, 0, 0, 4, 2}));
  EXPECT_TRUE(boxes_overlap(a, Box{0, 1.9, 0.0, 4, 2}));
  // Rotated 45 degrees, corner just short of the edge.
  EXPECT_FALSE(boxes_overlap(a, Box{3.5, 0, 0.785398163, 1.0, 1.0}));
}

TEST(Rng, ReproducibleStream) {
  Rng a(7), b(7);
  for (int i = 0; i < 1000; ++i) EXPECT_EQ(a.next(), b.next());
  Rng c(42);
  EXPECT_EQ(c.next(), 0xbdd732262feb6e95ULL);
}

TEST(LaneMap, NearestPrefersALaneOnTheRoute) {
  // Two junction connectors leaving the same stop line: they share their
  // first metres and only then diverge, as nuPlan's do.
  LaneMap m;
  Lane straight; straight.id = 7; straight.width = 3.6;
  Lane turn; turn.id = 3; turn.width = 3.6;
  for (int i = 0; i <= 20; ++i) {
    const double s = i * 2.0;
    straight.pts.push_back({s, 0.0});
    // The turn peels off to the right after 10 m.
    turn.pts.push_back({s, s <= 10.0 ? 0.0 : -(s - 10.0) * 0.15});
  }
  m.add_lane(straight);
  m.add_lane(turn);
  m.finalize();

  // A pose 5 m in, where the two lanes coincide, matches the lower id.
  const Frenet plain = m.nearest(5.0, 0.0, 0.0, true);
  EXPECT_EQ(plain.lane, 3);
  // Told which way the drive went, it matches that lane instead.
  EXPECT_EQ(m.nearest_on_route(5.0, 0.0, 0.0, {7}).lane, 7);
  EXPECT_EQ(m.nearest_on_route(5.0, 0.0, 0.0, {3}).lane, 3);
  // Once they have diverged, geometry decides and the route cannot override.
  EXPECT_EQ(m.nearest_on_route(30.0, 0.0, 0.0, {3}).lane, 7);
  // An empty route, or one that names no lane here, leaves nearest() alone.
  EXPECT_EQ(m.nearest_on_route(5.0, 0.0, 0.0, {}).lane, plain.lane);
  EXPECT_EQ(m.nearest_on_route(5.0, 0.0, 0.0, {99}).lane, plain.lane);
}

TEST(LaneMap, DrivableAreasCountAsDrivable) {
  LaneMap m;
  Lane l; l.id = 0; l.pts = {{0, 0}, {100, 0}}; l.width = 3.6;
  m.add_lane(l);
  Area park;  // a 20 x 20 m car park beside the lane, corner at (40, 10)
  park.kind = 1;
  park.pts = {{40, 10}, {60, 10}, {60, 30}, {40, 30}};
  m.add_area(park);
  m.finalize();

  EXPECT_TRUE(m.drivable(50.0, 20.0)) << "inside the car park";
  EXPECT_TRUE(m.drivable_exact(40.5, 10.5));
  EXPECT_TRUE(m.drivable(50.0, 0.0)) << "still in the lane";
  EXPECT_FALSE(m.drivable(50.0, 35.0)) << "past the car park";
  EXPECT_FALSE(m.drivable(30.0, 20.0)) << "beside the car park";
  // The area extends the map's bounds rather than being clipped away.
  EXPECT_GE(m.max_y(), 30.0);
}
