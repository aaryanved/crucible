// Planners that misbehave on purpose, used by the fault-injection tests and
// the deadline benchmarks. They drive straight like the example planner but
// add a delay, leak memory or crash.
//
//   sleep:ms=N[,every=K]     sleep N ms on every K-th call (default every call);
//                            ms=-1 hangs forever
//   hog:mb=N                 allocate and touch N MiB per call until killed
//   crash:after=N            abort on the N-th call
//   nondet                   perturb the plan with OS entropy (a stand-in for a
//                            code change that breaks determinism)
//   probe                    try to escape a sandbox on the first call (open a
//                            socket, write to the root filesystem, exec a
//                            shell); abort if any attempt succeeds
//   spin:kiters=N            a fixed amount of CPU work per call (N thousand
//                            iterations), so a CPU quota stretches its wall time
#include <fcntl.h>
#include <sys/socket.h>
#include <unistd.h>

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <random>
#include <string>
#include <thread>
#include <vector>

#include "crucible/dmath.hpp"
#include "registry.hpp"

namespace crucible::planners {

namespace {

double opt(const std::string& cfg, const std::string& key, double def) {
  const size_t p = cfg.find(key + "=");
  return p == std::string::npos ? def : std::strtod(cfg.c_str() + p + key.size() + 1, nullptr);
}

class FaultPlanner final : public sdk::Planner {
 public:
  FaultPlanner(std::string kind, std::string cfg) : kind_(std::move(kind)), cfg_(std::move(cfg)) {
    inner_ = make_straight();
  }
  const char* name() const override { return kind_.c_str(); }
  void reset(const sdk::EpisodeContext& ctx) override {
    calls_ = 0;
    inner_->reset(ctx);
  }
  void plan(const sdk::Observation& obs, sdk::Trajectory& out) override {
    ++calls_;
    if (kind_ == "sleep") {
      const double ms = opt(cfg_, "ms", 10);
      const long every = static_cast<long>(opt(cfg_, "every", 1));
      if (calls_ % every == 0) {
        if (ms < 0) for (;;) std::this_thread::sleep_for(std::chrono::hours(1));
        // Sleep most of the way, then spin: OS sleeps overshoot by ~1 ms,
        // and deadline tests need the planner's time to be exact.
        const auto until = std::chrono::steady_clock::now() + std::chrono::microseconds(static_cast<long>(ms * 1000));
        if (ms > 4) std::this_thread::sleep_for(std::chrono::microseconds(static_cast<long>((ms - 4) * 1000)));
        while (std::chrono::steady_clock::now() < until) {
        }
      }
    } else if (kind_ == "hog") {
      const size_t bytes = static_cast<size_t>(opt(cfg_, "mb", 64)) << 20;
      auto* block = static_cast<char*>(std::malloc(bytes));
      if (!block) throw std::bad_alloc();
      std::memset(block, 1, bytes);  // touch every page so it is resident
      leaked_.push_back(block);
    } else if (kind_ == "crash") {
      if (calls_ >= static_cast<long>(opt(cfg_, "after", 5))) std::abort();
    } else if (kind_ == "probe" && calls_ == 1) {
      const int sock = ::socket(AF_INET, SOCK_STREAM, 0);
      const int file = ::open("/crucible-probe", O_CREAT | O_WRONLY, 0644);
      const pid_t child = ::fork();
      if (child == 0) {
        execl("/bin/sh", "sh", "-c", "true", nullptr);
        _exit(127);
      }
      std::fprintf(stderr, "probe: socket=%d file=%d fork=%d\n", sock, file, child);
      if (sock >= 0 || file >= 0 || child > 0) std::abort();
    } else if (kind_ == "spin") {
      const long n = static_cast<long>(opt(cfg_, "kiters", 100)) * 1000;
      volatile double sink = 0.0;
      for (long i = 0; i < n; ++i) sink = sink + dmath::sin(static_cast<double>(i));
    }
    inner_->plan(obs, out);
    if (kind_ == "nondet") {
      std::random_device rd;
      for (int i = 0; i < out.num_points; ++i) out.points[i].v += 1e-9 * static_cast<double>(rd() % 1000);
    }
  }

 private:
  std::string kind_, cfg_;
  std::unique_ptr<sdk::Planner> inner_;
  long calls_ = 0;
  std::vector<char*> leaked_;
};

}  // namespace

std::unique_ptr<sdk::Planner> make_fault_planner(const std::string& kind, const std::string& cfg) {
  return std::make_unique<FaultPlanner>(kind, cfg);
}

}  // namespace crucible::planners
