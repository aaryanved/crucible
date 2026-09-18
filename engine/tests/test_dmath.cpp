#include <gtest/gtest.h>

#include <cmath>
#include <cstring>

#include "crucible/dmath.hpp"

namespace dm = crucible::dmath;

TEST(DMath, SinCosMatchLibmClosely) {
  for (double x = -50.0; x <= 50.0; x += 0.0137) {
    EXPECT_NEAR(dm::sin(x), std::sin(x), 2e-15) << x;
    EXPECT_NEAR(dm::cos(x), std::cos(x), 2e-15) << x;
  }
}

TEST(DMath, Atan2AllQuadrants) {
  for (double y = -3.0; y <= 3.0; y += 0.173)
    for (double x = -3.0; x <= 3.0; x += 0.191) EXPECT_NEAR(dm::atan2(y, x), std::atan2(y, x), 4e-15) << y << "," << x;
  EXPECT_EQ(dm::atan2(0.0, 0.0), 0.0);
}

TEST(DMath, ExpLogPow) {
  for (double x = -20.0; x <= 20.0; x += 0.0731) EXPECT_NEAR(dm::exp(x) / std::exp(x), 1.0, 4e-15) << x;
  for (double x = 1e-6; x <= 1e6; x *= 1.37) EXPECT_NEAR(dm::log(x), std::log(x), 4e-14) << x;
  EXPECT_NEAR(dm::pow(2.0, 10.0), 1024.0, 1e-11);
}

TEST(DMath, WrapAngle) {
  EXPECT_NEAR(dm::wrap_angle(3.0 * dm::kPi), dm::kPi, 1e-12);
  EXPECT_NEAR(dm::wrap_angle(-3.5 * dm::kPi), 0.5 * dm::kPi, 1e-12);
  EXPECT_DOUBLE_EQ(dm::wrap_angle(0.3), 0.3);
}

// Golden bit patterns: these values must never change on any platform. If
// this test fails on a new platform, the engine is not deterministic there.
TEST(DMath, GoldenBits) {
  auto bits = [](double d) { uint64_t b; std::memcpy(&b, &d, 8); return b; };
  EXPECT_EQ(bits(dm::sin(1.0)), 0x3feaed548f090ceeULL);
  EXPECT_EQ(bits(dm::cos(1.0)), 0x3fe14a280fb5068cULL);
  EXPECT_EQ(bits(dm::atan2(1.0, 2.0)), 0x3fddac670561bb4eULL);
  EXPECT_EQ(bits(dm::exp(1.0)), 0x4005bf0a8b14576aULL);
  EXPECT_EQ(bits(dm::log(10.0)), 0x40026bb1bbb55516ULL);
}
