#pragma once

#include <cstddef>
#include <memory>
#include <type_traits>

namespace aster {

// Fixed set of helper threads for data-parallel loops (HNSW build, exact
// scans). The calling thread always takes part, so a loop finishes even when
// every helper is busy with somebody else's work, and a pool with no helpers
// simply runs inline. Bare-metal builds have no threads and always run inline.
class ThreadPool {
 public:
  static constexpr unsigned kNoLimit = ~0u;

  enum class Priority {
    kNormal,
    kBackground,  // helpers yield the CPU to normal threads
  };

  // Starts `helpers` threads. If the OS refuses some of them the pool keeps
  // the ones it got.
  explicit ThreadPool(unsigned helpers, Priority priority = Priority::kNormal);
  ~ThreadPool();

  ThreadPool(const ThreadPool&) = delete;
  ThreadPool& operator=(const ThreadPool&) = delete;

  unsigned helpers() const;

  // Calls fn(begin, end) for consecutive chunks of at most `grain` items
  // covering [0, n) and returns once all of them ran. Uses the caller plus at
  // most `max_helpers` pool threads. Chunks run in any order. The first
  // exception thrown by fn is rethrown here after running chunks finish;
  // chunks that had not started by then are skipped.
  template <typename Fn>
  void ParallelFor(size_t n, size_t grain, Fn&& fn,
                   unsigned max_helpers = kNoLimit) {
    using F = std::remove_reference_t<Fn>;
    Run(
        n, grain == 0 ? 1 : grain, max_helpers,
        [](void* ctx, size_t begin, size_t end) {
          (*static_cast<F*>(ctx))(begin, end);
        },
        const_cast<void*>(static_cast<const void*>(std::addressof(fn))));
  }

  // Process-wide pool for query-time work, created on first use with one
  // helper per hardware thread except the caller's.
  static ThreadPool& Shared();
  // Same, for index builds: separate threads at background priority, so a
  // build neither blocks query work nor competes with it on equal terms.
  static ThreadPool& ForBuilds();

  // Lowers the calling thread's scheduling priority to kBackground for good.
  static void EnterBackground();

  // std::thread::hardware_concurrency(), never 0. 1 on bare metal.
  static unsigned HardwareThreads();

 private:
  using ChunkFn = void (*)(void* ctx, size_t begin, size_t end);
  void Run(size_t n, size_t grain, unsigned max_helpers, ChunkFn fn, void* ctx);

  struct Impl;
  std::unique_ptr<Impl> impl_;
};

}  // namespace aster
