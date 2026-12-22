#include <gtest/gtest.h>

#include <atomic>
#include <stdexcept>
#include <string>
#include <vector>

#include "aster/core/crc32.h"
#include "aster/core/thread_pool.h"

namespace aster {
namespace {

TEST(Crc32, KnownVectorAndEmpty) {
  EXPECT_EQ(Crc32("", 0), 0u);
  const char kCheck[] = "123456789";
  EXPECT_EQ(Crc32(kCheck, 9), 0xCBF43926u);
}

TEST(Crc32, ExtendMatchesOneShot) {
  const std::string data(300, 'x');
  const uint32_t whole = Crc32(data.data(), data.size());
  uint32_t part = 0;
  for (size_t i = 0; i < data.size(); i += 17) {
    const size_t n = std::min<size_t>(17, data.size() - i);
    part = Crc32Extend(part, data.data() + i, n);
  }
  EXPECT_EQ(part, whole);
  EXPECT_NE(Crc32("aster", 5), Crc32("Aster", 5));
}

TEST(ThreadPool, ParallelForCoversEveryIndex) {
  ThreadPool pool(3);
  EXPECT_EQ(pool.helpers(), 3u);
  constexpr size_t kN = 1000;
  std::vector<std::atomic<int>> hits(kN);
  pool.ParallelFor(kN, 16, [&](size_t begin, size_t end) {
    for (size_t i = begin; i < end; ++i) hits[i].fetch_add(1);
  });
  for (size_t i = 0; i < kN; ++i) EXPECT_EQ(hits[i].load(), 1);
}

TEST(ThreadPool, ZeroItemsAndInlinePool) {
  ThreadPool pool(0);
  EXPECT_EQ(pool.helpers(), 0u);
  int calls = 0;
  pool.ParallelFor(0, 4, [&](size_t, size_t) { ++calls; });
  EXPECT_EQ(calls, 0);
  pool.ParallelFor(5, 0, [&](size_t begin, size_t end) {
    EXPECT_EQ(end, begin + 1);
    ++calls;
  });
  EXPECT_EQ(calls, 5);
}

TEST(ThreadPool, RethrowsTheFirstException) {
  ThreadPool pool(2);
  EXPECT_THROW(pool.ParallelFor(64, 4,
                                [](size_t begin, size_t) {
                                  if (begin == 0) throw std::runtime_error("x");
                                }),
               std::runtime_error);
}

TEST(ThreadPool, SharedPoolsAreUsable) {
  EXPECT_GE(ThreadPool::HardwareThreads(), 1u);
  std::atomic<int> sum{0};
  ThreadPool::Shared().ParallelFor(100, 10, [&](size_t begin, size_t end) {
    sum.fetch_add(static_cast<int>(end - begin));
  });
  EXPECT_EQ(sum.load(), 100);
  ThreadPool::ForBuilds().ParallelFor(8, 2, [&](size_t, size_t) {});
}

}  // namespace
}  // namespace aster
