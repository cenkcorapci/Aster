#include <gtest/gtest.h>

#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "aster/index/row_table.h"

namespace aster {
namespace {

std::vector<Row> SomeRows() {
  std::vector<Row> rows(4);
  rows[0].id = "a";
  rows[0].metadata = std::string("\0binary", 7);
  rows[0].tags = {"x", "y"};
  rows[0].timestamp = 0xFFFFFFFFFFFFFFFFull;
  rows[0].version = 7;
  rows[1].id = "b";
  rows[1].tombstone = true;
  rows[1].timestamp = 3;
  rows[2].id = std::string(300, 'c');
  rows[3].id = "d\xff";
  rows[3].tags = {"y"};
  return rows;
}

void ExpectRows(const RowTable& table, const std::vector<Row>& rows) {
  ASSERT_EQ(table.size(), rows.size());
  for (uint32_t i = 0; i < rows.size(); ++i) {
    const Row row = table.Materialize(i);
    EXPECT_EQ(row.id, rows[i].id);
    EXPECT_EQ(row.vector, rows[i].vector);
    EXPECT_EQ(row.metadata, rows[i].metadata);
    EXPECT_EQ(row.tags, rows[i].tags);
    EXPECT_EQ(row.timestamp, rows[i].timestamp);
    EXPECT_EQ(row.version, rows[i].version);
    EXPECT_EQ(row.tombstone, rows[i].tombstone);
    EXPECT_EQ(table.Find(rows[i].id), i);
  }
  EXPECT_EQ(table.Find("aa"), RowTable::kNoRow);
  EXPECT_EQ(table.Find("z"), RowTable::kNoRow);
}

TEST(RowTable, HoldsRows) {
  const auto table = RowTable::FromRows(SomeRows());
  ASSERT_TRUE(table.ok());
  ExpectRows(*table.value(), SomeRows());
  EXPECT_EQ(table.value()->live_size(), 3u);
  EXPECT_EQ(table.value()->slot(0), 0u);
  EXPECT_EQ(table.value()->slot(1), RowTable::kNoSlot);
  EXPECT_EQ(table.value()->slot(3), 2u);
  EXPECT_TRUE(table.value()->vector(0).empty());

  const auto none = RowTable::FromRows({});
  ASSERT_TRUE(none.ok());
  ExpectRows(*none.value(), {});
}

TEST(RowTable, KeepsVectorsItIsGiven) {
  std::vector<Row> rows = SomeRows();
  rows[2].vector = {1.0f, 2.0f};
  const auto table = RowTable::FromRows(rows);
  ASSERT_TRUE(table.ok());
  ExpectRows(*table.value(), rows);
}

TEST(RowTable, ViewsEncodedRowsAndRefusesDamage) {
  const auto source = RowTable::FromRows(SomeRows()).value();
  const std::string records(source->records());
  const std::string metadata(source->metadata_block());
  const auto view = RowTable::FromEncoded(records, metadata, 4,
                                          source->tag_index(), nullptr);
  ASSERT_TRUE(view.ok());
  ExpectRows(*view.value(), SomeRows());
  EXPECT_EQ(view.value()->id(0).data(), records.data() + 2);

  for (size_t size = 0; size < records.size(); ++size) {
    EXPECT_FALSE(RowTable::FromEncoded(std::string_view(records).substr(0, size),
                                       metadata, 4, {}, nullptr)
                     .ok());
  }
  EXPECT_FALSE(RowTable::FromEncoded(records, metadata, 3, {}, nullptr).ok());
  EXPECT_FALSE(
      RowTable::FromEncoded(records, metadata.substr(1), 4, {}, nullptr).ok());
}

TEST(RowTable, RefusesNamesItCannotStore) {
  std::vector<Row> rows(1);
  rows[0].id = std::string(65535, 'i');
  EXPECT_TRUE(HasStorableNames(rows[0]));
  EXPECT_TRUE(RowTable::FromRows(rows).ok());
  rows[0].tags = {std::string(65536, 't')};
  EXPECT_FALSE(HasStorableNames(rows[0]));
  EXPECT_FALSE(RowTable::FromRows(rows).ok());
  rows[0].tags.clear();
  rows[0].id += 'i';
  EXPECT_FALSE(HasStorableNames(rows[0]));
  EXPECT_FALSE(RowTable::FromRows(rows).ok());
}

}  // namespace
}  // namespace aster
