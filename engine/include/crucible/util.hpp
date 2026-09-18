// Small deterministic utilities: seeded RNG, rolling state fingerprint,
// oriented-box geometry and a monotonic arena allocator.
#pragma once

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <memory>
#include <new>
#include <type_traits>

#include "crucible/dmath.hpp"
#include "crucible/types.hpp"

namespace crucible {

// SplitMix64: tiny, fully specified, identical on every platform. Used for
// all seeded randomness (agent parameter jitter, synthetic generation).
class Rng {
 public:
  explicit Rng(uint64_t seed) : s_(seed) {}
  uint64_t next() {
    uint64_t z = (s_ += 0x9e3779b97f4a7c15ULL);
    z = (z ^ (z >> 30)) * 0xbf58476d1ce4e5b9ULL;
    z = (z ^ (z >> 27)) * 0x94d049bb133111ebULL;
    return z ^ (z >> 31);
  }
  // Uniform in [0, 1) with 53 bits of precision.
  double uniform() { return static_cast<double>(next() >> 11) * (1.0 / 9007199254740992.0); }
  double uniform(double lo, double hi) { return lo + (hi - lo) * uniform(); }
  int32_t uniform_int(int32_t lo, int32_t hi_inclusive) {
    const uint64_t span = static_cast<uint64_t>(hi_inclusive - lo) + 1;
    return lo + static_cast<int32_t>(next() % span);
  }
  // Standard normal via Box-Muller on the deterministic math library.
  double normal() {
    double u1 = uniform();
    if (u1 < 1e-300) u1 = 1e-300;
    const double u2 = uniform();
    return dmath::sqrt(-2.0 * dmath::log(u1)) * dmath::cos(dmath::kTwoPi * u2);
  }

 private:
  uint64_t s_;
};

inline uint64_t mix_seed(uint64_t a, uint64_t b) {
  Rng r(a ^ (b * 0x9e3779b97f4a7c15ULL));
  r.next();
  return r.next();
}

// Rolling 64-bit fingerprint over the exact bit patterns of simulation
// state. Any divergence in any bit of any tracked value changes it.
class Fingerprint {
 public:
  void add_u64(uint64_t v) {
    h_ ^= v + 0x9e3779b97f4a7c15ULL + (h_ << 6) + (h_ >> 2);
    h_ *= 0xff51afd7ed558ccdULL;
    h_ ^= h_ >> 32;
  }
  void add(double d) {
    if (d == 0.0) d = 0.0;  // fold -0.0 into +0.0
    uint64_t b;
    std::memcpy(&b, &d, sizeof b);
    add_u64(b);
  }
  void add_i64(int64_t v) { add_u64(static_cast<uint64_t>(v)); }
  uint64_t value() const { return h_; }

 private:
  uint64_t h_ = 0xcbf29ce484222325ULL;
};

// Separating-axis test for two oriented rectangles.
bool boxes_overlap(const Box& a, const Box& b);
// Corners in counter-clockwise order starting front-left.
void box_corners(const Box& b, double xs[4], double ys[4]);

// Monotonic arena. All per-run buffers are carved out of one block at
// scenario setup so the tick loop never touches the general heap.
class Arena {
 public:
  explicit Arena(size_t bytes) : buf_(new std::byte[bytes]), cap_(bytes) {}
  template <typename T>
  T* alloc_array(size_t n) {
    static_assert(std::is_trivially_destructible_v<T>);
    size_t off = (used_ + alignof(T) - 1) & ~(alignof(T) - 1);
    if (off + n * sizeof(T) > cap_) throw std::bad_alloc();
    used_ = off + n * sizeof(T);
    T* p = reinterpret_cast<T*>(buf_.get() + off);
    for (size_t i = 0; i < n; ++i) new (p + i) T();
    return p;
  }
  size_t used() const { return used_; }
  size_t capacity() const { return cap_; }
  void reset() { used_ = 0; }

 private:
  std::unique_ptr<std::byte[]> buf_;
  size_t cap_;
  size_t used_ = 0;
};

}  // namespace crucible
