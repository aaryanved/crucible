// Virtual simulation clock. Time is an integer tick count; microseconds are
// derived, never accumulated, so there is no floating-point drift and no
// dependence on the host clock.
#pragma once

#include <cstdint>

#include "crucible/types.hpp"

namespace crucible {

class VirtualClock {
 public:
  explicit VirtualClock(int64_t tick_us = kTickUs) : tick_us_(tick_us) {}
  int64_t tick() const { return tick_; }
  int64_t now_us() const { return tick_ * tick_us_; }
  double now_s() const { return static_cast<double>(now_us()) * 1e-6; }
  int64_t tick_us() const { return tick_us_; }
  void advance() { ++tick_; }
  // Number of whole ticks needed to cover `ns` of real time, rounding up.
  int64_t ticks_for_ns(int64_t ns) const {
    const int64_t tick_ns = tick_us_ * 1000;
    return ns <= 0 ? 0 : (ns + tick_ns - 1) / tick_ns;
  }

 private:
  int64_t tick_us_;
  int64_t tick_ = 0;
};

}  // namespace crucible
