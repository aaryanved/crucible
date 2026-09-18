// Deterministic elementary functions.
//
// libm implementations of sin/cos/atan2/exp/log are not required to be
// correctly rounded and do differ in the last ulp between glibc, musl and
// Apple's libm. Any such difference compounds through the simulation and
// changes the state fingerprint. Everything here is built from +, -, *, /
// and sqrt only (all correctly rounded under IEEE 754), evaluated in a fixed
// order, so results are bit-identical on every conforming platform provided
// the compiler does not contract into FMA (-ffp-contract=off).
#pragma once

#include <cmath>
#include <cstdint>
#include <cstring>

namespace crucible::dmath {

inline constexpr double kPi = 3.14159265358979311600;
inline constexpr double kTwoPi = 6.28318530717958623200;
inline constexpr double kHalfPi = 1.57079632679489655800;

inline double sqrt(double x) { return std::sqrt(x); }  // IEEE correctly rounded
inline double abs(double x) { return x < 0.0 ? -x : x; }
inline double min(double a, double b) { return a < b ? a : b; }
inline double max(double a, double b) { return a > b ? a : b; }
inline double clamp(double x, double lo, double hi) { return x < lo ? lo : (x > hi ? hi : x); }

// Round to nearest integer, ties away from zero, using only exact operations.
inline double round_int(double x) {
  double t = static_cast<double>(static_cast<int64_t>(abs(x) + 0.5));
  return x < 0.0 ? -t : t;
}

namespace detail {
// sin on [-pi/4, pi/4]; Taylor series to x^17, error < 1e-16 on the interval.
inline double sin_kernel(double x) {
  const double x2 = x * x;
  double p = 1.0 / 355687428096000.0;          // 1/17!
  p = p * x2 - 1.0 / 1307674368000.0;          // 1/15!
  p = p * x2 + 1.0 / 6227020800.0;             // 1/13!
  p = p * x2 - 1.0 / 39916800.0;               // 1/11!
  p = p * x2 + 1.0 / 362880.0;                 // 1/9!
  p = p * x2 - 1.0 / 5040.0;                   // 1/7!
  p = p * x2 + 1.0 / 120.0;                    // 1/5!
  p = p * x2 - 1.0 / 6.0;                      // 1/3!
  return x + x * x2 * p;
}
// cos on [-pi/4, pi/4]; Taylor series to x^18.
inline double cos_kernel(double x) {
  const double x2 = x * x;
  double p = 1.0 / 6402373705728000.0;         // 1/18!
  p = p * x2 - 1.0 / 20922789888000.0;         // 1/16!
  p = p * x2 + 1.0 / 87178291200.0;            // 1/14!
  p = p * x2 - 1.0 / 479001600.0;              // 1/12!
  p = p * x2 + 1.0 / 3628800.0;                // 1/10!
  p = p * x2 - 1.0 / 40320.0;                  // 1/8!
  p = p * x2 + 1.0 / 720.0;                    // 1/6!
  p = p * x2 - 1.0 / 24.0;                     // 1/4!
  p = p * x2 + 0.5;
  return 1.0 - x2 * p;
}
// Cody-Waite split of pi/2 so that k*pio2_hi is exact for |k| < 2^20.
inline constexpr double kPio2Hi = 1.57079632673412561417e+00;
inline constexpr double kPio2Lo = 6.07710050650619224932e-11;
}  // namespace detail

// sin/cos for |x| up to ~1e6 rad, which covers every heading and phase in
// the simulator by many orders of magnitude.
inline void sincos(double x, double& s, double& c) {
  const double k = round_int(x / kHalfPi);
  const double r = (x - k * detail::kPio2Hi) - k * detail::kPio2Lo;
  const double sr = detail::sin_kernel(r);
  const double cr = detail::cos_kernel(r);
  const int q = static_cast<int>(static_cast<int64_t>(k) & 3);
  switch (q) {
    case 0: s = sr;  c = cr;  break;
    case 1: s = cr;  c = -sr; break;
    case 2: s = -sr; c = -cr; break;
    default: s = -cr; c = sr; break;
  }
}
inline double sin(double x) { double s, c; sincos(x, s, c); return s; }
inline double cos(double x) { double s, c; sincos(x, s, c); return c; }
inline double tan(double x) { double s, c; sincos(x, s, c); return s / c; }

// atan on [0, 1] via argument halving and a Taylor series.
namespace detail {
inline double atan_small(double x) {  // |x| <= tan(pi/24) ~ 0.1317
  const double x2 = x * x;
  double p = -1.0 / 23.0;
  p = p * x2 + 1.0 / 21.0;
  p = p * x2 - 1.0 / 19.0;
  p = p * x2 + 1.0 / 17.0;
  p = p * x2 - 1.0 / 15.0;
  p = p * x2 + 1.0 / 13.0;
  p = p * x2 - 1.0 / 11.0;
  p = p * x2 + 1.0 / 9.0;
  p = p * x2 - 1.0 / 7.0;
  p = p * x2 + 1.0 / 5.0;
  p = p * x2 - 1.0 / 3.0;
  return x + x * x2 * p;
}
inline double atan_unit(double x) {  // 0 <= x <= 1
  // Two halvings: atan(x) = 2 atan(x / (1 + sqrt(1 + x^2))).
  double y = x / (1.0 + std::sqrt(1.0 + x * x));
  y = y / (1.0 + std::sqrt(1.0 + y * y));
  return 4.0 * atan_small(y);
}
}  // namespace detail

inline double atan(double x) {
  const bool neg = x < 0.0;
  double a = neg ? -x : x;
  double r = a <= 1.0 ? detail::atan_unit(a) : kHalfPi - detail::atan_unit(1.0 / a);
  return neg ? -r : r;
}

inline double atan2(double y, double x) {
  if (x == 0.0 && y == 0.0) return 0.0;
  const double ax = abs(x), ay = abs(y);
  double r = ay <= ax ? detail::atan_unit(ay / ax) : kHalfPi - detail::atan_unit(ax / ay);
  if (x < 0.0) r = kPi - r;
  return y < 0.0 ? -r : r;
}

// exp via 2^k * e^r with |r| <= ln2/2, Taylor to r^16.
inline double exp(double x) {
  if (x > 700.0) return 1e304;
  if (x < -700.0) return 0.0;
  constexpr double kLn2Hi = 6.93147180369123816490e-01;
  constexpr double kLn2Lo = 1.90821492927058770002e-10;
  constexpr double kInvLn2 = 1.44269504088896338700e+00;
  const double k = round_int(x * kInvLn2);
  const double r = (x - k * kLn2Hi) - k * kLn2Lo;
  double p = 1.0;
  for (int i = 16; i >= 1; --i) p = 1.0 + p * r / static_cast<double>(i);
  // Scale by 2^k exactly through the exponent bits.
  const int64_t ki = static_cast<int64_t>(k);
  uint64_t bits;
  std::memcpy(&bits, &p, sizeof bits);
  bits += static_cast<uint64_t>(ki) << 52;
  std::memcpy(&p, &bits, sizeof p);
  return p;
}

// Natural log for x > 0 via mantissa/exponent split and atanh series.
inline double log(double x) {
  if (x <= 0.0) return -1e308;
  uint64_t bits;
  std::memcpy(&bits, &x, sizeof bits);
  int64_t e = static_cast<int64_t>((bits >> 52) & 0x7ff) - 1023;
  bits = (bits & 0x000fffffffffffffULL) | 0x3ff0000000000000ULL;
  double m;
  std::memcpy(&m, &bits, sizeof m);  // m in [1, 2)
  if (m > 1.41421356237309514547) { m *= 0.5; e += 1; }
  const double s = (m - 1.0) / (m + 1.0);  // |s| <= 0.1716
  const double s2 = s * s;
  double p = 1.0 / 25.0;
  for (int i = 23; i >= 1; i -= 2) p = p * s2 + 1.0 / static_cast<double>(i);
  constexpr double kLn2Hi = 6.93147180369123816490e-01;
  constexpr double kLn2Lo = 1.90821492927058770002e-10;
  const double ed = static_cast<double>(e);
  return (ed * kLn2Hi + (2.0 * s * p + ed * kLn2Lo));
}

inline double pow(double x, double y) { return exp(y * log(x)); }

// Wrap an angle to (-pi, pi].
inline double wrap_angle(double a) {
  if (a > -kPi && a <= kPi) return a;
  const double k = round_int(a / kTwoPi);
  a = (a - k * detail::kPio2Hi * 4.0) - k * detail::kPio2Lo * 4.0;
  if (a <= -kPi) a += kTwoPi;
  if (a > kPi) a -= kTwoPi;
  return a;
}

}  // namespace crucible::dmath
