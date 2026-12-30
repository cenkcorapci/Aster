#pragma once

// What the machine, or the container around the process, allows it to use, and
// the gate that keeps all index builds together within the memory.

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>

namespace aster {

// CPU cores this process may use at the same time: those of the machine, or the
// quota of its control group (what a container is limited to), rounded up.
unsigned UsableCpus();

// Bytes of memory this process may use: those of the machine or the limit of
// its control group. 0 when unknown.
uint64_t UsableMemory();
// For tests: pretend that it is this much. 0 goes back to the truth.
void SetUsableMemory(uint64_t bytes);

// Contents of the files cpu.max ("50000 100000", "max 100000") and memory.max
// of a control group. Nothing when they set no limit or cannot be read.
std::optional<unsigned> ParseCpuMax(std::string_view text);
std::optional<uint64_t> ParseMemoryMax(std::string_view text);

// Permission to build an index that needs `bytes` of working memory. All
// databases of the process share one budget, an eighth of UsableMemory() but at
// least 32 MiB, or 1 GiB when the memory is unknown. A build that would exceed
// it waits, in the order of arrival, until others are done. One build may
// always run, and those of up to a sixteenth of the budget never wait. The
// permit lasts as long as the object.
class BuildPermit {
 public:
  // Returns early, without permission, once `cancel` is true.
  BuildPermit(uint64_t bytes, const std::atomic<bool>& cancel);
  ~BuildPermit();
  BuildPermit(const BuildPermit&) = delete;
  BuildPermit& operator=(const BuildPermit&) = delete;

  bool granted() const { return granted_; }

  // For tests; 0 goes back to an eighth of the memory.
  static void SetBudget(uint64_t bytes);

 private:
  uint64_t bytes_;  // counted against the budget, or 0
  // The Gate that counts bytes_; null if there is nothing to give back.
  void* gate_ = nullptr;
  bool granted_ = false;
};

}  // namespace aster
