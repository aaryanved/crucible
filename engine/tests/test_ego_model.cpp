#include <gtest/gtest.h>

#include "crucible/dmath.hpp"
#include "crucible/ego_model.hpp"

using namespace crucible;

TEST(Bicycle, StraightLineConstantSpeed) {
  BicycleModel m(2.9);
  EgoState s{0, 0, 0, 10.0, 0, 0};
  for (int i = 0; i < 100; ++i) m.step(s, {0.0, 0.0}, 0.01);
  EXPECT_NEAR(s.x, 10.0, 1e-9);
  EXPECT_NEAR(s.y, 0.0, 1e-12);
  EXPECT_NEAR(s.v, 10.0, 1e-12);
}

TEST(Bicycle, JerkAndSteerRateLimited) {
  EgoLimits lim;
  BicycleModel m(2.9, lim);
  EgoState s{0, 0, 0, 10.0, 0, 0};
  m.step(s, {-9.0, 0.6}, 0.01);
  EXPECT_NEAR(s.a, -lim.jerk_max * 0.01, 1e-12);
  EXPECT_NEAR(s.steer, lim.steer_rate_max * 0.01, 1e-12);
}

TEST(Bicycle, NoReversing) {
  BicycleModel m(2.9);
  EgoState s{0, 0, 0, 0.5, -5.0, 0};
  for (int i = 0; i < 200; ++i) m.step(s, {-5.0, 0.0}, 0.01);
  EXPECT_EQ(s.v, 0.0);
  EXPECT_GE(s.x, 0.0);
}

TEST(Bicycle, SteadyTurnRadius) {
  BicycleModel m(2.9);
  const double steer = 0.1;
  EgoState s{0, 0, 0, 5.0, 0, steer};
  // Heading rate v*tan(delta)/L.
  m.step(s, {0.0, steer}, 0.01);
  EXPECT_NEAR(s.heading, 5.0 * dmath::tan(steer) / 2.9 * 0.01, 1e-12);
}
