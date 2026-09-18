// crucible-planner-host: runs one planner in its own process, serving
// requests from the engine over the shared-memory channel.
//
//   crucible-planner-host --shm /name --planner SPEC
#include <signal.h>
#include <sys/resource.h>
#include <unistd.h>

#if defined(__linux__)
#include <sys/prctl.h>
#endif

#include <cstdio>
#include <cstring>
#include <new>
#include <string>

#include "crucible/ipc.hpp"
#include "registry.hpp"

using namespace crucible;

namespace {

int64_t maxrss_bytes() {
  struct rusage ru{};
  getrusage(RUSAGE_SELF, &ru);
#if defined(__APPLE__)
  return static_cast<int64_t>(ru.ru_maxrss);
#else
  return static_cast<int64_t>(ru.ru_maxrss) * 1024;
#endif
}

int serve(const std::string& shm, const std::string& spec) {
  ipc::SharedChannel chan = ipc::SharedChannel::attach(shm);
  auto planner = planners::make_planner(spec);
  auto req = std::make_unique<ipc::Request>();
  auto resp = std::make_unique<ipc::Response>();
  const pid_t parent = getppid();
  chan->host_ready.store(1, std::memory_order_release);
  for (;;) {
    // Wake once a second to exit if the engine is gone.
    if (!chan->req.wait_nonempty(ipc::now_ns() + 1'000'000'000LL)) {
      if (getppid() != parent) return 0;
      continue;
    }
    chan->req.pop(*req);
    resp->kind = req->kind;
    resp->seq = req->seq;
    resp->status = 0;
    resp->host_compute_ns = 0;
    switch (req->kind) {
      case ipc::MsgKind::Stop:
        return 0;
      case ipc::MsgKind::Reset:
        try {
          planner->reset(req->ctx);
        } catch (const std::bad_alloc&) {
          throw;
        } catch (const std::exception& e) {
          std::fprintf(stderr, "planner reset failed: %s\n", e.what());
          resp->status = 1;
        }
        break;
      case ipc::MsgKind::Plan: {
        const int64_t t0 = ipc::now_ns();
        resp->traj.num_points = 0;
        planner->plan(req->obs, resp->traj);
        resp->host_compute_ns = ipc::now_ns() - t0;
        break;
      }
    }
    resp->host_maxrss = maxrss_bytes();
    chan->resp.push(*resp);
  }
}

}  // namespace

int main(int argc, char** argv) {
#if defined(__linux__)
  prctl(PR_SET_PDEATHSIG, SIGKILL);
#endif
  std::string shm, spec;
  for (int i = 1; i + 1 < argc; ++i) {
    if (!std::strcmp(argv[i], "--shm")) shm = argv[++i];
    else if (!std::strcmp(argv[i], "--planner")) spec = argv[++i];
  }
  if (shm.empty() || spec.empty()) {
    std::fprintf(stderr, "usage: crucible-planner-host --shm NAME --planner SPEC\n");
    return 2;
  }
  try {
    return serve(shm, spec);
  } catch (const std::bad_alloc&) {
    _exit(ipc::kHostExitOom);
  } catch (const std::exception& e) {
    std::fprintf(stderr, "planner host: %s\n", e.what());
    return 1;
  }
}
