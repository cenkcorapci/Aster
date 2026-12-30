#include <gtest/gtest.h>

#include <sys/stat.h>

#include <cstdio>
#include <filesystem>
#include <fstream>
#include <string>

#include "aster/platform/mapped_file.h"
#include "aster/platform/memory_storage.h"
#include "aster/platform/posix_storage.h"
#include "aster/platform/s3_fake.h"
#include "aster/platform/s3_storage.h"

namespace aster {
namespace {

TEST(MappedFile, RangesAndHintsStayInside) {
  const std::string path = ::testing::TempDir() + "/aster_mapped";
  const std::string text(10000, 'x');
  std::ofstream(path, std::ios::binary) << text;
  auto opened = MappedFile::Open(path);
  ASSERT_TRUE(opened.ok()) << opened.status().message();
  const MappedFile& file = *opened.value();
  EXPECT_EQ(file.view(), text);
  EXPECT_EQ(file.slice(9990, 10).size(), 10u);
  EXPECT_TRUE(file.slice(9990, 11).empty());
  EXPECT_TRUE(file.slice(10001, 0).empty());
  EXPECT_TRUE(file.slice(5, SIZE_MAX).empty());
  for (const auto& [offset, length] : {std::pair<size_t, size_t>{0, 10000},
                                       {5000, 5000},
                                       {5000, 5001},
                                       {20000, 1},
                                       {1, SIZE_MAX},
                                       {0, 0}}) {
    file.AdviseRandom(offset, length);
    file.AdviseSequential(offset, length);
    file.Prefault(offset, length);
  }
  // The view outlives the name.
  std::remove(path.c_str());
  EXPECT_EQ(file.view(), text);
  EXPECT_FALSE(MappedFile::Open(path).ok());

  std::ofstream(path, std::ios::binary).flush();
  auto empty = MappedFile::Open(path);
  ASSERT_TRUE(empty.ok());
  EXPECT_EQ(empty.value()->size(), 0u);
  EXPECT_TRUE(empty.value()->slice(0, 1).empty());
  empty.value()->Prefault(0, 1);
  std::remove(path.c_str());
}

TEST(MemoryStorage, PutGetListRemove) {
  MemoryStorage store;
  ASSERT_TRUE(store.Put("a/x", "one").ok());
  ASSERT_TRUE(store.Put("a/y", "two").ok());
  ASSERT_TRUE(store.Put("b/z", "three").ok());
  EXPECT_TRUE(store.Exists("a/x"));
  auto got = store.Read("a/x");
  ASSERT_TRUE(got.ok());
  EXPECT_EQ(got.value(), "one");
  auto listed = store.List("a/");
  ASSERT_TRUE(listed.ok());
  EXPECT_EQ(listed.value().size(), 2u);
  ASSERT_TRUE(store.Remove("a/x").ok());
  EXPECT_FALSE(store.Exists("a/x"));
}

TEST(MemoryStorage, MissingReadAndRemove) {
  MemoryStorage store;
  EXPECT_FALSE(store.Exists("nope"));
  auto got = store.Read("nope");
  ASSERT_FALSE(got.ok());
  EXPECT_EQ(got.status().code(), StatusCode::kNotFound);
  auto rm = store.Remove("nope");
  EXPECT_FALSE(rm.ok());
  EXPECT_EQ(rm.code(), StatusCode::kNotFound);
}

TEST(MemoryStorage, OverwriteAndEmptyList) {
  MemoryStorage store;
  ASSERT_TRUE(store.Put("k", "v1").ok());
  ASSERT_TRUE(store.Put("k", "v2").ok());
  EXPECT_EQ(store.Read("k").value(), "v2");
  auto listed = store.List("zzz");
  ASSERT_TRUE(listed.ok());
  EXPECT_TRUE(listed.value().empty());
}

TEST(PosixStorage, PutGetRoundTrip) {
  const std::string root = ::testing::TempDir() + "/aster_posix_root";
  ::mkdir(root.c_str(), 0755);
  PosixStorage store(root);
  ASSERT_TRUE(store.Put("segments/seg1.ast", "payload").ok());
  EXPECT_TRUE(store.Exists("segments/seg1.ast"));
  auto got = store.Read("segments/seg1.ast");
  ASSERT_TRUE(got.ok());
  EXPECT_EQ(got.value(), "payload");
  ASSERT_TRUE(store.Remove("segments/seg1.ast").ok());
}

TEST(PosixStorage, MissingAndListAndOverwrite) {
  const std::string root = ::testing::TempDir() + "/aster_posix_root2";
  ::mkdir(root.c_str(), 0755);
  PosixStorage store(root);
  EXPECT_FALSE(store.Exists("missing"));
  EXPECT_FALSE(store.Read("missing").ok());
  EXPECT_FALSE(store.Remove("missing").ok());

  ASSERT_TRUE(store.Put("a.dat", "1").ok());
  ASSERT_TRUE(store.Put("a.dat", "2").ok());
  EXPECT_EQ(store.Read("a.dat").value(), "2");
  ASSERT_TRUE(store.Put("b.dat", "b").ok());
  auto listed = store.List("a");
  ASSERT_TRUE(listed.ok());
  ASSERT_EQ(listed.value().size(), 1u);
  EXPECT_EQ(listed.value()[0], "a.dat");
}

TEST(PosixStorage, ListsBelowDirectories) {
  const std::string root = ::testing::TempDir() + "/aster_posix_nested";
  std::filesystem::remove_all(root);
  ::mkdir(root.c_str(), 0755);
  PosixStorage store(root);
  for (const char* name : {"dir/y", "dir/x", "dir/sub/z", "other"}) {
    ASSERT_TRUE(store.Put(name, "1").ok());
  }
  // What a crash leaves of an unfinished Put().
  std::ofstream(root + "/dir/w.aster-tmp") << "half";
  using Names = std::vector<std::string>;
  EXPECT_EQ(store.List("dir/").value(), (Names{"dir/sub/z", "dir/x", "dir/y"}));
  EXPECT_EQ(store.List("").value(),
            (Names{"dir/sub/z", "dir/x", "dir/y", "other"}));
  EXPECT_FALSE(store.Put("a.aster-tmp", "1").ok());
}

TEST(S3Storage, RefusesHttps) {
  S3Config cfg;
  cfg.endpoint = "https://127.0.0.1:1";
  cfg.bucket = "b";
  S3Storage store(cfg);
  const Status st = store.Put("a", "1");
  EXPECT_EQ(st.code(), StatusCode::kInvalidArgument);
  EXPECT_NE(st.message().find("https"), std::string::npos) << st.message();
}

TEST(PosixStorage, TrailingSlashRoot) {
  const std::string root = ::testing::TempDir() + "/aster_posix_slash/";
  ::mkdir(root.c_str(), 0755);
  PosixStorage store(root);
  ASSERT_TRUE(store.Put("x", "y").ok());
  EXPECT_TRUE(store.Exists("x"));
}

TEST(PosixStorage, RejectsPathTraversal) {
  const std::string root = ::testing::TempDir() + "/aster_posix_trav";
  ::mkdir(root.c_str(), 0755);
  PosixStorage store(root);
  EXPECT_FALSE(store.Put("../escape", "x").ok());
  EXPECT_FALSE(store.Put("a/../../etc/passwd", "x").ok());
  EXPECT_FALSE(store.Put("/etc/passwd", "x").ok());
  EXPECT_FALSE(store.Exists("../escape"));
  EXPECT_FALSE(store.Read("../escape").ok());
  EXPECT_FALSE(store.Remove("foo/../bar").ok());
  ASSERT_TRUE(store.Put("safe/nested.dat", "ok").ok());
  EXPECT_EQ(store.Read("safe/nested.dat").value(), "ok");
}

TEST(S3Storage, ListsAllPagesAndSpecialNames) {
  FakeS3Server::Options opt;
  opt.max_list_keys = 2;
  FakeS3Server fake(opt);
  ASSERT_TRUE(fake.Start().ok());
  S3Config cfg;
  cfg.endpoint = fake.endpoint();
  cfg.bucket = fake.bucket();
  cfg.path_style = true;
  S3Storage store(cfg);
  const std::vector<std::string> keys = {"p/1", "p/2 & <b>", "p/3", "p/4",
                                         "p/5"};
  for (const std::string& key : keys) ASSERT_TRUE(store.Put(key, "x").ok());
  const auto listed = store.List("p/");
  ASSERT_TRUE(listed.ok()) << listed.status().message();
  EXPECT_EQ(listed.value(), keys);
  fake.Stop();
  EXPECT_EQ(store.Remove("p/1").code(), StatusCode::kIoError);
}

// Integration-style test: S3Storage ↔ in-process FakeS3 (no AWS / LocalStack).
TEST(S3Storage, PutGetListRemoveAgainstFakeS3) {
  FakeS3Server::Options opt;
  opt.bucket = "aster-test";
  FakeS3Server fake(opt);
  ASSERT_TRUE(fake.Start().ok());
  ASSERT_GT(fake.port(), 0);

  S3Config cfg;
  cfg.endpoint = fake.endpoint();
  cfg.bucket = fake.bucket();
  cfg.path_style = true;
  S3Storage store(cfg);

  ASSERT_TRUE(store.Put("a/x", "one").ok());
  ASSERT_TRUE(store.Put("a/y", "two").ok());
  ASSERT_TRUE(store.Put("b/z", "three").ok());

  EXPECT_TRUE(store.Exists("a/x"));
  EXPECT_FALSE(store.Exists("missing"));

  auto got = store.Read("a/x");
  ASSERT_TRUE(got.ok()) << got.status().message();
  EXPECT_EQ(got.value(), "one");

  auto listed = store.List("a/");
  ASSERT_TRUE(listed.ok()) << listed.status().message();
  ASSERT_EQ(listed.value().size(), 2u);
  EXPECT_EQ(listed.value()[0], "a/x");
  EXPECT_EQ(listed.value()[1], "a/y");

  ASSERT_TRUE(store.Remove("a/x").ok());
  EXPECT_FALSE(store.Exists("a/x"));
  auto missing = store.Read("a/x");
  ASSERT_FALSE(missing.ok());
  EXPECT_EQ(missing.status().code(), StatusCode::kNotFound);

  auto rm_missing = store.Remove("a/x");
  EXPECT_FALSE(rm_missing.ok());
  EXPECT_EQ(rm_missing.code(), StatusCode::kNotFound);

  // Overwrite
  ASSERT_TRUE(store.Put("a/y", "two-b").ok());
  EXPECT_EQ(store.Read("a/y").value(), "two-b");

  fake.Stop();
}

TEST(S3Storage, RejectsEmptyKeyAndBadEndpoint) {
  S3Config cfg;
  cfg.endpoint = "http://127.0.0.1:1";
  cfg.bucket = "b";
  S3Storage store(cfg);
  EXPECT_FALSE(store.Put("", "x").ok());
  EXPECT_FALSE(store.Read("").ok());

  S3Config bad;
  bad.endpoint = "not-a-url";
  bad.bucket = "b";
  S3Storage broken(bad);
  EXPECT_FALSE(broken.Put("k", "v").ok());
}

TEST(S3Storage, MultipartUploadAgainstFakeS3) {
  FakeS3Server::Options opt;
  opt.bucket = "aster-test";
  FakeS3Server fake(opt);
  ASSERT_TRUE(fake.Start().ok());

  S3Config cfg;
  cfg.endpoint = fake.endpoint();
  cfg.bucket = fake.bucket();
  cfg.path_style = true;
  // Force multipart for a modest payload.
  cfg.multipart_threshold = 32;
  cfg.multipart_part_size = 16;
  cfg.block_cache_block_size = 64;
  S3Storage store(cfg);

  std::string payload(100, 'M');
  for (size_t i = 0; i < payload.size(); ++i) {
    payload[i] = static_cast<char>('A' + (i % 26));
  }
  ASSERT_TRUE(store.Put("segments/big.ast", payload).ok());
  EXPECT_TRUE(fake.HasObject("segments/big.ast"));

  auto got = store.Read("segments/big.ast");
  ASSERT_TRUE(got.ok()) << got.status().message();
  EXPECT_EQ(got.value(), payload);
  fake.Stop();
}

TEST(S3Storage, RangeGetBlockCacheHitMiss) {
  FakeS3Server::Options opt;
  opt.bucket = "aster-test";
  FakeS3Server fake(opt);
  ASSERT_TRUE(fake.Start().ok());

  S3Config cfg;
  cfg.endpoint = fake.endpoint();
  cfg.bucket = fake.bucket();
  cfg.path_style = true;
  cfg.block_cache_block_size = 8;
  cfg.block_cache_max_blocks = 16;
  // Keep Put on the single-object path so this test isolates Range GET/cache.
  cfg.multipart_threshold = 1024 * 1024;
  S3Storage store(cfg);

  const std::string payload = "0123456789abcdefghij";  // 20 bytes → 3 blocks
  ASSERT_TRUE(store.Put("blk/obj", payload).ok());

  store.ClearCache();
  auto first = store.Read("blk/obj");
  ASSERT_TRUE(first.ok()) << first.status().message();
  EXPECT_EQ(first.value(), payload);
  EXPECT_EQ(store.cache_misses(), 3u);
  EXPECT_EQ(store.cache_hits(), 0u);

  auto second = store.Read("blk/obj");
  ASSERT_TRUE(second.ok()) << second.status().message();
  EXPECT_EQ(second.value(), payload);
  EXPECT_EQ(store.cache_misses(), 3u);
  EXPECT_EQ(store.cache_hits(), 3u);

  // Overwrite invalidates cached blocks for the key.
  ASSERT_TRUE(store.Put("blk/obj", "zzzzzzzzzzzzzzzzzzzz").ok());
  auto third = store.Read("blk/obj");
  ASSERT_TRUE(third.ok());
  EXPECT_EQ(third.value(), "zzzzzzzzzzzzzzzzzzzz");
  EXPECT_GT(store.cache_misses(), 3u);

  fake.Stop();
}

TEST(S3Storage, PinRangeSurvivesClearCache) {
  FakeS3Server::Options opt;
  opt.bucket = "aster-pin";
  FakeS3Server fake(opt);
  ASSERT_TRUE(fake.Start().ok());

  S3Config cfg;
  cfg.endpoint = fake.endpoint();
  cfg.bucket = fake.bucket();
  cfg.path_style = true;
  cfg.block_cache_block_size = 8;
  cfg.block_cache_max_blocks = 2;
  cfg.multipart_threshold = 1024 * 1024;
  S3Storage store(cfg);

  const std::string payload = "ABCDEFGHIJKLMNOPQRST";  // 20 bytes
  ASSERT_TRUE(store.Put("obj", payload).ok());

  ASSERT_TRUE(store.PinRange("obj", 0, 4, payload.substr(0, 4)).ok());
  ASSERT_TRUE(store.PinRange("obj", 10, 14, payload.substr(10, 4)).ok());
  EXPECT_EQ(store.pinned_bytes(), 8u);
  EXPECT_TRUE(store.HasPinned("obj", 0, 4));

  store.ClearCache();
  EXPECT_TRUE(store.HasPinned("obj", 0, 4));
  EXPECT_TRUE(store.HasPinned("obj", 10, 14));

  const uint64_t gets_before = store.range_gets();
  auto a = store.ReadRange("obj", 0, 4);
  ASSERT_TRUE(a.ok());
  EXPECT_EQ(a.value(), "ABCD");
  EXPECT_EQ(store.range_gets(), gets_before);  // served from pin
  EXPECT_GE(store.pin_hits(), 1u);

  auto mid = store.ReadRange("obj", 4, 10);
  ASSERT_TRUE(mid.ok());
  EXPECT_EQ(mid.value(), "EFGHIJ");
  EXPECT_GT(store.range_gets(), gets_before);

  store.Unpin("obj");
  EXPECT_FALSE(store.HasPinned("obj", 0, 4));
  EXPECT_EQ(store.pinned_bytes(), 0u);

  fake.Stop();
}

// Spot-kill recovery: durable truth lives only in S3. Simulate a disposable
// worker by destroying the client after Put, then opening a fresh S3Storage
// against the same bucket with an empty local cache and recovering objects.
TEST(S3Storage, SpotKillRecoveryFromS3Alone) {
  FakeS3Server::Options opt;
  opt.bucket = "aster-spot";
  FakeS3Server fake(opt);
  ASSERT_TRUE(fake.Start().ok());

  const std::string manifest = "gen=2\nseg=a\nseg=b\n";
  const std::string seg_a = std::string(48, 'A');
  const std::string seg_b = std::string(48, 'B');

  {
    S3Config cfg;
    cfg.endpoint = fake.endpoint();
    cfg.bucket = fake.bucket();
    cfg.path_style = true;
    cfg.multipart_threshold = 40;
    cfg.multipart_part_size = 20;
    cfg.block_cache_block_size = 16;
    S3Storage worker(cfg);
    ASSERT_TRUE(worker.Put("manifest/current", manifest).ok());
    ASSERT_TRUE(worker.Put("segments/a.ast", seg_a).ok());
    ASSERT_TRUE(worker.Put("segments/b.ast", seg_b).ok());
    // worker goes out of scope → spot kill; no local state retained.
  }

  EXPECT_EQ(fake.ObjectCount(), 3u);

  S3Config cold;
  cold.endpoint = fake.endpoint();
  cold.bucket = fake.bucket();
  cold.path_style = true;
  cold.multipart_threshold = 40;
  cold.multipart_part_size = 20;
  cold.block_cache_block_size = 16;
  S3Storage recovered(cold);
  EXPECT_EQ(recovered.cache_hits(), 0u);
  EXPECT_EQ(recovered.cache_misses(), 0u);

  auto m = recovered.Read("manifest/current");
  ASSERT_TRUE(m.ok()) << m.status().message();
  EXPECT_EQ(m.value(), manifest);
  EXPECT_EQ(recovered.Read("segments/a.ast").value(), seg_a);
  EXPECT_EQ(recovered.Read("segments/b.ast").value(), seg_b);

  auto listed = recovered.List("segments/");
  ASSERT_TRUE(listed.ok());
  ASSERT_EQ(listed.value().size(), 2u);

  fake.Stop();
}

}  // namespace
}  // namespace aster
