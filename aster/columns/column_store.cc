// The layouts of the streams come first, then reading, then writing. Numbers
// are read at random without unpacking a block; strings go through a dictionary
// or a chunk (docs/sstable-format.md, section 7.7).

#include "aster/columns/column_store.h"

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <limits>
#include <unordered_map>
#include <utility>

#include "aster/columns/bit_pack.h"
#include "aster/core/features.h"

#if ASTER_ENABLE_COMPRESSION && !defined(ASTER_BAREMETAL)
#define ASTER_COLUMN_ZSTD 1
#include <zstd.h>
#else
#define ASTER_COLUMN_ZSTD 0
#endif

namespace aster {
namespace {

// Payload: [u32 rows][u32 streams], per stream a directory entry
// [u8 column][u8 kind][u16 0][u32 0][u64 offset][u64 length], then the streams,
// each at a multiple of 8.
constexpr size_t kHeadBytes = 8;
constexpr size_t kEntryBytes = 24;

// Numbers: [block headers][blocks]. Header: [i64 base][u32 offset][u8 mode]
// [u8 bits][u8 exponent][u8 0].
constexpr uint32_t kBlockRows = 1024;
constexpr size_t kBlockHeadBytes = 16;
constexpr size_t kPresenceBytes = kBlockRows / 8;
enum Mode : uint8_t {
  kNothing = 0,     // no row has a value
  kPacked = 1,      // base + number
  kPackedGaps = 2,  // 0: no value, else base + number - 1
  kRaw64 = 3,       // presence bits, 8 bytes each
  kRaw32 = 4,       // presence bits, float32
};

// Decimals: a double is stored as whole number / 10^exponent when that division
// gives back exactly the same double.
constexpr double kPowers[] = {1e0, 1e1, 1e2,  1e3,  1e4,  1e5,  1e6, 1e7,
                              1e8, 1e9, 1e10, 1e11, 1e12, 1e13, 1e14};
constexpr size_t kMaxExponent = 14;

// Chunks: [u32 chunks], per chunk [u32 first row][u32 offset], an entry with
// the number of rows and the end, then the chunks: [u8 codec], then lengths
// (varint, 0: no value, else + 1) and bytes.
constexpr size_t kChunkBytes = 8 << 10;
constexpr uint32_t kAbsent = 1u << 31;  // Reader::Chunk::begins
constexpr uint32_t kChunkRows = 1024;
constexpr size_t kMaxChunkImage = size_t{16} << 20;
constexpr int kZstdLevel = 3;

// Dictionary: [u32 values][u32 bytes][u32 offsets, values + 1][bytes][0..7
// zeros][codes as numbers].
// A builder that finds more, or longer, distinct values writes chunks.
constexpr size_t kMaxDictionary = 65535;
constexpr size_t kMaxDictionaryBytes = size_t{1} << 20;

void Align8(std::string* out) { out->resize((out->size() + 7) / 8 * 8, '\0'); }

const uint8_t* Bytes(std::string_view s) {
  return reinterpret_cast<const uint8_t*>(s.data());
}

// v = i / 10^exponent, exactly. Up to 2^53 every whole number is a double.
bool AsDecimal(double v, size_t exponent, int64_t* i) {
  const double scaled = v * kPowers[exponent];
  if (!(std::fabs(scaled) < 9007199254740992.0)) return false;
  *i = std::llround(scaled);
  return static_cast<double>(*i) / kPowers[exponent] == v;
}

std::string_view BlockHead(std::string_view stream, uint32_t block) {
  return stream.substr(size_t{block} * kBlockHeadBytes, kBlockHeadBytes);
}

uint32_t BlocksOf(uint32_t rows) {
  return (rows + kBlockRows - 1) / kBlockRows;
}

// The bits of a number, or nullopt. CheckNumbers() has made sure that all
// blocks are inside the stream.
std::optional<int64_t> NumberAt(std::string_view stream, uint32_t row,
                                bool doubles) {
  const uint8_t* head =
      Bytes(stream) + size_t{row / kBlockRows} * kBlockHeadBytes;
  const auto base = LoadLe<uint64_t>(head);
  const uint8_t* data = Bytes(stream) + LoadLe<uint32_t>(head + 8);
  const uint32_t i = row % kBlockRows;
  uint64_t v = 0;
  switch (head[12]) {
    case kPacked:
      v = base + PackedAt(data, i, head[13]);
      break;
    case kPackedGaps:
      v = PackedAt(data, i, head[13]);
      if (v == 0) return std::nullopt;
      v += base - 1;
      break;
    case kRaw64:
    case kRaw32:
      if ((data[i / 8] >> (i % 8) & 1) == 0) return std::nullopt;
      data += kPresenceBytes;
      if (head[12] == kRaw64) {
        return static_cast<int64_t>(LoadLe<uint64_t>(data + 8 * size_t{i}));
      }
      return std::bit_cast<int64_t>(static_cast<double>(
          std::bit_cast<float>(LoadLe<uint32_t>(data + 4 * size_t{i}))));
    default:
      return std::nullopt;
  }
  if (!doubles) return static_cast<int64_t>(v);
  return std::bit_cast<int64_t>(static_cast<double>(static_cast<int64_t>(v)) /
                                kPowers[head[14]]);
}

bool CheckNumbers(std::string_view stream, uint32_t rows) {
  const uint32_t blocks = BlocksOf(rows);
  if (stream.size() < blocks * kBlockHeadBytes) return false;
  for (uint32_t b = 0; b < blocks; ++b) {
    const uint8_t* head = Bytes(BlockHead(stream, b));
    const uint32_t offset = LoadLe<uint32_t>(head + 8);
    size_t size = 0;
    switch (head[12]) {
      case kNothing:
        continue;
      case kPacked:
      case kPackedGaps:
        if (head[13] > 64 || head[14] > kMaxExponent) return false;
        // The last block is padded to full size as well.
        size = PackedBytes(kBlockRows, head[13]) + kPackPadding;
        break;
      case kRaw64:
        size = kPresenceBytes + 8 * kBlockRows;
        break;
      case kRaw32:
        size = kPresenceBytes + 4 * kBlockRows;
        break;
      default:
        return false;
    }
    if (offset > stream.size() || size > stream.size() - offset) return false;
  }
  return true;
}

// The first byte of a chunk is the codec: 0 as it is, 1 zstd.
bool Unpack(std::string_view chunk, std::string* image) {
  if (chunk.empty()) return false;
  const std::string_view body = chunk.substr(1);
  if (chunk[0] == 0) {
    image->assign(body);
    return true;
  }
#if ASTER_COLUMN_ZSTD
  if (chunk[0] != 1) return false;
  const auto size = ZSTD_getFrameContentSize(body.data(), body.size());
  if (size > kMaxChunkImage) return false;  // unknown and damaged ones too
  image->resize(size);
  // One per thread: setting up a context costs more than a small chunk.
  struct Context {
    ZSTD_DCtx* zstd = ZSTD_createDCtx();
    ~Context() { ZSTD_freeDCtx(zstd); }
  };
  thread_local const Context context;
  return ZSTD_decompressDCtx(context.zstd, image->data(), image->size(),
                             body.data(), body.size()) == size;
#else
  return false;
#endif
}

}  // namespace

// ---------------------------------------------------------------------------
// Reading
// ---------------------------------------------------------------------------

Result<ColumnStore> ColumnStore::Parse(std::string_view payload,
                                       uint32_t rows) {
  ColumnStore store;
  store.payload_ = payload;
  store.rows_ = rows;
  if (payload.empty()) return store;
  const Status damaged = Status::Corruption("column block damaged");
  if (payload.size() < kHeadBytes) return damaged;
  const uint8_t* p = Bytes(payload);
  const uint32_t count = LoadLe<uint32_t>(p + 4);
  if (LoadLe<uint32_t>(p) != rows || count > 2 * 256 ||
      payload.size() < kHeadBytes + count * kEntryBytes) {
    return damaged;
  }
  for (uint32_t i = 0; i < count; ++i) {
    const uint8_t* entry = p + kHeadBytes + i * kEntryBytes;
    const auto offset = LoadLe<uint64_t>(entry + 8);
    const auto length = LoadLe<uint64_t>(entry + 16);
    if (offset > payload.size() || length > payload.size() - offset) {
      return damaged;
    }
    Stream stream;
    stream.column = entry[0];
    stream.kind = static_cast<Kind>(entry[1]);
    stream.bytes = payload.substr(offset, length);
    if (!store.CheckStream(stream)) return damaged;
    store.streams_.push_back(stream);
  }
  return store;
}

bool ColumnStore::CheckStream(const Stream& stream) const {
  const std::string_view s = stream.bytes;
  const uint8_t* p = Bytes(s);
  switch (stream.kind) {
    case Kind::kInts:
    case Kind::kDoubles:
      return CheckNumbers(s, rows_);
    case Kind::kDictionary: {
      if (s.size() < 8) return false;
      const uint64_t values = LoadLe<uint32_t>(p);
      const uint64_t bytes = LoadLe<uint32_t>(p + 4);
      const uint64_t begin = 8 + 4 * (values + 1);
      const uint64_t codes = (begin + bytes + 7) / 8 * 8;
      if (values > kMaxDictionary || codes > s.size()) return false;
      uint32_t last = 0;
      for (uint64_t i = 0; i <= values; ++i) {
        const auto offset = LoadLe<uint32_t>(p + 8 + 4 * i);
        if (offset < last || offset > bytes) return false;
        last = offset;
      }
      return CheckNumbers(s.substr(codes), rows_);
    }
    case Kind::kChunks: {
      if (s.size() < 4) return false;
      const uint64_t chunks = LoadLe<uint32_t>(p);
      if (s.size() < 4 + 8 * (chunks + 1)) return false;
      uint32_t row = 0, offset = 0;
      for (uint64_t i = 0; i <= chunks; ++i) {
        const auto r = LoadLe<uint32_t>(p + 4 + 8 * i);
        const auto o = LoadLe<uint32_t>(p + 8 + 8 * i);
        if (r < row || o < offset || o > s.size() || (i == 0 && r != 0)) {
          return false;
        }
        row = r;
        offset = o;
      }
      return row == rows_;
    }
    case Kind::kPostings:
      return true;  // PostingIndex::Parse() looks at it
  }
  return false;
}

const ColumnStore::Stream* ColumnStore::Find(size_t column) const {
  for (const Stream& stream : streams_) {
    if (stream.column == column && stream.kind != Kind::kPostings) {
      return &stream;
    }
  }
  return nullptr;
}

std::string_view ColumnStore::Postings(size_t column) const {
  for (const Stream& stream : streams_) {
    if (stream.column == column && stream.kind == Kind::kPostings) {
      return stream.bytes;
    }
  }
  return {};
}

uint64_t ColumnStore::BytesBefore(uint32_t row) const {
  uint64_t even = payload_.size();  // spread evenly over the rows
  uint64_t bytes = 0;
  for (const Stream& stream : streams_) {
    if (stream.kind != Kind::kChunks) continue;
    // Long values: rows can differ a lot.
    even -= stream.bytes.size();
    const uint8_t* const heads = Bytes(stream.bytes) + 4;
    uint32_t low = 0;
    uint32_t high = LoadLe<uint32_t>(heads - 4);  // the last chunk before `row`
    if (high == 0) continue;
    while (high - low > 1) {
      const uint32_t middle = low + (high - low) / 2;
      (LoadLe<uint32_t>(heads + 8 * size_t{middle}) <= row ? low : high) =
          middle;
    }
    const uint8_t* const head = heads + 8 * size_t{low};
    const uint64_t first = LoadLe<uint32_t>(head);
    const uint64_t from = LoadLe<uint32_t>(head + 4);
    const uint64_t end = LoadLe<uint32_t>(head + 8);
    const uint64_t to = LoadLe<uint32_t>(head + 12);
    bytes += from;
    if (end > first) bytes += (to - from) * (row - first) / (end - first);
  }
  return rows_ == 0 ? bytes : bytes + even * row / rows_;
}

size_t ColumnStore::ColumnBytes(size_t column) const {
  const Stream* stream = Find(column);
  return stream == nullptr ? 0 : stream->bytes.size();
}

int64_t ColumnStore::Int(size_t column, uint32_t row) const {
  const Stream* stream = Find(column);
  if (stream == nullptr || stream->kind != Kind::kInts || row >= rows_) {
    return 0;
  }
  return NumberAt(stream->bytes, row, false).value_or(0);
}

bool ColumnStore::Get(size_t column, uint32_t row, std::string* value) const {
  const Stream* stream = Find(column);
  return stream != nullptr && row < rows_ && GetFrom(*stream, row, value);
}

bool ColumnStore::GetFrom(const Stream& stream, uint32_t row,
                          std::string* value, Reader::Chunk* kept) const {
  const std::string_view s = stream.bytes;
  const uint8_t* p = Bytes(s);
  switch (stream.kind) {
    case Kind::kInts:
    case Kind::kDoubles: {
      const auto bits = NumberAt(s, row, stream.kind == Kind::kDoubles);
      if (!bits) return false;
      *value = IntValue(*bits);
      return true;
    }
    case Kind::kDictionary: {
      const uint64_t values = LoadLe<uint32_t>(p);
      const uint64_t begin = 8 + 4 * (values + 1);
      const uint64_t codes = (begin + LoadLe<uint32_t>(p + 4) + 7) / 8 * 8;
      const auto code = NumberAt(s.substr(codes), row, false);
      if (!code || *code < 0 || static_cast<uint64_t>(*code) >= values) {
        return false;
      }
      const uint8_t* offsets = p + 8 + 4 * *code;
      const auto from = LoadLe<uint32_t>(offsets);
      value->assign(
          s.substr(begin + from, LoadLe<uint32_t>(offsets + 4) - from));
      return true;
    }
    case Kind::kChunks: {
      // Last chunk that begins at or before the row.
      size_t low = 0, high = LoadLe<uint32_t>(p);
      const auto first = [&](size_t i) {
        return LoadLe<uint32_t>(p + 4 + 8 * i);
      };
      while (high - low > 1) {
        const size_t middle = (low + high) / 2;
        (first(middle) <= row ? low : high) = middle;
      }
      const auto from = LoadLe<uint32_t>(p + 8 + 8 * low);
      const auto to = LoadLe<uint32_t>(p + 16 + 8 * low);
      const std::string_view chunk = s.substr(from, to - from);
      const uint32_t rows = first(low + 1) - first(low);
      if (kept != nullptr) {
        if (kept->of != chunk.data() && !Unfold(chunk, rows, kept))
          return false;
        const uint32_t i = row - first(low);
        if (i + 1 >= kept->begins.size()) return false;
        const uint32_t begin = kept->begins[i] & ~kAbsent;
        if ((kept->begins[i] & kAbsent) != 0) return false;
        const uint32_t end = kept->begins[i + 1] & ~kAbsent;
        value->assign(kept->image, begin, end - begin);
        return true;
      }
      // A single value: skip the values before it by adding up their lengths.
      thread_local std::string image;
      if (!Unpack(chunk, &image)) return false;
      std::string_view rest = image;
      uint64_t skip = 0, length = 0;
      for (uint32_t i = 0; i < rows; ++i) {
        uint64_t size = 0;
        if (!ReadVarint(&rest, &size)) return false;
        if (i < row - first(low)) skip += size == 0 ? 0 : size - 1;
        if (i == row - first(low)) length = size;
      }
      if (length == 0 || skip > rest.size() ||
          length - 1 > rest.size() - skip) {
        return false;
      }
      value->assign(rest.substr(skip, length - 1));
      return true;
    }
    case Kind::kPostings:
      break;
  }
  return false;
}

std::string ColumnStore::Fields(uint32_t row) const {
  std::string fields, value;
  for (const Stream& stream : streams_) {  // in the order of the columns
    if (stream.kind == Kind::kPostings || stream.column == kExpiry) continue;
    if (GetFrom(stream, row, &value))
      AppendField(stream.column, value, &fields);
  }
  return fields;
}

bool ColumnStore::Unfold(std::string_view chunk, uint32_t rows,
                         Reader::Chunk* out) {
  out->of = nullptr;
  if (!Unpack(chunk, &out->image)) return false;
  std::string_view rest = out->image;
  out->begins.clear();
  uint64_t begin = 0;
  for (uint32_t i = 0; i < rows; ++i) {
    uint64_t size = 0;
    if (!ReadVarint(&rest, &size) || size > out->image.size() + 1) return false;
    out->begins.push_back(static_cast<uint32_t>(begin) |
                          (size == 0 ? kAbsent : 0));
    begin += size == 0 ? 0 : size - 1;
    if (begin > out->image.size()) return false;
  }
  if (begin > rest.size()) return false;
  out->begins.push_back(static_cast<uint32_t>(begin));
  // So far the positions count from the first value. The lengths are in front
  // of it.
  const auto head = static_cast<uint32_t>(out->image.size() - rest.size());
  for (uint32_t& b : out->begins) b += head;
  out->of = chunk.data();
  return true;
}

bool ColumnStore::Reader::Get(size_t column, uint32_t row, std::string* value) {
  const Stream* stream = store_->Find(column);
  return stream != nullptr && row < store_->rows_ &&
         store_->GetFrom(
             *stream, row, value,
             &chunks_[static_cast<size_t>(stream - store_->streams_.data())]);
}

std::string ColumnStore::Reader::Fields(uint32_t row) {
  std::string fields, value;
  for (size_t i = 0; i < chunks_.size(); ++i) {
    const Stream& stream = store_->streams_[i];
    if (stream.kind == Kind::kPostings || stream.column == kExpiry) continue;
    if (store_->GetFrom(stream, row, &value, &chunks_[i])) {
      AppendField(stream.column, value, &fields);
    }
  }
  return fields;
}

// ---------------------------------------------------------------------------
// Writing
// ---------------------------------------------------------------------------

// Writes ints and doubles, a block at a time. Doubles are passed as their bits.
class ColumnStoreBuilder::NumberWriter {
 public:
  explicit NumberWriter(bool doubles) : doubles_(doubles) {}

  void Add(std::optional<int64_t> bits) {
    present_[count_] = bits.has_value();
    values_[count_] = bits.value_or(0);
    any_ = any_ || bits.has_value();
    if (++count_ == kBlockRows) FlushBlock();
  }
  bool any() const { return any_; }

  std::string Finish() {
    if (count_ > 0) FlushBlock();
    std::string out;
    const size_t heads = heads_.size() * kBlockHeadBytes;
    for (const Head& head : heads_) {
      AppendLe(static_cast<uint64_t>(head.base), &out);
      AppendLe(static_cast<uint32_t>(head.offset + heads), &out);
      for (uint8_t b : {head.mode, head.bits, head.exponent, uint8_t{0}}) {
        out.push_back(static_cast<char>(b));
      }
    }
    return out + data_;
  }

 private:
  struct Head {
    int64_t base = 0;
    size_t offset = 0;
    uint8_t mode = kNothing;
    uint8_t bits = 0;
    uint8_t exponent = 0;
  };

  void FlushBlock() {
    Head head;
    head.offset = data_.size();
    const uint32_t n = std::exchange(count_, 0);
    size_t values = 0;
    for (uint32_t i = 0; i < n; ++i) values += present_[i];
    if (values > 0) {
      std::array<int64_t, kBlockRows> numbers = values_;
      if (!doubles_ || ToDecimals(n, &numbers, &head.exponent)) {
        Pack(n, values == n, numbers, &head);
      } else {
        Raw(n, &head);
      }
    }
    heads_.push_back(head);
  }

  // The smallest exponent that makes all values of the block whole numbers. The
  // second loop is needed because the exponent may have grown after the first
  // values were tried.
  bool ToDecimals(uint32_t n, std::array<int64_t, kBlockRows>* numbers,
                  uint8_t* exponent) const {
    size_t e = 0;
    int64_t number = 0;
    for (uint32_t i = 0; i < n; ++i) {
      if (!present_[i]) continue;
      const double v = std::bit_cast<double>(values_[i]);
      while (!AsDecimal(v, e, &number)) {
        if (++e > kMaxExponent) return false;
      }
    }
    for (uint32_t i = 0; i < n; ++i) {
      if (present_[i] &&
          !AsDecimal(std::bit_cast<double>(values_[i]), e, &(*numbers)[i])) {
        return false;
      }
    }
    *exponent = static_cast<uint8_t>(e);
    return true;
  }

  // `full`: no row is without a value. Otherwise 0 means none, and numbers are
  // one larger.
  void Pack(uint32_t n, bool full,
            const std::array<int64_t, kBlockRows>& numbers, Head* head) {
    int64_t low = std::numeric_limits<int64_t>::max();
    int64_t high = std::numeric_limits<int64_t>::min();
    for (uint32_t i = 0; i < n; ++i) {
      if (!present_[i]) continue;
      low = std::min(low, numbers[i]);
      high = std::max(high, numbers[i]);
    }
    const uint64_t range =
        static_cast<uint64_t>(high) - static_cast<uint64_t>(low);
    if (!full && range == std::numeric_limits<uint64_t>::max()) {
      return Raw(n, head);  // no number left to say "none"
    }
    const uint64_t shift = full ? 0 : 1;
    head->mode = full ? kPacked : kPackedGaps;
    head->base = low;
    head->bits = static_cast<uint8_t>(BitsFor(range + shift));
    BitPacker packer(head->bits, &data_);
    for (uint32_t i = 0; i < kBlockRows; ++i) {
      packer.Add(i < n && present_[i] ? static_cast<uint64_t>(numbers[i]) -
                                            static_cast<uint64_t>(low) + shift
                                      : 0);
    }
    packer.Finish();
    data_.append(kPackPadding, '\0');
  }

  // As they are; doubles as float32 if none loses anything by it.
  void Raw(uint32_t n, Head* head) {
    bool narrow = doubles_;
    for (uint32_t i = 0; i < n && narrow; ++i) {
      const double v = std::bit_cast<double>(values_[i]);
      narrow =
          !present_[i] || (std::fabs(v) <= std::numeric_limits<float>::max() &&
                           static_cast<double>(static_cast<float>(v)) == v);
    }
    head->mode = narrow ? kRaw32 : kRaw64;
    head->exponent = 0;
    std::string presence(kPresenceBytes, '\0');
    for (uint32_t i = 0; i < n; ++i) {
      if (present_[i]) {
        presence[i / 8] = static_cast<char>(presence[i / 8] | 1 << (i % 8));
      }
    }
    data_ += presence;
    for (uint32_t i = 0; i < kBlockRows; ++i) {
      const int64_t bits = i < n && present_[i] ? values_[i] : 0;
      if (narrow) {
        AppendLe(std::bit_cast<uint32_t>(
                     static_cast<float>(std::bit_cast<double>(bits))),
                 &data_);
      } else {
        AppendLe(static_cast<uint64_t>(bits), &data_);
      }
    }
  }

  bool doubles_;
  bool any_ = false;
  uint32_t count_ = 0;
  std::array<bool, kBlockRows> present_{};
  std::array<int64_t, kBlockRows> values_{};
  std::vector<Head> heads_;
  std::string data_;
};

// Writes strings. Begins with a dictionary and goes over to chunks when it gets
// too large, or in the end when values did not repeat enough.
class ColumnStoreBuilder::BytesWriter {
 public:
  void Add(std::optional<std::string_view> value) {
    any_ = any_ || value.has_value();
    if (dictionary_) {
      if (Remember(value)) return;
      GiveUpDictionary();
    }
    AddToChunk(value);
  }
  bool any() const { return any_; }

  // The parts of the stream. `*dictionary`: which of the two forms it took.
  std::vector<std::string> Finish(bool* dictionary) {
    size_t values = 0, bytes = 0;
    for (uint32_t code : codes_) {
      if (code == 0) continue;
      ++values;
      bytes += entries_[code - 1]->first.size();
    }
    // Worth it when values repeat.
    if (dictionary_ && values > 0 &&
        (entries_.size() * 2 > values || dictionary_bytes_ * 2 > bytes)) {
      GiveUpDictionary();
    }
    *dictionary = dictionary_;
    if (dictionary_) return {FinishDictionary()};
    return FinishChunks();
  }

 private:
  using Map = std::unordered_map<std::string, uint32_t>;

  // False if the dictionary has no room for the value; it is not added then.
  bool Remember(std::optional<std::string_view> value) {
    if (!value) {
      codes_.push_back(0);
      return true;
    }
    const auto [it, added] = codes_of_.try_emplace(
        std::string(*value), static_cast<uint32_t>(entries_.size() + 1));
    if (added) {
      if (entries_.size() == kMaxDictionary ||
          dictionary_bytes_ + value->size() > kMaxDictionaryBytes) {
        codes_of_.erase(it);
        return false;
      }
      entries_.push_back(&*it);
      dictionary_bytes_ += value->size();
    }
    codes_.push_back(it->second);
    return true;
  }

  // Writes the values seen so far as chunks, in the order of the rows.
  void GiveUpDictionary() {
    dictionary_ = false;
    for (uint32_t code : codes_) {
      AddToChunk(code == 0 ? std::nullopt
                           : std::optional<std::string_view>(
                                 entries_[code - 1]->first));
    }
    codes_ = {};
    entries_ = {};
    codes_of_ = {};
  }

  void AddToChunk(std::optional<std::string_view> value) {
    AppendVarint(value ? value->size() + 1 : 0, &lengths_);
    if (value) body_.append(*value);
    ++rows_;
    if (body_.size() >= kChunkBytes || rows_ - first_ >= kChunkRows) {
      FlushChunk();
    }
  }

  void FlushChunk() {
    chunks_.push_back({first_, static_cast<uint32_t>(data_bytes_)});
    const std::string image = std::exchange(lengths_, {}) + body_;
    body_.clear();
    first_ = rows_;
#if ASTER_COLUMN_ZSTD
    std::string packed(ZSTD_compressBound(image.size()), '\0');
    const size_t size = ZSTD_compress(packed.data(), packed.size(),
                                      image.data(), image.size(), kZstdLevel);
    // Compression that saves less than an eighth is not worth unpacking.
    if (!ZSTD_isError(size) && size < image.size() / 8 * 7) {
      AddData(1, std::string_view(packed).substr(0, size));
      return;
    }
#endif
    AddData(0, image);
  }

  void AddData(char codec, std::string_view bytes) {
    if (data_.empty() ||
        data_.back().size() + 1 + bytes.size() > data_.back().capacity()) {
      // Small columns take little, large ones do not grow by copying.
      data_.emplace_back().reserve(
          std::max(std::min(data_bytes_, kPartBytes), bytes.size() + 1));
    }
    data_.back().push_back(codec);
    data_.back() += bytes;
    data_bytes_ += 1 + bytes.size();
  }

  std::vector<std::string> FinishChunks() {
    if (rows_ > first_) FlushChunk();
    chunks_.push_back({rows_, static_cast<uint32_t>(data_bytes_)});
    std::string head;
    const size_t head_bytes = 4 + 8 * chunks_.size();
    AppendLe(static_cast<uint32_t>(chunks_.size() - 1), &head);
    for (const auto& [row, offset] : chunks_) {
      AppendLe(row, &head);
      AppendLe(static_cast<uint32_t>(offset + head_bytes), &head);
    }
    data_.insert(data_.begin(), std::move(head));
    return std::move(data_);
  }

  std::string FinishDictionary() {
    // Codes were given in the order of first appearance. Sorted values make
    // them follow the order of the strings.
    std::vector<uint32_t> order(entries_.size());
    for (uint32_t i = 0; i < order.size(); ++i) order[i] = i;
    std::sort(order.begin(), order.end(), [&](uint32_t a, uint32_t b) {
      return entries_[a]->first < entries_[b]->first;
    });
    std::string out, bytes;
    AppendLe(static_cast<uint32_t>(order.size()), &out);
    AppendLe(static_cast<uint32_t>(dictionary_bytes_), &out);
    std::vector<uint32_t> rank(order.size());
    for (uint32_t i = 0; i < order.size(); ++i) {
      rank[order[i]] = i;
      AppendLe(static_cast<uint32_t>(bytes.size()), &out);
      bytes += entries_[order[i]]->first;
    }
    AppendLe(static_cast<uint32_t>(bytes.size()), &out);
    out += bytes;
    Align8(&out);
    NumberWriter codes(false);
    for (uint32_t code : codes_) {
      codes.Add(code == 0 ? std::nullopt
                          : std::optional<int64_t>(rank[code - 1]));
    }
    return out + codes.Finish();
  }

  bool any_ = false;
  bool dictionary_ = true;
  Map codes_of_;
  // By code - 1. Elements of an unordered_map keep their address.
  std::vector<const Map::value_type*> entries_;
  size_t dictionary_bytes_ = 0;
  std::vector<uint32_t> codes_;  // 0: no value

  uint32_t rows_ = 0, first_ = 0;
  std::string lengths_, body_;  // of the current chunk
  std::vector<std::pair<uint32_t, uint32_t>> chunks_;
  // In parts that Finish() can free one by one: a merge may have gigabytes.
  static constexpr size_t kPartBytes = 4 << 20;
  std::vector<std::string> data_;
  size_t data_bytes_ = 0;
};

struct ColumnStoreBuilder::Writer {
  uint8_t column;
  std::unique_ptr<NumberWriter> numbers;  // one of the two
  std::unique_ptr<BytesWriter> bytes;
  bool doubles = false;
};

ColumnStoreBuilder::ColumnStoreBuilder(std::vector<ColumnInfo> columns) {
  for (size_t i = 0; i < columns.size(); ++i) {
    Writer writer{static_cast<uint8_t>(i), nullptr, nullptr};
    writer.doubles = columns[i].type == ColumnType::kFloat;
    if (writer.doubles || columns[i].type == ColumnType::kInt) {
      writer.numbers = std::make_unique<NumberWriter>(writer.doubles);
    } else {
      writer.bytes = std::make_unique<BytesWriter>();
    }
    writers_.push_back(std::move(writer));
  }
  writers_.push_back({static_cast<uint8_t>(ColumnStore::kExpiry),
                      std::make_unique<NumberWriter>(false), nullptr});
}
ColumnStoreBuilder::~ColumnStoreBuilder() = default;
ColumnStoreBuilder::ColumnStoreBuilder(ColumnStoreBuilder&&) noexcept = default;

void ColumnStoreBuilder::Add(std::string_view fields, uint64_t expires_at) {
  FieldReader reader(fields);
  size_t column = 0;
  std::string_view value;
  // Both the fields and the writers are in the order of the columns, so one
  // pass over the fields is enough. kExpiry comes last.
  bool more = reader.Next(&column, &value);
  for (Writer& writer : writers_) {
    std::optional<std::string_view> mine;
    if (writer.column == ColumnStore::kExpiry) {
      writer.numbers->Add(
          expires_at == 0
              ? std::nullopt
              : std::optional<int64_t>(static_cast<int64_t>(expires_at)));
      continue;
    }
    while (more && column < writer.column) more = reader.Next(&column, &value);
    if (more && column == writer.column) mine = value;
    if (writer.bytes != nullptr) {
      writer.bytes->Add(mine);
    } else {
      writer.numbers->Add(mine ? std::optional<int64_t>(IntOf(*mine))
                               : std::nullopt);
    }
  }
  ++rows_;
}

void ColumnStoreBuilder::AddPostings(size_t column, std::string payload) {
  if (!payload.empty()) {
    postings_.push_back({static_cast<uint8_t>(column), std::move(payload)});
  }
}

std::string ColumnStoreBuilder::Finish() && {
  using Kind = ColumnStore::Kind;
  struct Out {
    uint8_t column;
    Kind kind;
    std::vector<std::string> parts;
    size_t size = 0;
  };
  std::vector<Out> streams;
  // Every writer is freed as soon as its stream is done, and every part once it
  // is copied, to keep the peak of memory low.
  for (Writer& writer : writers_) {
    if (writer.numbers != nullptr) {
      if (!writer.numbers->any()) continue;
      streams.push_back({writer.column,
                         writer.doubles ? Kind::kDoubles : Kind::kInts,
                         {writer.numbers->Finish()}});
      writer.numbers.reset();
    } else if (writer.bytes->any()) {
      bool dictionary = false;
      std::vector<std::string> parts = writer.bytes->Finish(&dictionary);
      streams.push_back({writer.column,
                         dictionary ? Kind::kDictionary : Kind::kChunks,
                         std::move(parts)});
      writer.bytes.reset();
    }
  }
  for (auto& [column, payload] : postings_) {
    streams.push_back({column, Kind::kPostings, {std::move(payload)}});
  }
  std::string out;
  if (streams.empty()) return out;
  size_t total = kHeadBytes + streams.size() * kEntryBytes;
  for (Out& stream : streams) {
    for (const std::string& part : stream.parts) stream.size += part.size();
    total += (stream.size + 7) / 8 * 8;
  }
  out.reserve(total);
  AppendLe(rows_, &out);
  AppendLe(static_cast<uint32_t>(streams.size()), &out);
  uint64_t offset = kHeadBytes + streams.size() * kEntryBytes;
  for (const Out& stream : streams) {
    out.push_back(static_cast<char>(stream.column));
    out.push_back(static_cast<char>(stream.kind));
    out.append(6, '\0');
    AppendLe(offset, &out);
    AppendLe(uint64_t{stream.size}, &out);
    offset += (stream.size + 7) / 8 * 8;
  }
  for (Out& stream : streams) {
    for (std::string& part : stream.parts) {
      out += part;
      std::string().swap(part);
    }
    Align8(&out);
  }
  return out;
}

}  // namespace aster
