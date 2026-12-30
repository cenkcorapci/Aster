// Writing: assemble the small blocks in memory, compute where everything goes,
// then write front to back in one pass, streaming the vectors. Reading: check
// header, footer and CRCs, then hand out views of the mapped blocks. Section
// numbers (§) refer to docs/sstable-format.md.

#include "aster/storage/sstable.h"

#include <algorithm>
#include <cstring>
#include <limits>
#include <string_view>
#include <utility>

#include "aster/core/crc32.h"
#include "aster/core/features.h"
#include "aster/core/memory.h"
#include "aster/index/tags.h"
#include "aster/platform/mapped_file.h"
#include "aster/storage/atomic_file.h"
#include "aster/vector/vector_encoding.h"

#if ASTER_ENABLE_COMPRESSION
#include <lz4.h>
#include <zstd.h>
#endif

namespace aster {
namespace {

constexpr uint32_t kMagic = 0x41535453u;        // ASTS
constexpr uint32_t kFooterMagic = 0x41535446u;  // ASTF
constexpr uint16_t kFormatVersion = 1;
// Same layout, but the tag block may store rows as lists (§7.6).
constexpr uint16_t kTagListVersion = 2;
// Rows have named vectors, described in the vector block (§7.4). Tag blocks may
// have lists as well.
constexpr uint16_t kNamedVectorsVersion = 3;
// Rows have columns or expire: block 6 (§7.7). Vectors may be named or not, and
// tag blocks may have lists.
constexpr uint16_t kColumnsVersion = 4;
// Header value in place of an encoding when each named vector has its own.
constexpr uint8_t kNamedVectorsEncoding = 255;
constexpr size_t kHeaderBytes = 128;
constexpr size_t kDirectoryBytes = 112;                           // 7 * 16
constexpr size_t kPreludeBytes = kHeaderBytes + kDirectoryBytes;  // 240
constexpr size_t kFooterBytes = 40;
// In the order of the directory (§6): bloom filter, sparse index, ids, vectors,
// metadata, tags, columns. Code below uses these positions, 0 to 6.
constexpr size_t kNumBlocks = 7;
constexpr uint32_t kFlagHasTags = 1u << 1;
// Bounds on what a header may claim, checked before memory is reserved for it.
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
  for (int i = 0; i < 4; ++i)
    v |= static_cast<uint32_t>(ReadU8(b, off)) << (8 * i);
  return v;
}
uint64_t ReadU64(std::string_view b, size_t& off) {
  uint64_t v = 0;
  for (int i = 0; i < 8; ++i)
    v |= static_cast<uint64_t>(ReadU8(b, off)) << (8 * i);
  return v;
}
[[maybe_unused]] float ReadF32(std::string_view b, size_t& off) {
  const uint32_t u = ReadU32(b, off);
  float f;
  std::memcpy(&f, &u, 4);
  return f;
}

uint64_t Align8(uint64_t n) { return (n + 7) & ~uint64_t{7}; }

// A block larger than this is not compressed: reading it back would take a
// buffer of that size, on the word of the file alone.
constexpr size_t kMaxUncompressed = 256ull << 20;

Result<std::string> CompressBlockImage(const std::string& uncompressed,
                                       CompressionCodec codec) {
  if (codec == CompressionCodec::kNone) return uncompressed;
  if (uncompressed.size() > kMaxUncompressed) {
    return Status::InvalidArgument("block too large to compress");
  }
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
    const int n =
        LZ4_compress_default(uncompressed.data(), out.data(), src_size, bound);
    if (n <= 0) {
      return Status(StatusCode::kInternal, "lz4 compress failed");
    }
    out.resize(static_cast<size_t>(n));
    return out;
  }
  if (codec == CompressionCodec::kZstd) {
    const size_t bound = ZSTD_compressBound(uncompressed.size());
    std::string out(bound, '\0');
    const size_t n = ZSTD_compress(out.data(), bound, uncompressed.data(),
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

Result<std::string> DecompressBlockImage(const char* on_disk,
                                         size_t on_disk_len,
                                         CompressionCodec codec) {
  if (codec == CompressionCodec::kNone) {
    return std::string(on_disk, on_disk_len);
  }
#if !ASTER_ENABLE_COMPRESSION
  return Status::Corruption(
      "compressed block requires ASTER_ENABLE_COMPRESSION");
#else
  if (codec == CompressionCodec::kLz4) {
    // LZ4 does not store the size of the image, and too small a buffer looks
    // the same as damaged data. So try 8 times the input, at least 64 KiB, and
    // double that up to the most that LZ4 can make of the input: 255 times.
    if (on_disk_len > static_cast<size_t>(LZ4_MAX_INPUT_SIZE)) {
      return Status::Corruption("lz4 block too large");
    }
    const size_t most =
        std::min(std::max(on_disk_len * 255, size_t{65536}), kMaxUncompressed);
    size_t cap = std::min(std::max(on_disk_len * 8, size_t{65536}), most);
    for (;;) {
      std::string out(cap, '\0');
      const int n = LZ4_decompress_safe(on_disk, out.data(),
                                        static_cast<int>(on_disk_len),
                                        static_cast<int>(cap));
      if (n >= 0) {
        out.resize(static_cast<size_t>(n));
        return out;
      }
      if (cap >= most) break;
      cap = std::min(cap * 2, most);
    }
    return Status::Corruption("lz4 decompress failed");
  }
  if (codec == CompressionCodec::kZstd) {
    const unsigned long long frame_size =
        ZSTD_getFrameContentSize(on_disk, on_disk_len);
    size_t cap = 0;
    if (frame_size != ZSTD_CONTENTSIZE_ERROR &&
        frame_size != ZSTD_CONTENTSIZE_UNKNOWN &&
        frame_size <= kMaxUncompressed) {
      cap = static_cast<size_t>(frame_size);
    } else {
      cap = std::max(on_disk_len * 8, size_t{65536});
    }
    std::string out(cap, '\0');
    const size_t n = ZSTD_decompress(out.data(), cap, on_disk, on_disk_len);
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

// Every stride-th id with its position, plus the last one (§7.2).
std::string BuildSparsePayload(const RowTable& rows, uint32_t stride) {
  std::string payload;
  if (rows.size() == 0) return payload;
  auto emit = [&](uint32_t ordinal) {
    AppendU32(payload, ordinal);
    AppendU32(payload, rows.record_offset(ordinal));
    const std::string_view id = rows.id(ordinal);
    AppendU16(payload, static_cast<uint16_t>(id.size()));
    payload.append(id);
  };
  emit(0);
  for (uint64_t i = stride; i < rows.size(); i += stride) {
    emit(static_cast<uint32_t>(i));
  }
  if ((rows.size() - 1) % stride != 0) emit(rows.size() - 1);
  return payload;
}

// Storing the rows of a tag as a list needs a newer format version, so files
// keep to bitsets, readable by any release, as long as those stay small.
bool StoresTagLists(const TagIndex& tags) {
  constexpr size_t kSmall = size_t{1} << 20;
  const size_t bitsets = tags.PayloadBytes(false);
  return bitsets > kSmall && tags.PayloadBytes(true) < bitsets / 2;
}

// Reads the description of named vectors from the padding of a vector block.
Result<VectorLayout> ParseLayout(std::string_view pad) {
  size_t off = 0;
  const uint32_t count = pad.size() < 4 ? 0 : ReadU32(pad, off);
  if (count == 0 || count > VectorLayout::kMaxParts ||
      pad.size() < 4 + size_t{count} * 8) {
    return Status::Corruption("sstable vector layout damaged");
  }
  std::vector<VectorLayout::Part> parts(count);
  for (VectorLayout::Part& part : parts) {
    part.dimension = ReadU32(pad, off);
    const uint32_t encoding = ReadU32(pad, off);
    if (part.dimension == 0 || part.dimension > kMaxDimension ||
        encoding > 255 ||
        !IsKnownVectorEncoding(static_cast<uint8_t>(encoding))) {
      return Status::Corruption("sstable vector layout damaged");
    }
    part.encoding = static_cast<VectorEncoding>(encoding);
  }
  return VectorLayout(std::move(parts));
}

// A block on its way to disk: u32 payload length, then the payload.
struct Block {
  std::string head;
  std::string_view body;
  std::string owned;  // backs `body` unless that views something else

  size_t size() const { return head.size() + body.size(); }
  void Set(std::string payload) {
    owned = std::move(payload);
    View(owned);
  }
  void View(std::string_view payload) {
    AppendU32(head, static_cast<uint32_t>(payload.size()));
    body = payload;
  }
};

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
    auto encoded =
        EncodeVector(options.vector_encoding, rows[row].vector,
                     {reinterpret_cast<uint8_t*>(out->data()) + begin, stride});
    return encoded.ok() ? Status::Ok() : encoded.status();
  };
  RowTableBuilder table;
  table.Reserve(rows.size());
  for (const Row& row : rows) {
    table.Add(row.id, StampOf(row), row.tombstone, row.metadata);
    for (const std::string& tag : row.tags) table.AddTag(tag);
  }
  auto encoded = std::move(table).Finish();
  if (!encoded.ok()) return encoded.status();
  return WriteSstable(path, segment_id, metric, *encoded.value(), vectors,
                      options);
}

Status WriteSstable(const std::string& path, uint64_t segment_id, Metric metric,
                    const RowTable& rows, const SstableVectors& vectors,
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
  for (uint32_t i = 1; i < rows.size(); ++i) {
    if (rows.id(i) <= rows.id(i - 1)) {
      return Status::InvalidArgument("rows must be sorted unique by id");
    }
  }

  const uint64_t live = rows.live_size();
  uint64_t min_ts = 0, max_ts = 0;
  for (uint32_t i = 0; i < rows.size(); ++i) {
    const uint64_t timestamp = rows.stamp(i).timestamp;
    if (min_ts == 0 || timestamp < min_ts) min_ts = timestamp;
    if (timestamp > max_ts) max_ts = timestamp;
  }
  const bool named = vectors.layout.named();
  const VectorLayout layout =
      named ? vectors.layout
            : VectorLayout(options.vector_encoding, vectors.dimension);
  const uint32_t dimension = live == 0 ? 0 : layout.dimension();

  BloomFilter bloom(64, 1, 0);
  if (rows.size() > 0) {
    bloom = BloomFilter::ForKeyCount(rows.size());
    for (uint32_t i = 0; i < rows.size(); ++i) bloom.Add(rows.id(i));
  }

  // Every block but the vectors is small enough to assemble in memory.
  Block blocks[kNumBlocks];
  blocks[0].Set(BuildBloomPayload(bloom));
  const uint32_t sparse_stride = std::max(options.sparse_stride, 1u);
  blocks[1].Set(BuildSparsePayload(rows, sparse_stride));
  blocks[2].View(rows.records());
  if (rows.size() > 0) blocks[4].View(rows.metadata_block());
  const bool has_tags = !rows.tag_index().empty();
  const bool tag_lists = StoresTagLists(rows.tag_index());
  const std::string_view columns = rows.columns().payload();
  const uint16_t version = !columns.empty() ? kColumnsVersion
                           : named          ? kNamedVectorsVersion
                           : tag_lists      ? kTagListVersion
                                            : kFormatVersion;
  const size_t tag_bytes = rows.tag_index().PayloadBytes(tag_lists);
  if (tag_bytes > kMaxSstableFileBytes / 2) {
    return Status::InvalidArgument("tags exceed the sstable size limit");
  }
  if (has_tags) blocks[5].Set(rows.tag_index().SerializePayload(tag_lists));
  if (!columns.empty()) blocks[6].View(columns);

  // Vector block image: [u32 payload_len][u32 pad][pad zeros][codes], padded
  // so that codes start 32-aligned when the block does. The padding holds the
  // layout of named vectors.
  std::string vector_pad;
  if (named) {
    AppendU32(vector_pad, static_cast<uint32_t>(layout.parts().size()));
    for (const VectorLayout::Part& part : layout.parts()) {
      AppendU32(vector_pad, part.dimension);
      AppendU32(vector_pad, static_cast<uint32_t>(part.encoding));
    }
  }
  // 4 bytes of length and 4 of pad size precede the padding: 4 + 4 + 24 = 32.
  while (vector_pad.size() % 32 != 24) vector_pad.push_back('\0');
  const bool has_vectors = live > 0 && dimension > 0;
  const uint64_t codes_bytes =
      has_vectors ? uint64_t{layout.stride()} * live : 0;
  const uint64_t vector_payload_bytes = 4 + vector_pad.size() + codes_bytes;
  if (vector_payload_bytes > kMaxSstableFileBytes ||
      rows.records().size() > kMaxSstableFileBytes ||
      rows.metadata_block().size() > kMaxSstableFileBytes) {
    return Status::InvalidArgument("rows exceed the sstable size limit");
  }
  std::string vector_prefix;
  if (has_vectors) {
    AppendU32(vector_prefix, static_cast<uint32_t>(vector_payload_bytes));
    AppendU32(vector_prefix, static_cast<uint32_t>(vector_pad.size()));
    vector_prefix.append(vector_pad);
  }
  // Feeds the codes to `sink` in chunks.
  const auto stream_codes = [&](auto&& sink) -> Status {
    constexpr size_t kChunkBytes = size_t{1} << 20;
    std::string chunk;
    uint64_t total = 0;
    for (uint32_t i = 0; i < rows.size(); ++i) {
      if (rows.tombstone(i)) continue;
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

  uint64_t vector_on_disk =
      has_vectors ? vector_prefix.size() + codes_bytes : 0;
  // A compressed block is built in memory as a whole, vectors included, since
  // its size has to be known for the directory.
  if (codec != CompressionCodec::kNone) {
    for (size_t i = 0; i < kNumBlocks; ++i) {
      if (i == 6) continue;  // compressed already, and read in place
      Block& block = blocks[i];
      std::string image = std::move(block.head);
      if (i == 3 && has_vectors) {
        image = vector_prefix;
        if (auto st = stream_codes([&](const std::string& chunk) {
              image.append(chunk);
              return Status::Ok();
            });
            !st.ok()) {
          return st;
        }
      }
      image.append(block.body);
      block = Block{};
      if (image.empty()) continue;
      auto compressed = CompressBlockImage(image, codec);
      if (!compressed.ok()) return compressed.status();
      block.owned = std::move(compressed).value();
      block.body = block.owned;
    }
    vector_on_disk = blocks[3].size();
  }

  // Lay out the blocks. Only sizes are needed for that, not the vectors.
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
    descs[i].compression = len == 0 || i == 6 ? 0 : static_cast<uint8_t>(codec);
    cursor += len;
  }
  const uint64_t footer_offset = Align8(cursor);
  if (footer_offset + kFooterBytes > kMaxSstableFileBytes) {
    return Status::InvalidArgument("rows exceed the sstable size limit");
  }

  // Header and directory (§5, §6).
  std::string prelude;
  AppendU32(prelude, kMagic);
  AppendU16(prelude, version);
  AppendU16(prelude, static_cast<uint16_t>(kHeaderBytes));
  AppendU32(prelude, has_tags ? kFlagHasTags : 0);  // HAS_TREE=0
  AppendU32(prelude, dimension);
  AppendU8(prelude, static_cast<uint8_t>(metric));
  AppendU8(prelude, named ? kNamedVectorsEncoding
                          : static_cast<uint8_t>(options.vector_encoding));
  AppendU16(prelude, 0);
  AppendU64(prelude, segment_id);
  AppendU64(prelude, rows.size());
  AppendU64(prelude, live);
  AppendU64(prelude, rows.size() == 0 ? 0 : min_ts);
  AppendU64(prelude, rows.size() == 0 ? 0 : max_ts);
  AppendU32(prelude, sparse_stride);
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

  // Blocks with their padding, then the footer with the CRCs (§8, §9).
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
    const auto append = [&](std::string_view data) {
      crc = Crc32Extend(crc, data.data(), data.size());
      return file.Append(data);
    };
    Status st = Status::Ok();
    if (i == 3 && has_vectors && codec == CompressionCodec::kNone) {
      st = append(vector_prefix);
      if (st.ok()) st = stream_codes(append);
    } else {
      st = append(blocks[i].head);
      if (st.ok()) st = append(blocks[i].body);
    }
    if (!st.ok()) return st;
    AppendU32(footer, crc);
    written = descs[i].offset + descs[i].on_disk_len;
  }
  AppendU32(footer, Crc32(prelude.data(), prelude.size()));
  AppendU32(footer, kFooterMagic);
  AppendU32(footer, version);
  if (auto st =
          file.Append(std::string(footer_offset - written, '\0') + footer);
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
  if (version != kFormatVersion && version != kTagListVersion &&
      version != kNamedVectorsVersion && version != kColumnsVersion) {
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
  const bool named = encoding_u8 == kNamedVectorsEncoding;
  if (named ? version != kNamedVectorsVersion && version != kColumnsVersion
            : !IsKnownVectorEncoding(encoding_u8)) {
    return Status::Corruption("unsupported vector encoding");
  }
  const VectorEncoding vector_encoding =
      named ? VectorEncoding::kFloat32
            : static_cast<VectorEncoding>(encoding_u8);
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

  // The header is not verified yet; none of these values is used for more than
  // these checks until its CRC below has matched.
  if (dimension > kMaxDimension) {
    return Status::Corruption("sstable dimension too large");
  }
  if (row_count > kMaxRowsPerSstable || live_row_count > row_count) {
    return Status::Corruption("sstable row_count invalid");
  }
  if (dimension > 0 &&
      live_row_count > (std::numeric_limits<size_t>::max() / dimension)) {
    return Status::Corruption("sstable vector block would overflow");
  }

  // Footer first: it holds the CRCs of everything else.
  const size_t footer_off = data.size() - kFooterBytes;
  size_t foff = footer_off;
  uint32_t block_crc[kNumBlocks];
  for (size_t i = 0; i < kNumBlocks; ++i) block_crc[i] = ReadU32(data, foff);
  const uint32_t header_crc = ReadU32(data, foff);
  const uint32_t footer_magic = ReadU32(data, foff);
  const uint32_t footer_version = ReadU32(data, foff);
  if (footer_magic != kFooterMagic || footer_version != version) {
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
      if (descs[i].offset > footer_off ||
          descs[i].on_disk_len > footer_off - descs[i].offset) {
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
  reader->segment_id_ = segment_id;
  reader->row_count_ = row_count;
  reader->dimension_ = dimension;
  reader->metric_ = static_cast<Metric>(metric_u8);
  reader->vector_encoding_ = vector_encoding;

  // Decompressed blocks; views of the mapped file stay valid without them.
  struct Blocks {
    std::shared_ptr<MappedFile> file;
    std::string owned[kNumBlocks];
  };
  auto blocks = std::make_shared<Blocks>();
  blocks->file = file;

  // Unwrap block `bi` into `owned` when a heap copy is required; otherwise
  // return a view into the mapped file (uncompressed blocks only).
  auto unwrap = [&](size_t bi) -> Result<std::string_view> {
    std::string* owned = &blocks->owned[bi];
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
    auto image = DecompressBlockImage(on_disk, descs[bi].on_disk_len, codec);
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

  auto bloom_payload = unwrap(0);
  if (!bloom_payload.ok()) return bloom_payload.status();
  // Block 1, the sparse index, is for readers that do not map the file.
  auto id_payload = unwrap(2);
  if (!id_payload.ok()) return id_payload.status();
  auto vector_payload = unwrap(3);
  if (!vector_payload.ok()) return vector_payload.status();
  auto meta_payload = unwrap(4);
  if (!meta_payload.ok()) return meta_payload.status();
  auto tags_payload = unwrap(5);
  if (!tags_payload.ok()) return tags_payload.status();
  // Older versions reserved the block and left it empty.
  auto column_payload = version == kColumnsVersion
                            ? unwrap(6)
                            : Result<std::string_view>(std::string_view());
  if (!column_payload.ok()) return column_payload.status();

  if (bloom_bits > 0 && !bloom_payload.value().empty()) {
    if (bloom_payload.value().size() * 8 < bloom_bits) {
      return Status::Corruption("sstable bloom filter truncated");
    }
    std::vector<uint8_t> bits(bloom_payload.value().begin(),
                              bloom_payload.value().end());
    reader->bloom_ = BloomFilter::FromBits(bloom_bits, bloom_hashes, bloom_seed,
                                           std::move(bits));
  }

  // Vectors: prefer zero-copy mmap view; pin/copy only when policy demands.
  if (!vector_payload.value().empty() && live_row_count > 0 && dimension > 0) {
    const std::string_view vp = vector_payload.value();
    size_t vo = 0;
    if (vp.size() < 4) return Status::Corruption("sstable vectors truncated");
    const uint32_t pad = ReadU32(vp, vo);
    if (pad > vp.size() - vo) {
      return Status::Corruption("sstable vector pad overrun");
    }
    VectorLayout layout(vector_encoding, dimension);
    if (named) {
      auto parsed = ParseLayout(vp.substr(vo, pad));
      if (!parsed.ok()) return parsed.status();
      layout = std::move(parsed).value();
      if (layout.dimension() != dimension) {
        return Status::Corruption("sstable vector layout damaged");
      }
    }
    vo += pad;
    const size_t packed_bytes = vp.size() - vo;
    const uint64_t expect = uint64_t{layout.stride()} * live_row_count;
    if (packed_bytes != expect) {
      return Status::Corruption("sstable vector payload size mismatch");
    }
    const auto* packed_ptr = reinterpret_cast<const uint8_t*>(vp.data() + vo);
    std::span<const uint8_t> packed_span(packed_ptr, packed_bytes);

    const bool can_view =
        blocks->owned[3].empty() && policy.vectors != Residency::kPinned;
    Result<CompactVectorStore> packed = Status::Internal("unset");
    if (can_view) {
      // Keep the MappedFile alive via shared_ptr erase to void.
      std::shared_ptr<void> keep = file;
      packed = CompactVectorStore::FromMappedPayload(
          layout, live_row_count, packed_span, std::move(keep));
      const size_t vec_off = static_cast<size_t>(
          reinterpret_cast<const char*>(packed_ptr) - data.data());
      if (policy.vectors == Residency::kCached) {
        file->Prefault(vec_off, packed_bytes);
      } else {
        file->AdviseRandom(vec_off, packed_bytes);
      }
    } else {
      std::vector<uint8_t> raw(packed_span.begin(), packed_span.end());
      packed = CompactVectorStore::FromPayload(layout, live_row_count,
                                               std::move(raw));
    }
    if (!packed.ok()) return packed.status();
    reader->packed_vectors_ =
        std::make_shared<CompactVectorStore>(std::move(packed.value()));
  }

  bool damaged = false;
  TagIndex tags = TagIndex::ParsePayload(
      tags_payload.value(), static_cast<uint32_t>(row_count), &damaged);
  // Version 1 writers did not check tag lengths, and such files must open.
  if (damaged && version != kFormatVersion) {
    return Status::Corruption("sstable tags damaged");
  }
  for (size_t i : {0, 3, 5}) FreeStorage(blocks->owned[i]);  // parsed or copied
  std::string_view records = id_payload.value();
  std::string_view metadata = meta_payload.value();
  std::string_view columns = column_payload.value();
  // Pinned: copy what is still viewed, and let go of the file. The columns are
  // read at random and only as needed, so otherwise they stay in the file.
  if (policy.vectors == Residency::kPinned && blocks->owned[2].empty() &&
      blocks->owned[4].empty()) {
    blocks->owned[2] = records;
    blocks->owned[4] = metadata;
    records = blocks->owned[2];
    metadata = blocks->owned[4];
    if (blocks->owned[6].empty()) blocks->owned[6] = columns;
    columns = blocks->owned[6];
    blocks->file.reset();
  } else if (!columns.empty() && blocks->owned[6].empty()) {
    file->AdviseRandom(static_cast<size_t>(columns.data() - data.data()),
                       columns.size());
  }
  auto rows =
      RowTable::FromEncoded(records, metadata, static_cast<uint32_t>(row_count),
                            std::move(tags), std::move(blocks), columns);
  if (!rows.ok()) return rows.status();
  reader->rows_ = std::move(rows).value();
  if (reader->rows_->live_size() != live_row_count) {
    return Status::Corruption("sstable live row count mismatch");
  }
  return reader;
}

Row SstableReader::MaterializeRow(uint32_t row) const {
  Row out = rows_->Materialize(row);
  const uint32_t slot = rows_->slot(row);
  if (!out.tombstone && slot != RowTable::kNoSlot && packed_vectors_ &&
      dimension_ > 0) {
    out.vector.assign(dimension_, 0.0f);
    if (!packed_vectors_->Decode(slot, out.vector).ok()) out.vector.clear();
  }
  return out;
}

std::optional<Row> SstableReader::Get(const RowId& id) const {
  if (rows_ == nullptr || !MayContain(id)) return std::nullopt;
  const uint32_t row = rows_->Find(id);
  if (row == RowTable::kNoRow) return std::nullopt;
  return MaterializeRow(row);
}

std::vector<Row> SstableReader::LoadAll() const {
  std::vector<Row> out;
  if (rows_ == nullptr) return out;
  out.reserve(rows_->size());
  for (uint32_t i = 0; i < rows_->size(); ++i) out.push_back(MaterializeRow(i));
  return out;
}

void SstableReader::Clear() {
  bloom_ = BloomFilter();
  rows_.reset();
  packed_vectors_.reset();
  row_count_ = 0;
}

std::vector<Row> SstableReader::TakeAll() {
  std::vector<Row> out = LoadAll();
  Clear();
  return out;
}

Result<SstableReader::SegmentPayload> SstableReader::ReleaseForSegment() {
  if (rows_ == nullptr) return Status::InvalidArgument("reader is empty");
  SegmentPayload out;
  out.segment_id = segment_id_;
  out.metric = metric_;
  out.encoding = vector_encoding_;
  auto slots = std::make_shared<std::vector<uint32_t>>(rows_->size());
  for (uint32_t i = 0; i < rows_->size(); ++i) (*slots)[i] = rows_->slot(i);
  out.live_slots = std::move(slots);
  out.packed = std::move(packed_vectors_);
  out.rows = std::move(rows_);
  Clear();
  return out;
}

}  // namespace aster
