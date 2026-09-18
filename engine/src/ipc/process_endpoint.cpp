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
#include <vector>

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

// Run a command to completion, returning its exit code and stdout.
int run_cmd(const std::vector<std::string>& args, std::string* out = nullptr) {
  int pipefd[2];
  if (pipe(pipefd) != 0) return -1;
  std::vector<const char*> argv;
  for (auto& a : args) argv.push_back(a.c_str());
  argv.push_back(nullptr);
  const pid_t pid = fork();
  if (pid == 0) {
    dup2(pipefd[1], 1);
    const int devnull = ::open("/dev/null", O_WRONLY);
    if (devnull >= 0) dup2(devnull, 2);
    ::close(pipefd[0]);
    execvp(argv[0], const_cast<char* const*>(argv.data()));
    _exit(127);
  }
  ::close(pipefd[1]);
  char buf[4096];
  ssize_t n;
  while ((n = ::read(pipefd[0], buf, sizeof buf)) > 0)
    if (out) out->append(buf, static_cast<size_t>(n));
  ::close(pipefd[0]);
  int st = 0;
  waitpid(pid, &st, 0);
  return WIFEXITED(st) ? WEXITSTATUS(st) : -1;
}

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
  if (!container_.empty()) run_cmd({"docker", "rm", "-f", container_});
  Cgroups::instance().remove(cgroup_);
}

void ProcessEndpoint::spawn() {
  char name[32];
  std::snprintf(name, sizeof name, "/crp-%d-%d", static_cast<int>(getpid()), g_channel_counter.fetch_add(1));
  chan_ = std::make_unique<ipc::SharedChannel>(ipc::SharedChannel::create(name));
  mem_high_water_ = 0;
  dead_fault_oom_ = false;

  if (!lim_.container_image.empty()) {
    spawn_container(name);
    return;
  }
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

void ProcessEndpoint::spawn_container(const std::string& shm_name) {
#if !defined(__linux__)
  (void)shm_name;
  throw std::runtime_error("container isolation needs a Linux engine host");
#else
  static std::atomic<int> uid_counter{0};
  planner_uid_ = 100000 + uid_counter.fetch_add(1) % 50000;
  // Only this planner's uid may open its channel.
  const std::string shm_path = "/dev/shm" + shm_name;
  if (chown(shm_path.c_str(), static_cast<uid_t>(planner_uid_), static_cast<gid_t>(planner_uid_)) != 0)
    throw std::runtime_error("chown " + shm_path + ": " + std::strerror(errno));
  container_ = std::string("crucible-planner") + std::string(shm_name).substr(4);
  const std::string uid = std::to_string(planner_uid_);
  std::vector<std::string> args = {
      "docker", "run", "--name", container_, "--network", "none", "--read-only", "--cap-drop", "ALL",
      "--security-opt", "no-new-privileges", "--pids-limit", std::to_string(lim_.pids_limit),
      "--user", uid + ":" + uid, "--tmpfs", "/tmp:size=16m,mode=1777", "--log-driver", "none"};
  if (!lim_.seccomp_profile.empty()) {
    args.push_back("--security-opt");
    args.push_back("seccomp=" + lim_.seccomp_profile);
  }
  if (lim_.cpu_cores > 0.0) {
    char c[32];
    std::snprintf(c, sizeof c, "%.3f", lim_.cpu_cores);
    args.push_back("--cpus");
    args.push_back(c);
  }
  if (lim_.memory_bytes > 0) {
    args.push_back("--memory");
    args.push_back(std::to_string(lim_.memory_bytes));
    args.push_back("--memory-swap");
    args.push_back(std::to_string(lim_.memory_bytes));
  }
  // When the engine itself runs in a container (the worker deployment), the
  // planner joins its IPC namespace and sees its volumes read-only, so paths
  // are identical on both sides. On a bare Linux host, bind the one channel
  // and the pack directory instead.
  if (const char* eng = std::getenv("CRUCIBLE_ENGINE_CONTAINER")) {
    args.push_back("--ipc=container:" + std::string(eng));
    args.push_back("--volumes-from");
    args.push_back(std::string(eng) + ":ro");
  } else {
    args.push_back("-v");
    args.push_back(shm_path + ":" + shm_path);
    if (!mount_dir_.empty()) {
      args.push_back("-v");
      args.push_back(mount_dir_ + ":" + mount_dir_ + ":ro");
    }
  }
  args.push_back(lim_.container_image);
  args.push_back("crucible-planner-host");
  args.push_back("--shm");
  args.push_back(shm_name);
  args.push_back("--planner");
  args.push_back(spec_);
  std::vector<const char*> argv;
  for (auto& a : args) argv.push_back(a.c_str());
  argv.push_back(nullptr);
  const pid_t pid = fork();
  if (pid < 0) throw std::runtime_error("fork: " + std::string(std::strerror(errno)));
  if (pid == 0) {
    const int devnull = ::open("/dev/null", O_WRONLY);
    if (devnull >= 0) { dup2(devnull, 1); dup2(devnull, 2); }
    execvp(argv[0], const_cast<char* const*>(argv.data()));
    _exit(127);
  }
  pid_ = pid;
  const int64_t until = ipc::now_ns() + 30'000'000'000LL;
  while ((*chan_)->host_ready.load(std::memory_order_acquire) == 0) {
    int st;
    if (waitpid(pid_, &st, WNOHANG) == pid_) {
      pid_ = -1;
      run_cmd({"docker", "rm", "-f", container_});
      throw std::runtime_error("planner container exited during startup (" + lim_.container_image + ")");
    }
    if (ipc::now_ns() > until) {
      kill_host();
      throw std::runtime_error("planner container did not attach within 30 s");
    }
    usleep(1000);
  }
#endif
}

void ProcessEndpoint::kill_host() {
  if (pid_ <= 0) return;
  if (!container_.empty()) {
    // Killing the docker client does not stop the container; kill it by name.
    run_cmd({"docker", "kill", container_});
    int st;
    waitpid(pid_, &st, 0);
    run_cmd({"docker", "rm", "-f", container_});
    pid_ = -1;
    return;
  }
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
  if (!container_.empty()) {
    // The docker client exits with the container's status; the kernel OOM
    // killer is reported by the daemon.
    std::string oom;
    run_cmd({"docker", "inspect", "-f", "{{.State.OOMKilled}}", container_}, &oom);
    dead_fault_oom_ = oom.rfind("true", 0) == 0 || (WIFEXITED(st) && WEXITSTATUS(st) == ipc::kHostExitOom);
    run_cmd({"docker", "rm", "-f", container_});
    return true;
  }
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
  rtt_mark_ = stats_.overhead_ns.size();
  if (!lim_.container_image.empty()) {
    // The sandbox sees only the directory holding this scenario's pack.
    std::string pack(ctx.pack_path);
    const size_t slash = pack.rfind('/');
    const std::string dir = slash == std::string::npos ? "." : pack.substr(0, slash);
    char real[4096];
    const std::string abs = realpath(dir.c_str(), real) ? std::string(real) : dir;
    if (abs != mount_dir_ && pid_ > 0) kill_host();
    mount_dir_ = abs;
  }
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
      stats_.overhead_ns.push_back(elapsed - resp_->host_compute_ns);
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
