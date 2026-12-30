#pragma once

// How a row is written to the write-ahead log. db_write.cc encodes, recovery
// in db_files.cc decodes, and the nodes of a cluster send each other rows in
// the same form.

#include <string>
#include <string_view>

#include "aster/core/status.h"
#include "aster/core/types.h"

namespace aster {

// WAL payload of one row (little-endian):
//   [u32 id_len][id][u64 timestamp][u64 version][u8 tombstone]
//   [u32 dim][f32 x dim][u32 metadata_len][metadata]
//   [u32 tag_count] then per tag [u32 len][tag]
// A row with columns or an expiry has kExtended before its dim, and at the end
//   [u32 fields_len][fields][u64 expires_at]
// Releases before 1.9 take kExtended for a dimension that cannot be, and refuse
// the row. So they cannot lose what they do not know, neither when they read a
// log of this release nor as a node of the same cluster.
void EncodeRow(const Row& row, std::string* out);

// Reads the row that `payload` begins with; bytes behind it are ignored.
// kCorruption when the payload ends too early. Checks the framing only, not
// whether the row suits a collection.
Result<Row> DecodeRow(std::string_view payload);

}  // namespace aster
