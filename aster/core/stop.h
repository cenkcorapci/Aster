#pragma once

#include <atomic>

namespace aster {

// Lets long scans end early without a parameter in everything above them: the
// flag that this thread's search looks at. Whoever set it throws the partial
// result away. The parallel exact scan (aster/index/exact_index.cc) looks at
// it.
class ScopedStop {
 public:
  explicit ScopedStop(const std::atomic<bool>* flag) : before_(current_) {
    current_ = flag;
  }
  ~ScopedStop() { current_ = before_; }
  ScopedStop(const ScopedStop&) = delete;
  ScopedStop& operator=(const ScopedStop&) = delete;

  // Null if nobody can stop it. For handing on to other threads.
  static const std::atomic<bool>* Current() { return current_; }

 private:
  inline static thread_local const std::atomic<bool>* current_ = nullptr;
  const std::atomic<bool>* before_;
};

}  // namespace aster
