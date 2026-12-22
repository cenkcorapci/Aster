#include "aster/storage/sstable.h"

#include <algorithm>
#include <cstring>
#include <iterator>
#include <limits>
#include <map>
#include <set>
#include <string_view>
#include <utility>

#include "aster/core/crc32.h"
#include "aster/core/features.h"
#include "aster/index/tags.h"
#include "aster/index/vector_encoding.h"
#include "aster/platform/mapped_file.h"
#include "aster/storage/atomic_file.h"

#if ASTER_ENABLE_COMPRESSION
#include <lz4.h>
#include <zstd.h>
#endif

namespace aster {
namespace {

constexpr uint32_t kMagic = 0x41535453u;       // ASTS
constexpr uint32_t kFooterMagic = 0x41535446u;  // ASTF
constexpr uint16_t kFormatVersion = 1;
constexpr size_t kHeaderBytes = 128;
constexpr size_t kDirectoryBytes = 112;  // 7 * 16
constexpr size_t kPreludeBytes = kHeaderBytes + kDirectoryBytes;  // 240
constexpr size_t kFooterBytes = 40;
constexpr size_t kNumBlocks = 7;
constexpr uint32_t kNoVector = 0xFFFFFFFFu;
constexpr uint32_t kFlagHasTags = 1u << 1;
constexpr uint64_t kMaxRowsPerSstable = 50'000'000ull;
constexpr uint32_t kMaxDimension = 16384u;


struct BlockDesc {
  uint64_t offset = 0;
  uint32_t on_disk_len = 0;
  uint8_t compression = 0;
};

void AppendU8(std::string& b, uint8_t v) { b.push_back(static_cast<char>(v)); }
void AppendU16(std::string& b, uint16_t v) {
  AppendU8(b, static_cast<uint8_t>(v));
  AppendU8(b, static_cast<uint8_t>(v >> 8));
}
void AppendU32(std::string& b, uint32_t v) {
  for (int i = 0; i < 4; ++i) AppendU8(b, static_cast<uint8_t>(v >> (8 * i)));
}
void AppendU64(std::string& b, uint64_t v) {
  for (int i = 0; i < 8; ++i) AppendU8(b, static_cast<uint8_t>(v >> (8 * i)));
}
[[maybe_unused]] void AppendF32(std::string& b, float f) {
  uint32_t u;
  static_assert(sizeof(float) == 4);
  std::memcpy(&u, &f, 4);
  AppendU32(b, u);
}

uint8_t ReadU8(std::string_view b, size_t& off) {
  return static_cast<uint8_t>(b[off++]);
}
uint16_t ReadU16(std::string_view b, size_t& off) {
  const uint16_t v = static_cast<uint16_t>(ReadU8(b, off)) |
                     (static_cast<uint16_t>(ReadU8(b, off)) << 8);
  return v;
}
uint32_t ReadU32(std::string_view b, size_t& off) {
  uint32_t v = 0;
  for (int i = 0; i < 4; ++i) v |= static_cast<uint32_t>(ReadU8(b, off)) << (8 * i);
  return v;
}
uint64_t ReadU64(std::string_view b, size_t& off) {
  uint64_t v = 0;
  for (int i = 0; i < 8; ++i) v |= static_cast<uint64_t>(ReadU8(b, off)) << (8 * i);
  return v;
}
[[maybe_unused]] float ReadF32(std::string_view b, size_t& off) {
  const uint32_t u = ReadU32(b, off);
  float f;
  std::memcpy(&f, &u, 4);
  return f;
}

uint64_t Align8(uint64_t n) { return (n + 7) & ~uint64_t{7}; }

// Uncompressed image: u32 len + payload.
std::string WrapBlock(const std::string& payload) {
  std::string out;
  AppendU32(out, static_cast<uint32_t>(payload.size()));
  out.append(payload);
  return out;
}

Result<std::string> CompressBlockImage(const std::string& uncompressed,
                                       CompressionCodec codec) {
  if (codec == CompressionCodec::kNone) return uncompressed;
#if !ASTER_ENABLE_COMPRESSION
  return Status::InvalidArgument("compression disabled in this build");
#else
  if (codec == CompressionCodec::kLz4) {
    const int src_size = static_cast<int>(uncompressed.size());
    const int bound = LZ4_compressBound(src_size);
    if (bound <= 0) {
      return Status(StatusCode::kInternal, "lz4 compressBound failed");
    }
    std::string out(static_cast<size_t>(bound), '\0');
    const int n = LZ4_compress_default(uncompressed.data(), out.data(),
                                       src_size, bound);
    if (n <= 0) {
      return Status(StatusCode::kInternal, "lz4 compress failed");
    }
    out.resize(static_cast<size_t>(n));
    return out;
  }
  if (codec == CompressionCodec::kZstd) {
    const size_t bound = ZSTD_compressBound(uncompressed.size());
    std::string out(bound, '\0');
    const size_t n =
        ZSTD_compress(out.data(), bound, uncompressed.data(),
                      uncompressed.size(), /*level=*/1);
    if (ZSTD_isError(n)) {
      return Status(StatusCode::kInternal,
                    std::string("zstd compress: ") + ZSTD_getErrorName(n));
    }
    out.resize(n);
    return out;
  }
  return Status::InvalidArgument("unknown compression codec");
#endif
}

Result<std::string> DecompressBlockImage(const char* on_disk, size_t on_disk_len,
                                         CompressionCodec codec) {
  if (codec == CompressionCodec::kNone) {
    return std::string(on_disk, on_disk_len);
  }
#if !ASTER_ENABLE_COMPRESSION
  return Status::Corruption("compressed block requires ASTER_ENABLE_COMPRESSION");
#else
  if (codec == CompressionCodec::kLz4) {
    // Uncompressed image starts with u32 payload_len; total size = 4 + that.
    // LZ4_decompress_safe needs the exact dest capacity — peek after a
    // conservative upper bound: on_disk_len * 255 is LZ4's worst expansion,
    // but we know the image begins with a length prefix once decompressed.
    // Use LZ4_decompress_safe with a growing buffer seeded from a max of
    // 16x or at least 64 KiB, capped reasonably.
    size_t cap = std::max(on_disk_len * 8, size_t{65536});
    constexpr size_t kMaxUncompressed = 256ull << 20;  // 256 MiB
    if (cap > kMaxUncompressed) cap = kMaxUncompressed;
    for (int attempt = 0; attempt < 4; ++attempt) {
      std::string out(cap, '\0');
      const int n = LZ4_decompress_safe(on_disk, out.data(),
                                        static_cast<int>(on_disk_len),
                                        static_cast<int>(cap));
      if (n >= 0) {
        out.resize(static_cast<size_t>(n));
        return out;
      }
      if (cap >= kMaxUncompressed) break;
      cap = std::min(cap * 2, kMaxUncompressed);
    }
    return Status::Corruption("lz4 decompress failed");
  }
  if (codec == CompressionCodec::kZstd) {
    const unsigned long long frame_size =
        ZSTD_getFrameContentSize(on_disk, on_disk_len);
    size_t cap = 0;
    if (frame_size != ZSTD_CONTENTSIZE_ERROR &&
        frame_size != ZSTD_CONTENTSIZE_UNKNOWN &&
        frame_size < (256ull << 20)) {
      cap = static_cast<size_t>(frame_size);
    } else {
      cap = std::max(on_disk_len * 8, size_t{65536});
    }
    std::string out(cap, '\0');
    const size_t n =
        ZSTD_decompress(out.data(), cap, on_disk, on_disk_len);
    if (ZSTD_isError(n)) {
      return Status::Corruption(std::string("zstd decompress: ") +
                                ZSTD_getErrorName(n));
    }
    out.resize(n);
    return out;
  }
  return Status::Corruption("unknown compression codec");
#endif
}

std::string BuildBloomPayload(const BloomFilter& bloom) {
  return std::string(reinterpret_cast<const char*>(bloom.bits().data()),
                     bloom.bits().size());
}

std::string BuildSparsePayload(const std::vector<Row>& rows, uint32_t stride,
                               const std::vector<uint32_t>& id_record_offsets) {
  std::string payload;
  if (rows.empty()) return payload;
  auto emit = [&](uint32_t ordinal) {
    AppendU32(payload, ordinal);
    AppendU32(payload, id_record_offsets[ordinal]);
    const auto& id = rows[ordinal].id;
    AppendU16(payload, static_cast<uint16_t>(id.size()));
    payload.append(id);
  };
  emit(0);
  for (uint32_t i = stride; i < rows.size(); i += stride) emit(i);
  if ((rows.size() - 1) % stride != 0) {
    emit(static_cast<uint32_t>(rows.size() - 1));
  }
  return payload;
}

std::string BuildIdIndexPayload(const std::vector<Row>& rows,
                                std::vector<uint32_t>* record_offsets,
                                std::vector<uint32_t>* vector_slots) {
  std::string payload;
  record_offsets->clear();
  vector_slots->assign(rows.size(), kNoVector);
  uint32_t live_slot = 0;
  for (size_t i = 0; i < rows.size(); ++i) {
    record_offsets->push_back(static_cast<uint32_t>(payload.size()));
    const Row& row = rows[i];
    AppendU16(payload, static_cast<uint16_t>(row.id.size()));
    payload.append(row.id);
    const uint8_t flags = row.tombstone ? 0x01 : 0x00;
    AppendU8(payload, flags);
    AppendU8(payload, 0);
    AppendU64(payload, row.timestamp);
    AppendU64(payload, row.version);
    if (row.tombstone) {
      AppendU32(payload, kNoVector);
    } else {
      (*vector_slots)[i] = live_slot;
      AppendU32(payload, live_slot);
      ++live_slot;
    }
    // metadata filled in a second pass — placeholder zeros, patched below
    AppendU32(payload, 0);  // metadata_offset
    AppendU32(payload, 0);  // metadata_len
    AppendU32(payload, static_cast<uint32_t>(i));  // tag_row_ordinal
  }
  return payload;
}

void PatchIdMetadata(std::string& id_payload,
                     const std::vector<uint32_t>& record_offsets,
                     const std::vector<Row>& rows,
                     const std::vector<uint32_t>& meta_offsets,
                     const std::vector<uint32_t>& meta_lens) {
  for (size_t i = 0; i < rows.size(); ++i) {
    // record: u16 id_len + id + u8 flags + u8 reserved + u64 ts + u64 ver
    //         + u32 vector_slot + u32 meta_off + u32 meta_len + u32 ordinal
    size_t off = record_offsets[i];
    const uint16_t id_len =
        static_cast<uint16_t>(static_cast<uint8_t>(id_payload[off]) |
                              (static_cast<uint8_t>(id_payload[off + 1]) << 8));
    off += 2 + id_len + 1 + 1 + 8 + 8 + 4;  // up to metadata_offset
    const uint32_t mo = meta_offsets[i];
    const uint32_t ml = meta_lens[i];
    id_payload[off + 0] = static_cast<char>(mo & 0xff);
    id_payload[off + 1] = static_cast<char>((mo >> 8) & 0xff);
    id_payload[off + 2] = static_cast<char>((mo >> 16) & 0xff);
    id_payload[off + 3] = static_cast<char>((mo >> 24) & 0xff);
    id_payload[off + 4] = static_cast<char>(ml & 0xff);
    id_payload[off + 5] = static_cast<char>((ml >> 8) & 0xff);
    id_payload[off + 6] = static_cast<char>((ml >> 16) & 0xff);
    id_payload[off + 7] = static_cast<char>((ml >> 24) & 0xff);
  }
}

// Tag bitmap block (§7.6). TagIndex serializes dense little-endian bitsets
// via the roaring-compatible API (aster/index/tags.h); portable CRoaring may
// replace the blob encoding later without changing this frame layout.
std::string BuildTagsPayload(const std::vector<Row>& rows) {
  return TagIndex::Build(rows).SerializePayload();
}

Status ParseTagsPayload(const std::string& payload, size_t row_count,
                        std::vector<std::set<std::string>>* out) {
  out->assign(row_count, {});
  if (payload.empty()) return Status::Ok();
  const TagIndex idx =
      TagIndex::ParsePayload(payload, static_cast<uint32_t>(row_count));
  for (const auto& [tag, bm] : idx.tags()) {
    for (uint32_t ord : bm.ordinals()) {
      if (ord < row_count) (*out)[ord].insert(tag);
    }
  }
  return Status::Ok();
}


std::string BuildMetadataPayload(const std::vector<Row>& rows,
                                 std::vector<uint32_t>* offsets,
                                 std::vector<uint32_t>* lens) {
  std::string blob;
  offsets->clear();
  lens->clear();
  for (const Row& row : rows) {
    offsets->push_back(static_cast<uint32_t>(blob.size()));
    lens->push_back(static_cast<uint32_t>(row.metadata.size()));
    blob.append(row.metadata);
  }
  return blob;
}

}  // namespace

Status WriteSstable(const std::string& path, uint64_t segment_id, Metric metric,
                    const std::vector<Row>& rows,
                    const SstableWriteOptions& options) {
  SstableVectors vectors;
  for (const Row& row : rows) {
    if (row.tombstone) continue;
    if (vectors.dimension == 0) {
      vectors.dimension = static_cast<uint32_t>(row.vector.size());
    }
    if (row.vector.size() != vectors.dimension) {
      return Status::InvalidArgument("inconsistent vector dimension");
    }
  }
  const size_t stride = static_cast<size_t>(
      BytesPerVector(options.vector_encoding, vectors.dimension));
  vectors.append_codes = [&](size_t row, std::string* out) -> Status {
    const size_t begin = out->size();
    out->resize(begin + stride);
    auto encoded = EncodeVector(
        options.vector_encoding, rows[row].vector,
        {reinterpret_cast<uint8_t*>(out->data()) + begin, stride});
    return encoded.ok() ? Status::Ok() : encoded.status();
  };
  return WriteSstable(path, segment_id, metric, rows, vectors, options);
}

Status WriteSstable(const std::string& path, uint64_t segment_id, Metric metric,
                    const std::vector<Row>& rows, const SstableVectors& vectors,
                    const SstableWriteOptions& options) {
  const CompressionCodec codec = options.compression;
  if (codec != CompressionCodec::kNone && !CompressionEnabled()) {
    return Status::InvalidArgument(
        "compression requires ASTER_ENABLE_COMPRESSION");
  }
  if (codec != CompressionCodec::kNone && codec != CompressionCodec::kLz4 &&
      codec != CompressionCodec::kZstd) {
    return Status::InvalidArgument("unknown compression codec");
  }
  if (!IsKnownVectorEncoding(static_cast<uint8_t>(options.vector_encoding))) {
    return Status::InvalidArgument("unknown vector encoding");
  }

  // Validate sorted unique ids.
  for (size_t i = 1; i < rows.size(); ++i) {
    if (rows[i].id <= rows[i - 1].id) {
      return Status::InvalidArgument("rows must be sorted unique by id");
    }
  }

  uint64_t live = 0;
  uint64_t min_ts = 0, max_ts = 0;
  for (const Row& row : rows) {
    if (!row.tombstone) ++live;
    if (min_ts == 0 || row.timestamp < min_ts) min_ts = row.timestamp;
    if (row.timestamp > max_ts) max_ts = row.timestamp;
  }
  const uint32_t dimension = live == 0 ? 0 : vectors.dimension;

  BloomFilter bloom(64, 1, 0);
  if (!rows.empty()) {
    bloom = BloomFilter::ForKeyCount(rows.size());
    for (const Row& row : rows) bloom.Add(row.id);
  }

  std::vector<uint32_t> id_record_offsets;
  std::vector<uint32_t> vector_slots;
  std::string id_payload =
      BuildIdIndexPayload(rows, &id_record_offsets, &vector_slots);

  std::vector<uint32_t> meta_offsets, meta_lens;
  std::string meta_payload =
      BuildMetadataPayload(rows, &meta_offsets, &meta_lens);
  PatchIdMetadata(id_payload, id_record_offsets, rows, meta_offsets, meta_lens);
  std::string tags_payload = BuildTagsPayload(rows);

  // Every block but the vectors is small enough to assemble in memory.
  std::string blocks[kNumBlocks];
  blocks[0] = WrapBlock(BuildBloomPayload(bloom));
  blocks[1] = WrapBlock(
      BuildSparsePayload(rows, options.sparse_stride, id_record_offsets));
  blocks[2] = WrapBlock(id_payload);
  if (!rows.empty()) blocks[4] = WrapBlock(meta_payload);
  if (!tags_payload.empty()) blocks[5] = WrapBlock(tags_payload);
  // blocks[6]: tree, empty

  // Vector block image: [u32 payload_len][u32 pad][pad zeros][codes], padded
  // so that codes start 32-aligned when the block does.
  constexpr uint32_t kVectorPad = 24;
  const bool has_vectors = live > 0 && dimension > 0;
  const uint64_t codes_bytes =
      has_vectors ? PackedPayloadBytes(options.vector_encoding, dimension, live)
                  : 0;
  const uint64_t vector_payload_bytes = 4 + kVectorPad + codes_bytes;
  if (vector_payload_bytes > kMaxSstableFileBytes ||
      id_payload.size() > kMaxSstableFileBytes ||
      meta_payload.size() > kMaxSstableFileBytes) {
    return Status::InvalidArgument("rows exceed the sstable size limit");
  }
  std::string vector_prefix;
  if (has_vectors) {
    AppendU32(vector_prefix, static_cast<uint32_t>(vector_payload_bytes));
    AppendU32(vector_prefix, kVectorPad);
    vector_prefix.append(kVectorPad, '\0');
  }
  // Feeds the codes to `sink` in chunks.
  const auto stream_codes = [&](auto&& sink) -> Status {
    constexpr size_t kChunkBytes = size_t{1} << 20;
    std::string chunk;
    uint64_t total = 0;
    for (size_t i = 0; i < rows.size(); ++i) {
      if (rows[i].tombstone) continue;
      if (auto st = vectors.append_codes(i, &chunk); !st.ok()) return st;
      if (chunk.size() >= kChunkBytes) {
        total += chunk.size();
        if (auto st = sink(chunk); !st.ok()) return st;
        chunk.clear();
      }
    }
    total += chunk.size();
    if (total != codes_bytes) {
      return Status::Internal("sstable vector source size mismatch");
    }
    return chunk.empty() ? Status::Ok() : sink(chunk);
  };

  uint64_t vector_on_disk = has_vectors ? vector_prefix.size() + codes_bytes : 0;
  if (codec != CompressionCodec::kNone) {
    if (has_vectors) {
      blocks[3] = vector_prefix;
      if (auto st = stream_codes([&](const std::string& chunk) {
            blocks[3].append(chunk);
            return Status::Ok();
          });
          !st.ok()) {
        return st;
      }
    }
    for (std::string& block : blocks) {
      if (block.empty()) continue;
      auto compressed = CompressBlockImage(block, codec);
      if (!compressed.ok()) return compressed.status();
      block = std::move(compressed).value();
    }
    vector_on_disk = blocks[3].size();
  }

  BlockDesc descs[kNumBlocks];
  uint64_t cursor = kPreludeBytes;
  for (size_t i = 0; i < kNumBlocks; ++i) {
    const uint64_t len = i == 3 ? vector_on_disk : blocks[i].size();
    cursor = Align8(cursor);
    // Prefer 32-align for uncompressed vector block (mmap SIMD).
    if (i == 3 && len > 0 && codec == CompressionCodec::kNone) {
      while (cursor % 32 != 0) ++cursor;
    }
    descs[i].offset = cursor;
    descs[i].on_disk_len = static_cast<uint32_t>(len);
    descs[i].compression = len == 0 ? 0 : static_cast<uint8_t>(codec);
    cursor += len;
  }
  const uint64_t footer_offset = Align8(cursor);
  if (footer_offset + kFooterBytes > kMaxSstableFileBytes) {
    return Status::InvalidArgument("rows exceed the sstable size limit");
  }

  std::string prelude;
  AppendU32(prelude, kMagic);
  AppendU16(prelude, kFormatVersion);
  AppendU16(prelude, static_cast<uint16_t>(kHeaderBytes));
  AppendU32(prelude, tags_payload.empty() ? 0 : kFlagHasTags);  // HAS_TREE=0
  AppendU32(prelude, dimension);
  AppendU8(prelude, static_cast<uint8_t>(metric));
  AppendU8(prelude, static_cast<uint8_t>(options.vector_encoding));
  AppendU16(prelude, 0);
  AppendU64(prelude, segment_id);
  AppendU64(prelude, rows.size());
  AppendU64(prelude, live);
  AppendU64(prelude, rows.empty() ? 0 : min_ts);
  AppendU64(prelude, rows.empty() ? 0 : max_ts);
  AppendU32(prelude, options.sparse_stride);
  AppendU32(prelude, bloom.num_bits());
  AppendU32(prelude, bloom.num_hashes());
  AppendU64(prelude, bloom.seed());
  prelude.resize(kHeaderBytes, '\0');  // created_unix_s and reserved fields
  for (const BlockDesc& desc : descs) {
    AppendU64(prelude, desc.offset);
    AppendU32(prelude, desc.on_disk_len);
    AppendU8(prelude, desc.compression);
    AppendU8(prelude, 0);
    AppendU16(prelude, 0);
  }

  auto created = AtomicFile::Create(path);
  if (!created.ok()) return created.status();
  AtomicFile file = std::move(created).value();
  if (auto st = file.Append(prelude); !st.ok()) return st;
  uint64_t written = prelude.size();
  std::string footer;
  for (size_t i = 0; i < kNumBlocks; ++i) {
    if (auto st = file.Append(std::string(descs[i].offset - written, '\0'));
        !st.ok()) {
      return st;
    }
    uint32_t crc = 0;
    const auto append = [&](const std::string& data) {
      crc = Crc32Extend(crc, data.data(), data.size());
      return file.Append(data);
    };
    Status st = Status::Ok();
    if (i == 3 && has_vectors && codec == CompressionCodec::kNone) {
      st = append(vector_prefix);
      if (st.ok()) st = stream_codes(append);
    } else {
      st = append(blocks[i]);
    }
    if (!st.ok()) return st;
    AppendU32(footer, crc);
    written = descs[i].offset + descs[i].on_disk_len;
  }
  AppendU32(footer, Crc32(prelude.data(), prelude.size()));
  AppendU32(footer, kFooterMagic);
  AppendU32(footer, kFormatVersion);
  if (auto st = file.Append(std::string(footer_offset - written, '\0') + footer);
      !st.ok()) {
    return st;
  }
  return file.Commit(options.sync);
}

Result<std::unique_ptr<SstableReader>> SstableReader::Open(
    const std::string& path, const StoragePolicy& policy) {
  auto mapped = MappedFile::Open(path);
  if (!mapped.ok()) return mapped.status();
  std::shared_ptr<MappedFile> file = std::move(mapped.value());
  const std::string_view data = file->view();
  if (data.size() > kMaxSstableFileBytes) {
    return Status::Corruption("sstable exceeds size limit");
  }
  if (data.size() < kPreludeBytes + kFooterBytes) {
    return Status::Corruption("sstable too small");
  }

  size_t off = 0;
  const uint32_t magic = ReadU32(data, off);
  if (magic != kMagic) return Status::Corruption("bad sstable magic");
  const uint16_t version = ReadU16(data, off);
  if (version != kFormatVersion) {
    return Status::Corruption("unsupported sstable version");
  }
  const uint16_t header_bytes = ReadU16(data, off);
  if (header_bytes != kHeaderBytes) {
    return Status::Corruption("unexpected header size");
  }
  ReadU32(data, off);  // flags
  const uint32_t dimension = ReadU32(data, off);
  const uint8_t metric_u8 = ReadU8(data, off);
  const uint8_t encoding_u8 = ReadU8(data, off);
  if (!IsKnownVectorEncoding(encoding_u8)) {
    return Status::Corruption("unsupported vector encoding");
  }
  const VectorEncoding vector_encoding =
      static_cast<VectorEncoding>(encoding_u8);
  ReadU16(data, off);  // reserved0
  const uint64_t segment_id = ReadU64(data, off);
  const uint64_t row_count = ReadU64(data, off);
  const uint64_t live_row_count = ReadU64(data, off);
  ReadU64(data, off);  // min_ts
  ReadU64(data, off);  // max_ts
  const uint32_t sparse_stride = ReadU32(data, off);
  const uint32_t bloom_bits = ReadU32(data, off);
  const uint32_t bloom_hashes = ReadU32(data, off);
  const uint64_t bloom_seed = ReadU64(data, off);
  (void)sparse_stride;

  if (dimension > kMaxDimension) {
    return Status::Corruption("sstable dimension too large");
  }
  if (row_count > kMaxRowsPerSstable || live_row_count > row_count) {
    return Status::Corruption("sstable row_count invalid");
  }
  if (dimension > 0 && live_row_count >
                           (std::numeric_limits<size_t>::max() / dimension)) {
    return Status::Corruption("sstable vector block would overflow");
  }

  const size_t footer_off = data.size() - kFooterBytes;
  size_t foff = footer_off;
  uint32_t block_crc[kNumBlocks];
  for (size_t i = 0; i < kNumBlocks; ++i) block_crc[i] = ReadU32(data, foff);
  const uint32_t header_crc = ReadU32(data, foff);
  const uint32_t footer_magic = ReadU32(data, foff);
  const uint32_t footer_version = ReadU32(data, foff);
  if (footer_magic != kFooterMagic || footer_version != kFormatVersion) {
    return Status::Corruption("bad sstable footer");
  }
  if (Crc32(data.data(), kPreludeBytes) != header_crc) {
    return Status::Corruption("header crc mismatch");
  }

  BlockDesc descs[kNumBlocks];
  size_t doff = kHeaderBytes;
  for (size_t i = 0; i < kNumBlocks; ++i) {
    descs[i].offset = ReadU64(data, doff);
    descs[i].on_disk_len = ReadU32(data, doff);
    descs[i].compression = ReadU8(data, doff);
    ReadU8(data, doff);
    ReadU16(data, doff);
    if (descs[i].on_disk_len > 0) {
      if (descs[i].offset + descs[i].on_disk_len > footer_off) {
        return Status::Corruption("block overruns footer");
      }
      if (Crc32(data.data() + descs[i].offset, descs[i].on_disk_len) !=
          block_crc[i]) {
        return Status::Corruption("block crc mismatch");
      }
    }
  }

  auto reader = std::unique_ptr<SstableReader>(new SstableReader());
  reader->policy_ = policy;
  reader->mapped_ = file;
  reader->segment_id_ = segment_id;
  reader->row_count_ = row_count;
  reader->live_row_count_ = live_row_count;
  reader->dimension_ = dimension;
  reader->metric_ = static_cast<Metric>(metric_u8);
  reader->vector_encoding_ = vector_encoding;
  reader->sparse_stride_ = sparse_stride;

  // Unwrap block `bi` into `owned` when a heap copy is required; otherwise
  // return a view into the mapped file (uncompressed blocks only).
  auto unwrap = [&](size_t bi, std::string* owned) -> Result<std::string_view> {
    if (descs[bi].on_disk_len == 0) return std::string_view();
    const CompressionCodec codec =
        static_cast<CompressionCodec>(descs[bi].compression);
    const char* on_disk = data.data() + descs[bi].offset;
    if (codec == CompressionCodec::kNone) {
      if (descs[bi].on_disk_len < 4) {
        return Status::Corruption("block image too small");
      }
      size_t bo = 0;
      std::string_view img(on_disk, descs[bi].on_disk_len);
      const uint32_t plen = ReadU32(img, bo);
      if (bo + plen > img.size()) {
        return Status::Corruption("block length overrun");
      }
      return img.substr(bo, plen);
    }
    auto image =
        DecompressBlockImage(on_disk, descs[bi].on_disk_len, codec);
    if (!image.ok()) return image.status();
    *owned = std::move(image.value());
    if (owned->size() < 4) {
      return Status::Corruption("block image too small");
    }
    size_t bo = 0;
    const uint32_t plen = ReadU32(*owned, bo);
    if (bo + plen > owned->size()) {
      return Status::Corruption("block length overrun");
    }
    return std::string_view(owned->data() + bo, plen);
  };

  auto bloom_payload = unwrap(0, &reader->bloom_owned_);
  if (!bloom_payload.ok()) return bloom_payload.status();
  auto sparse_payload = unwrap(1, &reader->sparse_owned_);
  if (!sparse_payload.ok()) return sparse_payload.status();
  auto id_payload = unwrap(2, &reader->id_owned_);
  if (!id_payload.ok()) return id_payload.status();
  auto vector_payload = unwrap(3, &reader->vector_owned_);
  if (!vector_payload.ok()) return vector_payload.status();
  auto meta_payload = unwrap(4, &reader->meta_owned_);
  if (!meta_payload.ok()) return meta_payload.status();
  auto tags_payload = unwrap(5, &reader->tags_owned_);
  if (!tags_payload.ok()) return tags_payload.status();

  if (bloom_bits > 0 && !bloom_payload.value().empty()) {
    std::vector<uint8_t> bits(bloom_payload.value().begin(),
                              bloom_payload.value().end());
    reader->bloom_ = BloomFilter::FromBits(bloom_bits, bloom_hashes, bloom_seed,
                                           std::move(bits));
  }

  {
    const std::string_view payload = id_payload.value();
    size_t po = 0;
    reader->id_entries_.reserve(static_cast<size_t>(row_count));
    for (uint64_t i = 0; i < row_count; ++i) {
      IdEntry e;
      const uint16_t id_len = ReadU16(payload, po);
      e.id = std::string(payload.substr(po, id_len));
      po += id_len;
      e.flags = ReadU8(payload, po);
      ReadU8(payload, po);
      e.timestamp = ReadU64(payload, po);
      e.version = ReadU64(payload, po);
      e.vector_slot = ReadU32(payload, po);
      e.metadata_offset = ReadU32(payload, po);
      e.metadata_len = ReadU32(payload, po);
      ReadU32(payload, po);  // tag ordinal
      reader->id_entries_.push_back(std::move(e));
    }
  }

  // Vectors: prefer zero-copy mmap view; pin/copy only when policy demands.
  if (!vector_payload.value().empty() && live_row_count > 0 && dimension > 0) {
    const std::string_view vp = vector_payload.value();
    size_t vo = 0;
    const uint32_t pad = ReadU32(vp, vo);
    vo += pad;
    if (vo > vp.size()) {
      return Status::Corruption("sstable vector pad overrun");
    }
    const size_t packed_bytes = vp.size() - vo;
    const uint64_t expect =
        PackedPayloadBytes(vector_encoding, dimension, live_row_count);
    if (packed_bytes != expect) {
      return Status::Corruption("sstable vector payload size mismatch");
    }
    const auto* packed_ptr =
        reinterpret_cast<const uint8_t*>(vp.data() + vo);
    std::span<const uint8_t> packed_span(packed_ptr, packed_bytes);

    const bool can_view =
        reader->vector_owned_.empty() && policy.vectors != Residency::kPinned;
    Result<CompactVectorStore> packed = Status::Internal("unset");
    if (can_view) {
      // Keep the MappedFile alive via shared_ptr erase to void.
      std::shared_ptr<void> keep = file;
      packed = CompactVectorStore::FromMappedPayload(
          vector_encoding, dimension, live_row_count, packed_span,
          std::move(keep));
      const size_t vec_off =
          static_cast<size_t>(reinterpret_cast<const char*>(packed_ptr) -
                              data.data());
      if (policy.vectors == Residency::kCached) {
        file->Prefault(vec_off, packed_bytes);
      } else {
        file->AdviseRandom(vec_off, packed_bytes);
      }
    } else {
      std::vector<uint8_t> raw(packed_span.begin(), packed_span.end());
      packed = CompactVectorStore::FromPayload(vector_encoding, dimension,
                                               live_row_count, std::move(raw));
    }
    if (!packed.ok()) return packed.status();
    reader->packed_vectors_ =
        std::make_shared<CompactVectorStore>(std::move(packed.value()));
  }

  reader->metadata_blob_ = meta_payload.value();

  if (auto st = ParseTagsPayload(std::string(tags_payload.value()),
                                 static_cast<size_t>(row_count),
                                 &reader->row_tags_);
      !st.ok()) {
    return st;
  }

  if (!sparse_payload.value().empty()) {
    const std::string_view sp = sparse_payload.value();
    size_t so = 0;
    while (so + 10 <= sp.size()) {
      ReadU32(sp, so);
      ReadU32(sp, so);
      const uint16_t id_len = ReadU16(sp, so);
      if (so + id_len > sp.size()) break;
      std::string id(sp.substr(so, id_len));
      so += id_len;
      reader->sparse_.emplace_back(std::move(id), 0);
    }
  }

  return reader;
}

std::optional<Row> SstableReader::Get(const RowId& id) const {
  if (!MayContain(id)) return std::nullopt;
  auto it = std::lower_bound(
      id_entries_.begin(), id_entries_.end(), id,
      [](const IdEntry& e, const RowId& key) { return e.id < key; });
  if (it == id_entries_.end() || it->id != id) return std::nullopt;

  Row row;
  row.id = it->id;
  row.timestamp = it->timestamp;
  row.version = it->version;
  row.tombstone = (it->flags & 0x01) != 0;
  if (!row.tombstone && it->vector_slot != kNoVector && packed_vectors_ &&
      dimension_ > 0) {
    row.vector.assign(dimension_, 0.0f);
    if (!packed_vectors_->Decode(it->vector_slot, row.vector).ok()) {
      row.vector.clear();
    }
  }
  if (it->metadata_len > 0 &&
      it->metadata_offset + it->metadata_len <= metadata_blob_.size()) {
    row.metadata = std::string(
        metadata_blob_.substr(it->metadata_offset, it->metadata_len));
  }
  const size_t ordinal =
      static_cast<size_t>(std::distance(id_entries_.begin(), it));
  if (ordinal < row_tags_.size()) {
    row.tags = row_tags_[ordinal];
  }
  return row;
}

std::vector<Row> SstableReader::LoadAll() const {
  std::vector<Row> out;
  out.reserve(id_entries_.size());
  for (const auto& e : id_entries_) {
    if (auto row = Get(e.id)) out.push_back(std::move(*row));
  }
  return out;
}

std::vector<Row> SstableReader::TakeAll() {
  std::vector<Row> out = LoadAll();
  id_entries_.clear();
  id_entries_.shrink_to_fit();
  row_tags_.clear();
  row_tags_.shrink_to_fit();
  sparse_.clear();
  sparse_.shrink_to_fit();
  bloom_ = BloomFilter();
  packed_vectors_.reset();
  mapped_.reset();
  bloom_owned_.clear();
  sparse_owned_.clear();
  id_owned_.clear();
  vector_owned_.clear();
  meta_owned_.clear();
  tags_owned_.clear();
  metadata_blob_ = {};
  row_count_ = 0;
  live_row_count_ = 0;
  return out;
}

Result<SstableReader::SegmentPayload> SstableReader::ReleaseForSegment() {
  SegmentPayload out;
  out.segment_id = segment_id_;
  out.metric = metric_;
  out.encoding = vector_encoding_;
  out.packed = packed_vectors_;
  out.rows = std::make_shared<std::vector<Row>>();
  out.rows->reserve(id_entries_.size());
  auto slots = std::make_shared<std::vector<uint32_t>>();
  slots->reserve(id_entries_.size());

  for (size_t i = 0; i < id_entries_.size(); ++i) {
    IdEntry& e = id_entries_[i];
    Row row;
    row.id = std::move(e.id);
    row.timestamp = e.timestamp;
    row.version = e.version;
    row.tombstone = (e.flags & 0x01) != 0;
    if (e.metadata_len > 0 &&
        e.metadata_offset + e.metadata_len <= metadata_blob_.size()) {
      row.metadata = std::string(
          metadata_blob_.substr(e.metadata_offset, e.metadata_len));
    }
    if (i < row_tags_.size()) {
      row.tags = std::move(row_tags_[i]);
    }
    if (row.tombstone || e.vector_slot == kNoVector) {
      slots->push_back(0xFFFFFFFFu);
    } else {
      slots->push_back(e.vector_slot);
    }
    out.rows->push_back(std::move(row));
  }
  out.live_slots = std::move(slots);

  id_entries_.clear();
  row_tags_.clear();
  sparse_.clear();
  bloom_ = BloomFilter();
  packed_vectors_.reset();
  // Keep mapped_ alive via out.packed->keep_alive; drop reader handle.
  mapped_.reset();
  bloom_owned_.clear();
  sparse_owned_.clear();
  id_owned_.clear();
  vector_owned_.clear();
  meta_owned_.clear();
  tags_owned_.clear();
  metadata_blob_ = {};
  row_count_ = 0;
  live_row_count_ = 0;
  return out;
}

}  // namespace aster

