// Planner endpoint that runs the planner in a separate OS process (the
// planner host) behind the shared-memory ring, optionally inside its own
// cgroup v2 with a CPU quota and a memory limit.
#pragma once

#include <sys/types.h>

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

#include "crucible/ipc.hpp"
#include "crucible/simulator.hpp"

namespace crucible {

struct SandboxLimits {
  // CPU quota as a fraction of one core (cpu.max quota/period); <= 0 = none.
  double cpu_cores = 0.0;
  int64_t cpu_period_us = 10'000;  // short period so throttling is fine-grained
  int64_t memory_bytes = 0;        // memory.max; 0 = none
  // Hard wall-clock kill: a call still running this long after its deadline
  // kills the planner (fault planner_timeout).
  int64_t hard_kill_ns = 1'000'000'000;
  // Container sandbox (Linux): run the planner host from this image with no
  // network, a read-only rootfs, no capabilities, a seccomp allowlist and a
  // per-planner uid. Empty = plain child process.
  std::string container_image;
  std::string seccomp_profile;  // path to a seccomp JSON profile
  int pids_limit = 64;
};

// cgroup v2 support. On Linux with a writable, delegated /sys/fs/cgroup the
// engine moves itself into a leaf ("engine") so it can enable the cpu and
// memory controllers for sibling planner cgroups.
class Cgroups {
 public:
  static Cgroups& instance();
  bool available() const { return available_; }
  const std::string& root() const { return root_; }
  // Creates <root>/<name> with the given limits; returns the path or "".
  std::string create(const std::string& name, const SandboxLimits& lim);
  void remove(const std::string& path);
  static bool oom_killed(const std::string& path);
  static int64_t memory_peak(const std::string& path);

 private:
  Cgroups();
  bool available_ = false;
  std::string root_;
};

struct IpcStats {
  std::vector<int64_t> round_trip_ns;     // request push -> response pop, on-time calls
  std::vector<int64_t> host_compute_ns;   // time inside Planner::plan as seen by the host
  std::vector<int64_t> overhead_ns;       // round trip minus host compute: the IPC cost
  std::vector<int64_t> deadline_overshoot_ns;  // late calls: wake time - deadline
};

class ProcessEndpoint final : public PlannerEndpoint {
 public:
  ProcessEndpoint(std::string planner_spec, SandboxLimits limits, std::string host_binary = "");
  ~ProcessEndpoint() override;
  std::string name() const override { return spec_; }
  void reset(const sdk::EpisodeContext& ctx) override;
  PlanResult plan(const sdk::Observation& obs, sdk::Trajectory& out, int64_t budget_ns) override;
  int64_t memory_high_water() const override { return mem_high_water_; }
  void ipc_round_trips(std::vector<int64_t>& out) const override {
    out.assign(stats_.overhead_ns.begin() + static_cast<std::ptrdiff_t>(rtt_mark_), stats_.overhead_ns.end());
  }

  IpcStats& stats() { return stats_; }
  bool alive() const { return pid_ > 0; }
  pid_t pid() const { return pid_; }
  static std::string default_host_binary();

 private:
  std::string spec_;
  SandboxLimits lim_;
  std::string host_bin_;
  std::unique_ptr<ipc::SharedChannel> chan_;
  pid_t pid_ = -1;
  std::string cgroup_;
  uint64_t seq_ = 0;
  int64_t mem_high_water_ = 0;
  bool dead_fault_oom_ = false;
  IpcStats stats_;
  sdk::EpisodeContext last_ctx_{};
  std::string container_;   // docker container name when sandboxed
  std::string mount_dir_;   // pack directory mounted into the container
  int planner_uid_ = 0;
  size_t rtt_mark_ = 0;
  std::unique_ptr<ipc::Request> req_;
  std::unique_ptr<ipc::Response> resp_;

  void spawn();
  void spawn_container(const std::string& shm_name);
  void kill_host();
  // Reap a dead host; true if it died from an OOM kill.
  bool reap_and_classify();
  bool wait_response(uint64_t seq, int64_t deadline_abs_ns);
};

}  // namespace crucible
