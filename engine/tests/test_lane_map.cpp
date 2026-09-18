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
