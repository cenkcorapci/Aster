// Limits come from the control group of the container (version 2, then version
// 1) and from the system. Builds queue at a Gate with numbered tickets. On bare
// metal there are no limits to read and every build may run at once.

#include "aster/core/resources.h"

#include <algorithm>
#include <charconv>

#if !defined(ASTER_BAREMETAL)
#include <chrono>
#include <condition_variable>
#include <fstream>
#include <iterator>
#include <mutex>
#include <set>
#include <thread>

#include <pthread.h>
#include <unistd.h>
#endif

namespace aster {
namespace {

std::optional<uint64_t> ReadNumber(std::string_view* text) {
  while (!text->empty() && (text->front() == ' ' || text->front() == '\n')) {
    text->remove_prefix(1);
  }
  uint64_t value = 0;
  const auto [end, error] =
      std::from_chars(text->data(), text->data() + text->size(), value);
  if (error != std::errc()) return std::nullopt;
  text->remove_prefix(static_cast<size_t>(end - text->data()));
  return value;
}

}  // namespace

std::optional<unsigned> ParseCpuMax(std::string_view text) {
  const auto quota = ReadNumber(&text);
  if (!quota) return std::nullopt;  // "max"
  const auto period = ReadNumber(&text);
  if (!period || *period == 0) return std::nullopt;
  const uint64_t cpus = *quota / *period + (*quota % *period != 0 ? 1 : 0);
  return static_cast<unsigned>(std::clamp<uint64_t>(cpus, 1, 1u << 16));
}

std::optional<uint64_t> ParseMemoryMax(std::string_view text) {
  const auto bytes = ReadNumber(&text);
  // The older control groups write a huge number for no limit.
  if (!bytes || *bytes == 0 || *bytes >= uint64_t{1} << 60) return std::nullopt;
  return bytes;
}

#if defined(ASTER_BAREMETAL)

unsigned UsableCpus() { return 1; }
uint64_t UsableMemory() { return 0; }
void SetUsableMemory(uint64_t) {}
BuildPermit::BuildPermit(uint64_t bytes, const std::atomic<bool>&)
    : bytes_(bytes), granted_(true) {}
BuildPermit::~BuildPermit() = default;
void BuildPermit::SetBudget(uint64_t) {}

#else

namespace {

// A container sees its own control group at the root of these folders.
[[maybe_unused]] std::string ReadFile(const char* path) {
  std::ifstream in(path);
  return {std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
}

// The queue for the build budget. `mu` guards everything in it.
struct Gate {
  std::mutex mu;
  std::condition_variable changed;
  uint64_t in_use = 0;
  uint64_t next_ticket = 0;
  uint64_t serving = 0;     // ticket of the first in line
  std::set<uint64_t> left;  // tickets from there on that no longer wait
};

std::atomic<uint64_t> budget_override{0};

uint64_t Budget() {
  if (const uint64_t set = budget_override.load(); set > 0) return set;
  static const uint64_t budget = [] {
    constexpr uint64_t kLeast = uint64_t{32} << 20;
    const uint64_t memory = UsableMemory();
    return memory == 0 ? uint64_t{1} << 30 : std::max(memory / 8, kLeast);
  }();
  return budget;
}

// Never destroyed, and replaced in a forked child, where the builds that hold
// permits do not run.
std::atomic<Gate*> process_gate{nullptr};

Gate& ProcessGate() {
  if (Gate* gate = process_gate.load(std::memory_order_acquire)) return *gate;
  static const int registered =
      ::pthread_atfork(nullptr, nullptr, [] { process_gate.store(nullptr); });
  (void)registered;
  // Several threads may get here at once. One gate wins, the others are
  // deleted.
  auto* fresh = new Gate;
  Gate* current = nullptr;
  if (process_gate.compare_exchange_strong(current, fresh,
                                           std::memory_order_acq_rel)) {
    return *fresh;
  }
  delete fresh;
  return *current;
}

}  // namespace

unsigned UsableCpus() {
  static const unsigned cpus = [] {
    unsigned n = std::max(1u, std::thread::hardware_concurrency());
#if defined(__linux__)
    auto quota = ParseCpuMax(ReadFile("/sys/fs/cgroup/cpu.max"));
    if (!quota) {
      quota =
          ParseCpuMax(ReadFile("/sys/fs/cgroup/cpu/cpu.cfs_quota_us") + " " +
                      ReadFile("/sys/fs/cgroup/cpu/cpu.cfs_period_us"));
    }
    if (quota) n = std::min(n, *quota);
#endif
    return n;
  }();
  return cpus;
}

namespace {
std::atomic<uint64_t> pretended_memory{0};
}  // namespace

void SetUsableMemory(uint64_t bytes) { pretended_memory = bytes; }

uint64_t UsableMemory() {
  if (const uint64_t pretended = pretended_memory; pretended != 0) {
    return pretended;
  }
  static const uint64_t memory = [] {
    uint64_t bytes = 0;
#if defined(_SC_PHYS_PAGES)
    const long pages = ::sysconf(_SC_PHYS_PAGES);
    const long page = ::sysconf(_SC_PAGESIZE);
    if (pages > 0 && page > 0) {
      bytes = static_cast<uint64_t>(pages) * static_cast<uint64_t>(page);
    }
#endif
#if defined(__linux__)
    auto limit = ParseMemoryMax(ReadFile("/sys/fs/cgroup/memory.max"));
    if (!limit) {
      limit = ParseMemoryMax(
          ReadFile("/sys/fs/cgroup/memory/memory.limit_in_bytes"));
    }
    if (limit) bytes = bytes == 0 ? *limit : std::min(bytes, *limit);
#endif
    return bytes;
  }();
  return memory;
}

BuildPermit::BuildPermit(uint64_t bytes, const std::atomic<bool>& cancel)
    : bytes_(bytes) {
  const uint64_t budget = Budget();
  // Too small to matter: neither counted nor queued.
  if (bytes_ <= budget / 16) {
    bytes_ = 0;
    granted_ = true;
    return;
  }
  Gate& gate = ProcessGate();
  std::unique_lock lock(gate.mu);
  const uint64_t ticket = gate.next_ticket++;
  for (;;) {
    if (cancel.load()) {
      gate.left.insert(ticket);
      break;
    }
    if (gate.serving == ticket) {
      // Alone, a build may exceed the budget; otherwise it would never run.
      if (gate.in_use == 0 ||
          (gate.in_use < budget && bytes_ <= budget - gate.in_use)) {
        gate.left.insert(ticket);
        gate.in_use += bytes_;
        gate_ = &gate;
        granted_ = true;
        break;
      }
    }
    // `cancel` is not announced.
    gate.changed.wait_for(lock, std::chrono::milliseconds(20));
  }
  // Tickets can be given up out of order. The line moves on to the first one
  // that is still waiting.
  while (gate.left.erase(gate.serving) > 0) ++gate.serving;
  gate.changed.notify_all();
}

BuildPermit::~BuildPermit() {
  if (gate_ == nullptr) return;
  Gate& gate = *static_cast<Gate*>(gate_);
  std::lock_guard lock(gate.mu);
  gate.in_use -= bytes_;
  gate.changed.notify_all();
}

void BuildPermit::SetBudget(uint64_t bytes) { budget_override.store(bytes); }

#endif

}  // namespace aster
