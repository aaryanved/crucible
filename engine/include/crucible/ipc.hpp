// Engine <-> planner IPC over POSIX shared memory.
//
// One shared region holds two single-producer single-consumer rings: the
// engine produces requests and consumes responses; the planner host does the
// opposite. Each ring has a 32-bit signal word the consumer sleeps on with a
// futex (Linux) or os_sync_wait_on_address (macOS), after a short spin.
// Messages are the fixed-size SDK structs, so nothing is serialised.
#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <string>

#include "crucible/planner_sdk.hpp"

namespace crucible::ipc {

// Block until *word != expected or the timeout passes. timeout_ns < 0 waits
// forever. Returns false on timeout. Spurious wakeups are possible.
bool futex_wait(std::atomic<uint32_t>* word, uint32_t expected, int64_t timeout_ns);
void futex_wake_all(std::atomic<uint32_t>* word);

int64_t now_ns();  // CLOCK_MONOTONIC

template <typename T, uint32_t Cap>
struct SpscRing {
  static_assert((Cap & (Cap - 1)) == 0, "capacity must be a power of two");
  static_assert(std::is_trivially_copyable_v<T>);
  alignas(64) std::atomic<uint64_t> head;   // next slot to write (producer)
  alignas(64) std::atomic<uint64_t> tail;   // next slot to read (consumer)
  alignas(64) std::atomic<uint32_t> signal; // bumped after every push
  alignas(64) T slots[Cap];

  void init() {
    head.store(0, std::memory_order_relaxed);
    tail.store(0, std::memory_order_relaxed);
    signal.store(0, std::memory_order_relaxed);
  }
  bool push(const T& v) {
    const uint64_t h = head.load(std::memory_order_relaxed);
    if (h - tail.load(std::memory_order_acquire) >= Cap) return false;
    std::memcpy(&slots[h & (Cap - 1)], &v, sizeof(T));
    head.store(h + 1, std::memory_order_release);
    signal.fetch_add(1, std::memory_order_release);
    futex_wake_all(&signal);
    return true;
  }
  bool pop(T& out) {
    const uint64_t t = tail.load(std::memory_order_relaxed);
    if (t == head.load(std::memory_order_acquire)) return false;
    std::memcpy(&out, &slots[t & (Cap - 1)], sizeof(T));
    tail.store(t + 1, std::memory_order_release);
    return true;
  }
  bool empty() const { return tail.load(std::memory_order_acquire) == head.load(std::memory_order_acquire); }
  // Wait until an item is available or the deadline (absolute now_ns())
  // passes; deadline < 0 waits forever. Spins for `spin_ns` first.
  // The last kDeadlineSpinNs before a deadline are spun rather than slept:
  // kernel timed waits can fire late (timer coalescing adds ~1-2 ms on
  // macOS), and the deadline decision must be precise.
  static constexpr int64_t kDeadlineSpinNs = 2'000'000;
  bool wait_nonempty(int64_t deadline, int64_t spin_ns = 20'000) {
    const int64_t spin_until = now_ns() + spin_ns;
    while (empty()) {
      const int64_t now = now_ns();
      if (deadline >= 0 && now >= deadline) return false;
      if (now < spin_until) continue;
      if (deadline >= 0 && deadline - now <= kDeadlineSpinNs) continue;
      const uint32_t seen = signal.load(std::memory_order_acquire);
      if (!empty()) break;
      futex_wait(&signal, seen, deadline < 0 ? -1 : deadline - now - kDeadlineSpinNs);
    }
    return true;
  }
};

enum class MsgKind : uint32_t { Reset = 1, Plan = 2, Stop = 3 };

struct Request {
  MsgKind kind;
  uint32_t _pad;
  uint64_t seq;
  sdk::EpisodeContext ctx;  // Reset
  sdk::Observation obs;     // Plan
};

struct Response {
  MsgKind kind;
  int32_t status;           // 0 ok
  uint64_t seq;
  int64_t host_compute_ns;  // time inside Planner::plan, measured by the host
  int64_t host_maxrss;      // host peak resident set, bytes
  sdk::Trajectory traj;
};

inline constexpr uint32_t kShmMagic = 0x43524950;  // "CRIP"
inline constexpr int kHostExitOom = 86;             // host exit code after std::bad_alloc

struct Channel {
  uint32_t magic;
  uint32_t abi;
  std::atomic<uint32_t> host_ready;  // set by the host once attached
  SpscRing<Request, 2> req;
  SpscRing<Response, 2> resp;
};

// A mapped shared-memory Channel. The creator unlinks the name on destruction.
class SharedChannel {
 public:
  static SharedChannel create(const std::string& name);
  static SharedChannel attach(const std::string& name);
  SharedChannel(SharedChannel&& o) noexcept;
  SharedChannel& operator=(SharedChannel&&) = delete;
  SharedChannel(const SharedChannel&) = delete;
  ~SharedChannel();
  Channel* operator->() const { return ch_; }
  Channel* get() const { return ch_; }
  const std::string& name() const { return name_; }

 private:
  SharedChannel(Channel* ch, std::string name, bool owner) : ch_(ch), name_(std::move(name)), owner_(owner) {}
  Channel* ch_ = nullptr;
  std::string name_;
  bool owner_ = false;
};

}  // namespace crucible::ipc
