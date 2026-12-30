// Every ParallelFor() puts a Job into the queue of its pool. The caller and the
// helpers that join take chunks from a shared counter until none are left.

#include "aster/core/thread_pool.h"

#include "aster/core/resources.h"

#include <algorithm>

#if !defined(ASTER_BAREMETAL)
#include <atomic>
#include <condition_variable>
#include <deque>
#include <exception>
#include <mutex>
#include <system_error>
#include <thread>
#include <vector>

#include <pthread.h>
#if defined(__linux__)
#include <sys/resource.h>
#include <sys/syscall.h>
#include <unistd.h>
#elif defined(__APPLE__)
#include <pthread/qos.h>
#endif
#endif

namespace aster {

#if defined(ASTER_BAREMETAL)

struct ThreadPool::Impl {};
ThreadPool::ThreadPool(unsigned, Priority) {}
ThreadPool::~ThreadPool() = default;
unsigned ThreadPool::helpers() const { return 0; }
unsigned ThreadPool::HardwareThreads() { return 1; }
void ThreadPool::EnterBackground() {}

ThreadPool& ThreadPool::Shared() {
  static ThreadPool pool(0);
  return pool;
}
ThreadPool& ThreadPool::ForBuilds() { return Shared(); }

void ThreadPool::Run(size_t n, size_t grain, unsigned, ChunkFn fn, void* ctx) {
  for (size_t begin = 0; begin < n; begin += grain) {
    fn(ctx, begin, std::min(n, begin + grain));
  }
}

#else

namespace {

// One ParallelFor call. Lives on the caller's stack: helpers may only touch it
// between joining (under the pool mutex) and leaving (under the pool mutex),
// and the caller does not return before `running` is back to zero.
struct Job {
  void (*fn)(void*, size_t, size_t) = nullptr;
  void* ctx = nullptr;
  size_t n = 0;
  size_t grain = 1;
  // Begin of the next chunk nobody has taken. Goes past n at the end.
  std::atomic<size_t> next{0};
  // Guarded by the pool mutex.
  // How many more helpers may join, and how many are inside.
  unsigned open_slots = 0;
  unsigned running = 0;
  std::exception_ptr error;
  std::condition_variable done;

  void RunChunks() {
    for (;;) {
      const size_t begin = next.fetch_add(grain, std::memory_order_relaxed);
      if (begin >= n) return;
      fn(ctx, begin, std::min(n, begin + grain));
    }
  }
};

}  // namespace

struct ThreadPool::Impl {
  std::mutex mu;
  std::condition_variable work;
  std::deque<Job*> jobs;  // jobs that still accept helpers
  bool stop = false;
  std::vector<std::thread> threads;

  // Keeps the first error, and moves `next` to the end so that nobody starts
  // another chunk. Under `mu`.
  void Leave(Job& job, std::exception_ptr error) {
    if (error) {
      if (!job.error) job.error = error;
      job.next.store(job.n, std::memory_order_relaxed);
    }
  }

  void WorkerLoop() {
    std::unique_lock lock(mu);
    for (;;) {
      work.wait(lock, [this] { return stop || !jobs.empty(); });
      if (stop) return;
      Job& job = *jobs.front();
      if (--job.open_slots == 0) jobs.pop_front();
      ++job.running;
      lock.unlock();
      std::exception_ptr error;
      try {
        job.RunChunks();
      } catch (...) {
        error = std::current_exception();
      }
      lock.lock();
      Leave(job, error);
      // Under the mutex: the caller cannot return and destroy the job before
      // this thread has let go of it.
      if (--job.running == 0) job.done.notify_one();
    }
  }
};

ThreadPool::ThreadPool(unsigned helpers, Priority priority)
    : impl_(std::make_unique<Impl>()) {
  impl_->threads.reserve(helpers);
  for (unsigned i = 0; i < helpers; ++i) {
    try {
      impl_->threads.emplace_back([impl = impl_.get(), priority] {
        if (priority == Priority::kBackground) EnterBackground();
        impl->WorkerLoop();
      });
    } catch (const std::system_error&) {
      break;
    }
  }
}

ThreadPool::~ThreadPool() {
  {
    std::lock_guard lock(impl_->mu);
    impl_->stop = true;
  }
  impl_->work.notify_all();
  for (auto& t : impl_->threads) t.join();
}

unsigned ThreadPool::helpers() const {
  return static_cast<unsigned>(impl_->threads.size());
}

unsigned ThreadPool::HardwareThreads() { return UsableCpus(); }

namespace {

// Never destroyed: a detached caller may still be inside ParallelFor while
// static destructors run.
std::atomic<ThreadPool*> shared_pool{nullptr};
std::atomic<ThreadPool*> build_pool{nullptr};

ThreadPool& ProcessPool(std::atomic<ThreadPool*>& slot,
                        ThreadPool::Priority priority) {
  if (ThreadPool* pool = slot.load(std::memory_order_acquire)) return *pool;
  // A forked child inherits the pools without their threads, and possibly with
  // a locked mutex. It has to start over with new ones.
  static const int registered = ::pthread_atfork(nullptr, nullptr, [] {
    shared_pool.store(nullptr);
    build_pool.store(nullptr);
  });
  (void)registered;
  auto fresh =
      std::make_unique<ThreadPool>(ThreadPool::HardwareThreads() - 1, priority);
  ThreadPool* current = nullptr;
  if (slot.compare_exchange_strong(current, fresh.get(),
                                   std::memory_order_acq_rel)) {
    return *fresh.release();
  }
  return *current;
}

}  // namespace

ThreadPool& ThreadPool::Shared() {
  return ProcessPool(shared_pool, Priority::kNormal);
}

ThreadPool& ThreadPool::ForBuilds() {
  return ProcessPool(build_pool, Priority::kBackground);
}

void ThreadPool::EnterBackground() {
#if defined(__linux__)
  // On Linux the nice value belongs to the thread, not the process.
  (void)::setpriority(PRIO_PROCESS, static_cast<id_t>(::syscall(SYS_gettid)),
                      10);
#elif defined(__APPLE__)
  (void)::pthread_set_qos_class_self_np(QOS_CLASS_UTILITY, 0);
#endif
}

void ThreadPool::Run(size_t n, size_t grain, unsigned max_helpers, ChunkFn fn,
                     void* ctx) {
  if (n == 0) return;
  const size_t chunks = (n - 1) / grain + 1;
  // The caller takes a chunk itself, so one helper fewer than chunks.
  const unsigned want = static_cast<unsigned>(
      std::min<size_t>({chunks - 1, max_helpers, impl_->threads.size()}));
  if (want == 0) {
    for (size_t begin = 0; begin < n; begin += grain) {
      fn(ctx, begin, std::min(n, begin + grain));
    }
    return;
  }

  Job job;
  job.fn = fn;
  job.ctx = ctx;
  job.n = n;
  job.grain = grain;
  job.open_slots = want;
  {
    std::lock_guard lock(impl_->mu);
    impl_->jobs.push_back(&job);
  }
  if (want >= impl_->threads.size()) {
    impl_->work.notify_all();
  } else {
    for (unsigned i = 0; i < want; ++i) impl_->work.notify_one();
  }

  std::exception_ptr error;
  try {
    job.RunChunks();
  } catch (...) {
    error = std::current_exception();
  }

  std::unique_lock lock(impl_->mu);
  impl_->Leave(job, error);
  // No chunk is left, so late helpers would find nothing to do.
  auto it = std::find(impl_->jobs.begin(), impl_->jobs.end(), &job);
  if (it != impl_->jobs.end()) impl_->jobs.erase(it);
  job.done.wait(lock, [&job] { return job.running == 0; });
  if (job.error) std::rethrow_exception(job.error);
}

#endif  // ASTER_BAREMETAL

}  // namespace aster
