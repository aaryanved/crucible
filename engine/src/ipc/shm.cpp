#include <fcntl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include <cerrno>
#include <cstring>
#include <new>
#include <stdexcept>

#include "crucible/ipc.hpp"

#if defined(__linux__)
#include <linux/futex.h>
#include <sys/syscall.h>
#elif defined(__APPLE__)
#include <os/os_sync_wait_on_address.h>
#endif

namespace crucible::ipc {

int64_t now_ns() {
  timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return static_cast<int64_t>(ts.tv_sec) * 1'000'000'000 + ts.tv_nsec;
}

#if defined(__linux__)

bool futex_wait(std::atomic<uint32_t>* word, uint32_t expected, int64_t timeout_ns) {
  timespec ts, *tsp = nullptr;
  if (timeout_ns >= 0) {
    ts.tv_sec = static_cast<time_t>(timeout_ns / 1'000'000'000);
    ts.tv_nsec = static_cast<long>(timeout_ns % 1'000'000'000);
    tsp = &ts;
  }
  // Shared (not FUTEX_PRIVATE): the word lives in memory mapped by two processes.
  const long r = syscall(SYS_futex, reinterpret_cast<uint32_t*>(word), FUTEX_WAIT, expected, tsp, nullptr, 0);
  return !(r == -1 && errno == ETIMEDOUT);
}

void futex_wake_all(std::atomic<uint32_t>* word) {
  syscall(SYS_futex, reinterpret_cast<uint32_t*>(word), FUTEX_WAKE, INT32_MAX, nullptr, nullptr, 0);
}

#elif defined(__APPLE__)

bool futex_wait(std::atomic<uint32_t>* word, uint32_t expected, int64_t timeout_ns) {
  int r;
  if (timeout_ns < 0) {
    r = os_sync_wait_on_address(reinterpret_cast<void*>(word), expected, sizeof(uint32_t),
                                OS_SYNC_WAIT_ON_ADDRESS_SHARED);
  } else {
    r = os_sync_wait_on_address_with_timeout(reinterpret_cast<void*>(word), expected, sizeof(uint32_t),
                                             OS_SYNC_WAIT_ON_ADDRESS_SHARED, OS_CLOCK_MACH_ABSOLUTE_TIME,
                                             static_cast<uint64_t>(timeout_ns > 0 ? timeout_ns : 1));
  }
  return !(r < 0 && errno == ETIMEDOUT);
}

void futex_wake_all(std::atomic<uint32_t>* word) {
  os_sync_wake_by_address_all(reinterpret_cast<void*>(word), sizeof(uint32_t), OS_SYNC_WAKE_BY_ADDRESS_SHARED);
}

#else
#error "unsupported platform"
#endif

SharedChannel SharedChannel::create(const std::string& name) {
  shm_unlink(name.c_str());
  const int fd = shm_open(name.c_str(), O_CREAT | O_EXCL | O_RDWR, 0600);
  if (fd < 0) throw std::runtime_error("shm_open(" + name + "): " + std::strerror(errno));
  if (ftruncate(fd, static_cast<off_t>(sizeof(Channel))) != 0) {
    close(fd);
    throw std::runtime_error("ftruncate: " + std::string(std::strerror(errno)));
  }
  void* p = mmap(nullptr, sizeof(Channel), PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
  close(fd);
  if (p == MAP_FAILED) throw std::runtime_error("mmap: " + std::string(std::strerror(errno)));
  auto* ch = new (p) Channel;
  ch->magic = kShmMagic;
  ch->abi = sdk::kAbiVersion;
  ch->host_ready.store(0);
  ch->req.init();
  ch->resp.init();
  return SharedChannel(ch, name, true);
}

SharedChannel SharedChannel::attach(const std::string& name) {
  const int fd = shm_open(name.c_str(), O_RDWR, 0600);
  if (fd < 0) throw std::runtime_error("shm_open(" + name + "): " + std::strerror(errno));
  void* p = mmap(nullptr, sizeof(Channel), PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
  close(fd);
  if (p == MAP_FAILED) throw std::runtime_error("mmap: " + std::string(std::strerror(errno)));
  auto* ch = static_cast<Channel*>(p);
  if (ch->magic != kShmMagic || ch->abi != sdk::kAbiVersion) {
    munmap(p, sizeof(Channel));
    throw std::runtime_error("planner ABI mismatch on " + name);
  }
  return SharedChannel(ch, name, false);
}

SharedChannel::SharedChannel(SharedChannel&& o) noexcept : ch_(o.ch_), name_(std::move(o.name_)), owner_(o.owner_) {
  o.ch_ = nullptr;
  o.owner_ = false;
}

SharedChannel::~SharedChannel() {
  if (ch_) munmap(ch_, sizeof(Channel));
  if (owner_) shm_unlink(name_.c_str());
}

}  // namespace crucible::ipc
