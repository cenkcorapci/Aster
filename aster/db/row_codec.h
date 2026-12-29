#pragma once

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

// kCorruption when the payload is not exactly one well-formed row prefix.
Result<Row> DecodeRow(std::string_view payload);

}  // namespace aster
