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
void EncodeRow(const Row& row, std::string* out);

// kCorruption when the payload is not exactly one well-formed row prefix.
Result<Row> DecodeRow(std::string_view payload);

}  // namespace aster
