#include "crucible/process_endpoint.hpp"

#include <fcntl.h>
#include <signal.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#include <atomic>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <sstream>
#include <stdexcept>

#if defined(__APPLE__)
#include <mach-o/dyld.h>
#endif

namespace crucible {

namespace {

bool write_text(const std::string& path, const std::string& value) {
  const int fd = ::open(path.c_str(), O_WRONLY);
  if (fd < 0) return false;
  const ssize_t n = ::write(fd, value.data(), value.size());
  ::close(fd);
  return n == static_cast<ssize_t>(value.size());
}

std::string read_text(const std::string& path) {
  std::ifstream f(path);
  std::stringstream ss;
  ss << f.rdbuf();
  return ss.str();
}

std::atomic<int> g_channel_counter{0};

PlanResult outcome(PlanOutcome o, int64_t ns) {
  PlanResult r;
  r.outcome = o;
  r.elapsed_ns = ns;
  return r;
}

}  // namespace

// ---------------------------------------------------------------------------
// cgroup v2

Cgroups& Cgroups::instance() {
  static Cgroups c;
  return c;
}

Cgroups::Cgroups() {
#if defined(__linux__)
  const char* env = std::getenv("CRUCIBLE_CGROUP");
  if (env && std::string(env) == "off") return;
  if (access("/sys/fs/cgroup/cgroup.controllers", R_OK) != 0) return;
  // Our current cgroup, from "0::/path".
  const std::string self = read_text("/proc/self/cgroup");
  const size_t p = self.find("0::");
  if (p == std::string::npos) return;
  std::string rel = self.substr(p + 3);
  while (!rel.empty() && (rel.back() == '\n' || rel.back() == '\r')) rel.pop_back();
  std::string dir = "/sys/fs/cgroup" + (rel == "/" ? std::string() : rel);
  // Already in our own leaf from a previous initialisation.
  if (dir.size() > 7 && dir.compare(dir.size() - 7, 7, "/engine") == 0) dir = dir.substr(0, dir.size() - 7);
  const std::string leaf = dir + "/engine";
  if (mkdir(leaf.c_str(), 0755) != 0 && errno != EEXIST) return;
  // cgroup v2 forbids processes in a cgroup that delegates controllers to
  // children, so move every process here (us, and e.g. a wrapping shell)
  // into the leaf first.
  {
    std::istringstream procs(read_text(dir + "/cgroup.procs"));
    std::string pid;
    while (procs >> pid) write_text(leaf + "/cgroup.procs", pid);
  }
  if (!write_text(leaf + "/cgroup.procs", std::to_string(getpid()))) return;
  if (!write_text(dir + "/cgroup.subtree_control", "+cpu +memory")) return;
  root_ = dir;
  available_ = true;
#endif
}

std::string Cgroups::create(const std::string& name, const SandboxLimits& lim) {
  if (!available_) return "";
  const std::string path = root_ + "/" + name;
  if (mkdir(path.c_str(), 0755) != 0 && errno != EEXIST) return "";
  if (lim.cpu_cores > 0.0) {
    const long long quota = static_cast<long long>(lim.cpu_cores * static_cast<double>(lim.cpu_period_us));
    write_text(path + "/cpu.max", std::to_string(quota < 1000 ? 1000 : quota) + " " + std::to_string(lim.cpu_period_us));
  }
  if (lim.memory_bytes > 0) {
    write_text(path + "/memory.max", std::to_string(lim.memory_bytes));
    write_text(path + "/memory.swap.max", "0");
    write_text(path + "/memory.oom.group", "1");
  }
  return path;
}

void Cgroups::remove(const std::string& path) {
  if (!path.empty()) rmdir(path.c_str());
}

bool Cgroups::oom_killed(const std::string& path) {
  if (path.empty()) return false;
  std::istringstream in(read_text(path + "/memory.events"));
  std::string key;
  long long v;
  while (in >> key >> v)
    if (key == "oom_kill" && v > 0) return true;
  return false;
}

int64_t Cgroups::memory_peak(const std::string& path) {
  if (path.empty()) return 0;
  const std::string s = read_text(path + "/memory.peak");
  return s.empty() ? 0 : std::atoll(s.c_str());
}

// ---------------------------------------------------------------------------
// Process endpoint

std::string ProcessEndpoint::default_host_binary() {
  if (const char* env = std::getenv("CRUCIBLE_PLANNER_HOST")) return env;
  char buf[4096];
#if defined(__APPLE__)
  uint32_t size = sizeof buf;
  if (_NSGetExecutablePath(buf, &size) != 0) return "crucible-planner-host";
  std::string exe(buf);
#else
  const ssize_t n = readlink("/proc/self/exe", buf, sizeof buf - 1);
  if (n <= 0) return "crucible-planner-host";
  buf[n] = 0;
  std::string exe(buf);
#endif
  const size_t slash = exe.rfind('/');
  return (slash == std::string::npos ? std::string(".") : exe.substr(0, slash)) + "/crucible-planner-host";
}

ProcessEndpoint::ProcessEndpoint(std::string spec, SandboxLimits limits, std::string host_binary)
    : spec_(std::move(spec)),
      lim_(limits),
      host_bin_(host_binary.empty() ? default_host_binary() : std::move(host_binary)),
      req_(std::make_unique<ipc::Request>()),
      resp_(std::make_unique<ipc::Response>()) {
  stats_.round_trip_ns.reserve(1 << 16);
  stats_.host_compute_ns.reserve(1 << 16);
}

ProcessEndpoint::~ProcessEndpoint() {
  if (pid_ > 0 && chan_) {
    req_->kind = ipc::MsgKind::Stop;
    (*chan_)->req.push(*req_);
    const int64_t until = ipc::now_ns() + 200'000'000;
    int st;
    while (ipc::now_ns() < until && waitpid(pid_, &st, WNOHANG) == 0) usleep(1000);
    if (waitpid(pid_, &st, WNOHANG) == 0) kill_host();
    else pid_ = -1;
  }
  Cgroups::instance().remove(cgroup_);
}

void ProcessEndpoint::spawn() {
  char name[32];
  std::snprintf(name, sizeof name, "/crp-%d-%d", static_cast<int>(getpid()), g_channel_counter.fetch_add(1));
  chan_ = std::make_unique<ipc::SharedChannel>(ipc::SharedChannel::create(name));
  mem_high_water_ = 0;
  dead_fault_oom_ = false;

  if (!cgroup_.empty()) Cgroups::instance().remove(cgroup_);
  cgroup_.clear();
  if ((lim_.cpu_cores > 0.0 || lim_.memory_bytes > 0) && Cgroups::instance().available())
    cgroup_ = Cgroups::instance().create(std::string(name + 1), lim_);

  // Everything the child touches is prepared before fork: after fork in a
  // multi-threaded parent only async-signal-safe calls are allowed.
  const std::string procs = cgroup_.empty() ? std::string() : cgroup_ + "/cgroup.procs";
  const std::string shm_arg = name;
  const char* argv[] = {host_bin_.c_str(), "--shm", shm_arg.c_str(), "--planner", spec_.c_str(), nullptr};
  const rlim_t as_limit = static_cast<rlim_t>(lim_.memory_bytes);
  const bool use_rlimit = cgroup_.empty() && lim_.memory_bytes > 0;

  const pid_t pid = fork();
  if (pid < 0) throw std::runtime_error("fork: " + std::string(std::strerror(errno)));
  if (pid == 0) {
    if (!procs.empty()) {
      const int fd = ::open(procs.c_str(), O_WRONLY);
      if (fd >= 0) {
        (void)::write(fd, "0", 1);
        ::close(fd);
      }
    }
    if (use_rlimit) {
      struct rlimit rl{as_limit, as_limit};
      setrlimit(RLIMIT_AS, &rl);
    }
    execv(argv[0], const_cast<char* const*>(argv));
    _exit(127);
  }
  pid_ = pid;
  const int64_t until = ipc::now_ns() + 5'000'000'000LL;
  while ((*chan_)->host_ready.load(std::memory_order_acquire) == 0) {
    int st;
    if (waitpid(pid_, &st, WNOHANG) == pid_) {
      pid_ = -1;
      throw std::runtime_error("planner host exited during startup (" + host_bin_ + ")");
    }
    if (ipc::now_ns() > until) {
      kill_host();
      throw std::runtime_error("planner host did not attach within 5 s");
    }
    usleep(200);
  }
}

void ProcessEndpoint::kill_host() {
  if (pid_ <= 0) return;
  ::kill(pid_, SIGKILL);
  int st;
  waitpid(pid_, &st, 0);
  pid_ = -1;
}

bool ProcessEndpoint::reap_and_classify() {
  int st = 0;
  struct rusage ru{};
  const pid_t r = wait4(pid_, &st, WNOHANG, &ru);
  if (r != pid_) return false;
  pid_ = -1;
#if defined(__APPLE__)
  const int64_t rss = static_cast<int64_t>(ru.ru_maxrss);
#else
  const int64_t rss = static_cast<int64_t>(ru.ru_maxrss) * 1024;
#endif
  if (rss > mem_high_water_) mem_high_water_ = rss;
  const int64_t peak = Cgroups::memory_peak(cgroup_);
  if (peak > mem_high_water_) mem_high_water_ = peak;
  dead_fault_oom_ = (WIFEXITED(st) && WEXITSTATUS(st) == ipc::kHostExitOom) ||
                    (WIFSIGNALED(st) && WTERMSIG(st) == SIGKILL && Cgroups::oom_killed(cgroup_));
  return true;
}

bool ProcessEndpoint::wait_response(uint64_t seq, int64_t deadline) {
  for (;;) {
    // Wake at least every 50 ms to notice a host that died.
    const int64_t now = ipc::now_ns();
    const int64_t slice = deadline < 0 ? now + 50'000'000 : std::min(deadline, now + 50'000'000);
    if ((*chan_)->resp.wait_nonempty(slice)) {
      (*chan_)->resp.pop(*resp_);
      if (resp_->seq == seq) return true;
      continue;  // a stale response from an earlier call
    }
    if (pid_ > 0 && reap_and_classify()) return false;
    if (deadline >= 0 && ipc::now_ns() >= deadline) return false;
  }
}

void ProcessEndpoint::reset(const sdk::EpisodeContext& ctx) {
  last_ctx_ = ctx;
  if (pid_ <= 0) spawn();
  req_->kind = ipc::MsgKind::Reset;
  req_->seq = ++seq_;
  std::memcpy(&req_->ctx, &ctx, sizeof ctx);
  (*chan_)->req.push(*req_);
  if (!wait_response(seq_, ipc::now_ns() + lim_.hard_kill_ns + 5'000'000'000LL)) {
    if (pid_ > 0) kill_host();
  }
}

PlanResult ProcessEndpoint::plan(const sdk::Observation& obs, sdk::Trajectory& out, int64_t budget_ns) {
  if (pid_ <= 0) return outcome(dead_fault_oom_ ? PlanOutcome::Oom : PlanOutcome::Crashed, 0);
  req_->kind = ipc::MsgKind::Plan;
  req_->seq = ++seq_;
  std::memcpy(&req_->obs, &obs, sizeof obs);
  const int64_t t0 = ipc::now_ns();
  (*chan_)->req.push(*req_);
  const int64_t deadline = t0 + budget_ns;
  if (wait_response(seq_, deadline)) {
    const int64_t elapsed = ipc::now_ns() - t0;
    std::memcpy(&out, &resp_->traj, sizeof out);
    if (resp_->host_maxrss > mem_high_water_) mem_high_water_ = resp_->host_maxrss;
    if (elapsed <= budget_ns) {
      stats_.round_trip_ns.push_back(elapsed);
      stats_.host_compute_ns.push_back(resp_->host_compute_ns);
      return outcome(PlanOutcome::OnTime, elapsed);
    }
    return outcome(PlanOutcome::Late, elapsed);
  }
  if (pid_ <= 0) {  // died while we waited
    return outcome(dead_fault_oom_ ? PlanOutcome::Oom : PlanOutcome::Crashed, ipc::now_ns() - t0);
  }
  // Deadline passed. Record how precisely we noticed, then keep waiting for
  // the real completion time (it decides how long the planner stays busy),
  // up to the hard kill.
  stats_.deadline_overshoot_ns.push_back(ipc::now_ns() - deadline);
  if (wait_response(seq_, deadline + lim_.hard_kill_ns)) {
    if (resp_->host_maxrss > mem_high_water_) mem_high_water_ = resp_->host_maxrss;
    return outcome(PlanOutcome::Late, ipc::now_ns() - t0);
  }
  if (pid_ <= 0) {
    return outcome(dead_fault_oom_ ? PlanOutcome::Oom : PlanOutcome::Crashed, ipc::now_ns() - t0);
  }
  const int64_t elapsed = ipc::now_ns() - t0;
  kill_host();
  const int64_t peak = Cgroups::memory_peak(cgroup_);
  if (peak > mem_high_water_) mem_high_water_ = peak;
  return outcome(PlanOutcome::Timeout, elapsed);
}

}  // namespace crucible
