#include "aster/core/resources.h"

#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <thread>
#include <vector>

namespace aster {
namespace {

TEST(Resources, ReadsControlGroupFiles) {
  EXPECT_EQ(ParseCpuMax("50000 100000\n"), 1u);
  EXPECT_EQ(ParseCpuMax("250000 100000\n"), 3u);
  EXPECT_EQ(ParseCpuMax("400000\n 100000\n"), 4u);  // from two files
  EXPECT_EQ(ParseCpuMax("max 100000\n"), std::nullopt);
  EXPECT_EQ(ParseCpuMax("-1\n 100000\n"), std::nullopt);
  EXPECT_EQ(ParseCpuMax("100000 0"), std::nullopt);
  EXPECT_EQ(ParseCpuMax(""), std::nullopt);
  EXPECT_EQ(ParseMemoryMax("1468006400\n"), 1468006400u);
  EXPECT_EQ(ParseMemoryMax("max\n"), std::nullopt);
  EXPECT_EQ(ParseMemoryMax("9223372036854771712\n"), std::nullopt);
  EXPECT_EQ(ParseMemoryMax(""), std::nullopt);
  EXPECT_GE(UsableCpus(), 1u);
  EXPECT_GT(UsableMemory(), 0u);
}

class Permits : public testing::Test {
 protected:
  void SetUp() override { BuildPermit::SetBudget(1600); }
  void TearDown() override { BuildPermit::SetBudget(0); }
  std::atomic<bool> go_on_{false};
};

TEST_F(Permits, StayWithinTheBudget) {
  std::atomic<uint64_t> in_use{0}, most{0};
  std::atomic<int> done{0};
  std::vector<std::thread> threads;
  for (int t = 0; t < 8; ++t) {
    threads.emplace_back([&, t] {
      const uint64_t bytes = 300 + 200 * static_cast<uint64_t>(t % 4);
      for (int i = 0; i < 30; ++i) {
        const BuildPermit permit(bytes, go_on_);
        ASSERT_TRUE(permit.granted());
        const uint64_t now = in_use.fetch_add(bytes) + bytes;
        uint64_t before = most.load();
        while (now > before && !most.compare_exchange_weak(before, now)) {
        }
        std::this_thread::yield();
        in_use.fetch_sub(bytes);
        ++done;
      }
    });
  }
  for (std::thread& thread : threads) thread.join();
  EXPECT_EQ(done, 240);
  EXPECT_LE(most, 1600u);
}

TEST_F(Permits, OneLargeBuildRunsAndSmallOnesDoNotWait) {
  const BuildPermit large(1'000'000, go_on_);
  EXPECT_TRUE(large.granted());
  EXPECT_TRUE(BuildPermit(100, go_on_).granted());
}

TEST_F(Permits, CancelledWaitersLeaveTheLine) {
  std::atomic<bool> cancel{false};
  std::atomic<int> refused{0}, granted{0};
  std::vector<std::thread> threads;
  {
    const BuildPermit all(1600, go_on_);
    for (int i = 0; i < 3; ++i) {
      threads.emplace_back([&] {
        if (!BuildPermit(1000, cancel).granted()) ++refused;
      });
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(30));
    threads.emplace_back([&] {
      if (BuildPermit(1000, go_on_).granted()) ++granted;
    });
    std::this_thread::sleep_for(std::chrono::milliseconds(30));
    // Also those that are not first in line leave at once.
    cancel = true;
    for (int i = 0; i < 3; ++i) threads[static_cast<size_t>(i)].join();
    EXPECT_EQ(refused, 3);
    EXPECT_EQ(granted, 0);
  }
  threads.back().join();
  EXPECT_EQ(granted, 1);
}

}  // namespace
}  // namespace aster
