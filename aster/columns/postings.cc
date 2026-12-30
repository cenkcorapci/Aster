// The layout of the payload, a cursor over one list, the search over several
// lists, and the writers. A search knows the largest weight of each block
// without unpacking it, and passes over rows that cannot get into the results.

#include "aster/columns/postings.h"

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <limits>
#include <memory>
#include <utility>

#include "aster/columns/bit_pack.h"
#include "aster/columns/column.h"
#include "aster/core/topk_heap.h"
#include "aster/vector/vector_encoding.h"

namespace aster {
namespace {

// Payload: [u8 text][u8 0 x 3][u32 rows][u32 rows with value][u32 terms]
// [u64 total length][u64 bytes of lists], texts: [u8 length code x rows][0..7
// zeros], [keys: u64 for texts, u32 otherwise][0..7 zeros][u32 offset / 4 x
// (terms + 1)][0..7 zeros][lists].
constexpr size_t kHeadBytes = 32;
// List: [u32 rows]. One row: [u32 row][u16 weight][u16 length]. Else, if there
// are several blocks, per block [u32 last row][u32 offset][u16 most][u16 least
// length], then the blocks: [u8 bits][u8 weights][u16 most, only if there is
// one block][u16 least length, likewise][gaps][weights].
constexpr uint32_t kBlock = 128;
constexpr size_t kSkipBytes = 12;
enum Weights : uint8_t { kOnes = 0, kBytes = 1, kHalves = 2 };

const uint8_t* Bytes(std::string_view s) {
  return reinterpret_cast<const uint8_t*>(s.data());
}
void Align(size_t to, std::string* out) {
  out->resize((out->size() + to - 1) / to * to, '\0');
}

// The same as Float16BitsToFloat32() for finite numbers, but simple enough for
// the compiler to do several at once: the bits of exponent and mantissa move to
// their place in a float32, and the multiplication corrects the exponent, whose
// bias is 112 larger there.
inline float FromHalf(uint32_t half) {
  const float magnitude =
      std::bit_cast<float>((half & 0x7fffu) << 13) * 0x1p112f;
  return std::bit_cast<float>(std::bit_cast<uint32_t>(magnitude) |
                              (half & 0x8000u) << 16);
}

const std::array<float, 256>& Lengths() {
  static const std::array<float, 256> table = [] {
    std::array<float, 256> t{};
    for (size_t i = 0; i < t.size(); ++i) {
      // Beyond 40, 16 steps for each power of two.
      t[i] = i <= 40
                 ? static_cast<float>(i)
                 : std::round(
                       40.0f *
                       std::pow(2.0f, (static_cast<float>(i) - 40.0f) / 16.0f));
    }
    return t;
  }();
  return table;
}

}  // namespace

uint8_t LengthCode(uint32_t length) {
  const auto& table = Lengths();
  // Nearest; ties go down.
  const auto it =
      std::lower_bound(table.begin(), table.end(), static_cast<float>(length));
  if (it == table.end()) return 255;
  if (it == table.begin()) return 0;
  const auto i = static_cast<uint8_t>(it - table.begin());
  return static_cast<float>(length) - table[i - 1] <=
                 table[i] - static_cast<float>(length)
             ? static_cast<uint8_t>(i - 1)
             : i;
}
float LengthOfCode(uint8_t code) { return Lengths()[code]; }

float Bm25::Idf(double rows, double rows_with_term) {
  rows = std::max(rows, rows_with_term);
  return static_cast<float>(
      std::log(1.0 + (rows - rows_with_term + 0.5) / (rows_with_term + 0.5)));
}

// ---------------------------------------------------------------------------
// Reading
// ---------------------------------------------------------------------------

Result<PostingIndex> PostingIndex::Parse(std::string_view payload,
                                         uint32_t rows) {
  PostingIndex index;
  if (payload.empty()) return index;
  const Status damaged = Status::Corruption("inverted index damaged");
  if (payload.size() < kHeadBytes) return damaged;
  const uint8_t* p = Bytes(payload);
  index.text_ = p[0] != 0;
  index.rows_ = LoadLe<uint32_t>(p + 4);
  index.rows_with_value_ = LoadLe<uint32_t>(p + 8);
  index.terms_ = LoadLe<uint32_t>(p + 12);
  index.total_length_ = LoadLe<uint64_t>(p + 16);
  const auto lists = LoadLe<uint64_t>(p + 24);
  if (index.rows_ != rows) return damaged;
  const auto align8 = [](uint64_t n) { return (n + 7) / 8 * 8; };
  uint64_t at = kHeadBytes;
  if (index.text_) {
    if (rows > payload.size() - at) return damaged;
    index.lengths_ = payload.substr(at, rows);
    at = align8(at + rows);
  }
  const uint64_t keys = at;
  at = align8(at + uint64_t{index.terms_} * (index.text_ ? 8 : 4));
  const uint64_t offsets = at;
  at = align8(at + 4 * (uint64_t{index.terms_} + 1));
  if (at > payload.size() || lists > payload.size() - at) return damaged;
  index.keys_ = p + keys;
  index.offsets_ = p + offsets;
  index.lists_ = payload.substr(at, lists);
  return index;
}

uint64_t PostingIndex::KeyAt(uint32_t term) const {
  return text_ ? LoadLe<uint64_t>(keys_ + size_t{term} * 8)
               : LoadLe<uint32_t>(keys_ + size_t{term} * 4);
}

uint32_t PostingIndex::Locate(uint64_t key) const {
  uint32_t low = 0, high = terms_;
  // Hashes are spread evenly, so their place can be guessed: a few memory
  // pages instead of twenty.
  if (text_ && terms_ > 256) {
    const auto guess = static_cast<uint32_t>(static_cast<double>(key) /
                                             18446744073709551616.0 * terms_);
    // From the guess in steps that double, until the key is between two places.
    // The binary search below does the rest.
    uint32_t step = 32;
    if (guess < terms_ && KeyAt(guess) <= key) {
      low = guess;
      while (low + step < terms_ && KeyAt(low + step) <= key) {
        low += step;
        step *= 2;
      }
      high = low + step < terms_ ? low + step + 1 : terms_;
    } else {
      high = std::min(guess, terms_ - 1) + 1;
      while (high > step && KeyAt(high - step) > key) {
        high -= step;
        step *= 2;
      }
      low = high > step ? high - step : 0;
    }
  }
  while (low < high) {
    const uint32_t middle = low + (high - low) / 2;
    if (KeyAt(middle) < key) {
      low = middle + 1;
    } else {
      high = middle;
    }
  }
  return low < terms_ && KeyAt(low) == key ? low : kNone;
}

std::string_view PostingIndex::ListOf(uint32_t term) const {
  const uint64_t begin =
      uint64_t{LoadLe<uint32_t>(offsets_ + 4 * size_t{term})} * 4;
  const uint64_t end =
      uint64_t{LoadLe<uint32_t>(offsets_ + 4 * size_t{term} + 4)} * 4;
  if (begin > end || end > lists_.size()) return {};
  return lists_.substr(begin, end - begin);
}

uint32_t PostingIndex::RowsWith(uint64_t key) const {
  if (empty()) return 0;
  const uint32_t term = Locate(key);
  if (term == kNone) return 0;
  const std::string_view list = ListOf(term);
  return list.size() < 4 ? 0 : LoadLe<uint32_t>(Bytes(list));
}

// Walks over a list, a block at a time. Only goes forward. Headers of blocks
// can be read without unpacking the blocks.
class PostingIndex::Cursor {
 public:
  explicit Cursor(std::string_view list) : list_(list) {
    if (list.size() < 12) return;
    const uint8_t* p = Bytes(list);
    count_ = LoadLe<uint32_t>(p);
    blocks_ = (count_ + kBlock - 1) / kBlock;
    if (list.size() < 4 + (blocks_ > 1 ? uint64_t{blocks_} * kSkipBytes : 0)) {
      count_ = blocks_ = 0;
    }
  }

  uint32_t blocks() const { return blocks_; }
  uint32_t block() const { return block_; }
  bool done() const { return block_ >= blocks_; }
  // The only block of a list has no entry with its last row. It then counts as
  // reaching to the end.
  uint32_t LastRow(uint32_t block) const {
    if (blocks_ > 1) return LoadLe<uint32_t>(Skip(block));
    return count_ == 1 ? LoadLe<uint32_t>(Bytes(list_) + 4) : kNone - 1;
  }
  // Largest weight in a block (magnitude), and smallest length code.
  uint16_t Most(uint32_t block) const {
    if (blocks_ > 1) return LoadLe<uint16_t>(Skip(block) + 8);
    return LoadLe<uint16_t>(Bytes(list_) + (count_ == 1 ? 8 : 6));
  }
  uint8_t LeastLength(uint32_t block) const {
    if (blocks_ > 1) return Skip(block)[10];
    return count_ == 1 ? Bytes(list_)[10] : Bytes(list_)[8];
  }
  // To the first block that can have `row` or later ones.
  void SkipTo(uint32_t row) {
    // Steps that double, then a binary search.
    uint32_t step = 1;
    uint32_t low = block_;
    while (low < blocks_ && LastRow(low) < row) {
      block_ = low + 1;
      low += step;
      step *= 2;
    }
    uint32_t high = std::min(low, blocks_);
    while (block_ < high) {
      const uint32_t middle = block_ + (high - block_) / 2;
      if (LastRow(middle) < row) {
        block_ = middle + 1;
      } else {
        high = middle;
      }
    }
  }
  void NextBlock() { ++block_; }

  uint32_t size() const { return size_; }
  const uint32_t* rows() const { return rows_; }
  const uint16_t* weights() const { return weights_; }
  // Of a sparse index, after Decode().
  const float* values() {
    if (converted_ != block_) {
      converted_ = block_;
      for (uint32_t i = 0; i < kBlock; ++i) values_[i] = FromHalf(weights_[i]);
    }
    return values_;
  }

  // Unpacks the current block, if it is not already. False if damaged.
  bool Decode() {
    if (decoded_ == block_) return size_ > 0;
    decoded_ = block_;
    size_ = 0;
    at_ = 0;
    const uint8_t* p = Bytes(list_);
    if (count_ == 1) {
      rows_[0] = LoadLe<uint32_t>(p + 4);
      weights_[0] = LoadLe<uint16_t>(p + 8);
      size_ = 1;
      return true;
    }
    const uint32_t n = std::min(kBlock, count_ - block_ * kBlock);
    size_t at = blocks_ > 1 ? LoadLe<uint32_t>(Skip(block_) + 4) : 4;
    const size_t head = blocks_ > 1 ? 2 : 6;
    if (at + head > list_.size()) return false;
    const unsigned bits = p[at];
    const uint8_t form = p[at + 1];
    at += head;
    const size_t gaps = PackedBytes(n, bits);
    const size_t weights = form == kOnes ? 0 : form == kBytes ? n : 2 * n;
    if (bits > 32 || form > kHalves || at + gaps + weights > list_.size()) {
      return false;
    }
    // The lists end with kPackPadding, so reading ahead stays inside.
    // Must ascend, however damaged the list is: searches count on it.
    uint64_t row = block_ == 0 ? 0 : uint64_t{LastRow(block_ - 1)} + 1;
    const uint8_t* packed = p + at;
    const uint64_t mask = (uint64_t{1} << bits) - 1;
    for (uint32_t i = 0, bit = 0; i < n; ++i, bit += bits) {
      row += LoadLe<uint64_t>(packed + bit / 8) >> (bit % 8) & mask;
      if (row >= kNone) return false;
      rows_[i] = static_cast<uint32_t>(row++);
    }
    const uint8_t* w = packed + gaps;
    for (uint32_t i = 0; i < n; ++i) {
      weights_[i] = form == kOnes    ? 1
                    : form == kBytes ? w[i]
                                     : LoadLe<uint16_t>(w + 2 * size_t{i});
    }
    size_ = n;
    return true;
  }

  // Position within the decoded block of the first row >= `row`; size() if
  // none.
  uint32_t Seek(uint32_t row) {
    while (at_ < size_ && rows_[at_] < row) ++at_;
    return at_;
  }
  // From where the next window goes on.
  uint32_t position() const { return at_; }
  void set_position(uint32_t at) { at_ = at; }

 private:
  const uint8_t* Skip(uint32_t block) const {
    return Bytes(list_) + 4 + size_t{block} * kSkipBytes;
  }

  std::string_view list_;
  uint32_t count_ = 0;
  uint32_t blocks_ = 0;
  uint32_t block_ = 0;
  uint32_t decoded_ = kNone;
  uint32_t size_ = 0;
  uint32_t at_ = 0;
  uint32_t rows_[kBlock];
  uint16_t weights_[kBlock] = {};
  uint32_t converted_ = kNone;
  float values_[kBlock];
};

void PostingIndex::ForEach(
    uint32_t term,
    const std::function<void(uint32_t row, uint16_t weight)>& visit) const {
  auto cursor = std::make_unique<Cursor>(ListOf(term));
  for (; !cursor->done(); cursor->NextBlock()) {
    if (!cursor->Decode()) return;
    for (uint32_t i = 0; i < cursor->size(); ++i) {
      if (cursor->rows()[i] < rows_) {
        visit(cursor->rows()[i], cursor->weights()[i]);
      }
    }
  }
}

// Rows are looked at in windows of 4096. In each, the terms are ordered by the
// most they can add there. The weakest ones that together cannot lift a row
// into the best `top_k` are only looked up for rows that the others found
// (MaxScore: Turtle and Flood, 1995; with bounds per block: Ding and Suel,
// 2011). A window is a small array of sums by row, so lists are added up one
// after the other and not merged row by row.
std::vector<RowHit> PostingIndex::Search(const Request& request) const {
  std::vector<RowHit> out;
  if (empty() || request.top_k == 0 || request.terms.empty()) return out;

  struct Term {
    std::unique_ptr<Cursor> cursor;
    float weight = 0;
    float most = 0;  // in the current window
  };
  std::vector<Term> terms;
  for (const QueryTerm& wanted : request.terms) {
    const uint32_t at = wanted.weight == 0.0f ? kNone : Locate(wanted.key);
    if (at == kNone) {
      if (request.all) return out;
      continue;
    }
    terms.push_back({std::make_unique<Cursor>(ListOf(at)), wanted.weight, 0});
  }
  if (terms.empty()) return out;

  std::array<float, 256> norms{};
  if (text_) {
    for (size_t i = 0; i < norms.size(); ++i) {
      norms[i] = request.bm25.Norm(LengthOfCode(static_cast<uint8_t>(i)));
    }
  }
  // Of the current block's posting `at`.
  const auto score = [&](const Term& term, uint32_t at) {
    Cursor& cursor = *term.cursor;
    if (!text_) return term.weight * cursor.values()[at];
    return request.bm25.Score(
        term.weight, cursor.weights()[at],
        norms[static_cast<uint8_t>(lengths_[cursor.rows()[at]])]);
  };
  const auto bound = [&](const Term& term, uint32_t block) {
    const uint16_t most = term.cursor->Most(block);
    const float b =
        text_ ? request.bm25.Score(term.weight, most,
                                   norms[term.cursor->LeastLength(block)])
              : std::fabs(term.weight * FromHalf(most));
    return b * 1.00001f;  // sums are rounded
  };

  constexpr uint32_t kWindow = 4096;
  std::array<float, kWindow> sums{};
  std::array<uint64_t, kWindow / 64> touched{};
  std::array<uint16_t, kWindow> matched{};  // terms per row, for `all`
  const bool all = request.all && terms.size() > 1;
  const auto needed = static_cast<uint32_t>(terms.size());
  TopKHeap heap(request.top_k);
  std::vector<uint32_t> order(terms.size());
  std::vector<float> below(terms.size() + 1);  // what the weakest i can add

  uint32_t windows = 0;
  for (uint64_t begin = 0; begin < rows_;) {
    if (request.stopped && ++windows % 64 == 0 && request.stopped()) break;
    const auto first = static_cast<uint32_t>(begin);
    const auto end =
        static_cast<uint32_t>(std::min<uint64_t>(begin + kWindow, rows_));
    begin = end;
    uint32_t next = kNone;  // stays kNone if all lists are done
    bool missing = false;
    for (uint32_t i = 0; i < terms.size(); ++i) {
      Term& term = terms[i];
      Cursor& cursor = *term.cursor;
      order[i] = i;
      term.most = 0;
      // 1. The most this term can add in the window: the largest bound of the
      // blocks that reach into it.
      cursor.SkipTo(first);
      if (cursor.done()) {
        missing = true;
        continue;
      }
      for (uint32_t b = cursor.block(); b < cursor.blocks(); ++b) {
        if (b > 0 && cursor.LastRow(b - 1) + 1 >= end) break;
        term.most = std::max(term.most, bound(term, b));
        if (cursor.LastRow(b) >= end - 1) break;
      }
      if (cursor.block() > 0) {
        next = std::min(next, cursor.LastRow(cursor.block() - 1) + 1);
      } else {
        next = 0;
      }
    }
    if (request.all && missing) break;
    if (next == kNone) break;  // all lists are done
    // 2. Weakest terms first. `essential`: the first one that is needed to get
    // into the results. An equal score is not enough, as rows come in ascending
    // order and the lower one wins.
    std::sort(order.begin(), order.end(), [&](uint32_t a, uint32_t b) {
      return terms[a].most < terms[b].most;
    });
    const float least = heap.full() ? heap.threshold()
                                    : -std::numeric_limits<float>::infinity();
    uint32_t essential = 0;
    float sum = 0;
    for (uint32_t i = 0; i < order.size(); ++i) {
      sum += terms[order[i]].most;
      below[i + 1] = sum;
      // Rows that only the weakest have cannot do better than this.
      if (heap.full() && sum <= least) essential = i + 1;
    }
    if (essential == order.size()) continue;
    // Here every list has to be counted, so none is left for looking up.
    if (all) essential = 0;

    // 3. Add up the lists of the essential terms.
    touched.fill(0);
    sums.fill(0);
    if (all) matched.fill(0);
    for (uint32_t i = essential; i < order.size(); ++i) {
      Term& term = terms[order[i]];
      Cursor& cursor = *term.cursor;
      while (!cursor.done() && cursor.Decode()) {
        uint32_t at = cursor.Seek(first);
        const uint32_t* const rows = cursor.rows();
        const uint32_t size = cursor.size();
        if (!text_ && !all) {
          const float* const values = cursor.values();
          for (; at < size && rows[at] < end; ++at) {
            const uint32_t slot = rows[at] - first;
            touched[slot / 64] |= uint64_t{1} << (slot % 64);
            sums[slot] += term.weight * values[at];
          }
        }
        for (; at < size && rows[at] < end; ++at) {
          const uint32_t slot = rows[at] - first;
          touched[slot / 64] |= uint64_t{1} << (slot % 64);
          sums[slot] += score(term, at);
          ++matched[slot];
        }
        // The rest of the block belongs to the next window.
        cursor.set_position(at);
        if (at < cursor.size()) break;
        cursor.NextBlock();
      }
    }
    // 4. For each row found, look up the other terms, strongest first, for as
    // long as it can still get into the results.
    for (uint32_t w = 0; w < touched.size(); ++w) {
      for (uint64_t bits = touched[w]; bits != 0; bits &= bits - 1) {
        const uint32_t slot =
            w * 64 + static_cast<uint32_t>(std::countr_zero(bits));
        const uint32_t row = first + slot;
        if (all && matched[slot] != needed) continue;
        float total = sums[slot];
        const float threshold = heap.full()
                                    ? heap.threshold()
                                    : -std::numeric_limits<float>::infinity();
        if (heap.full() && total + below[essential] <= threshold) continue;
        if (request.hidden != nullptr && request.hidden->Contains(row))
          continue;
        if (request.allowed != nullptr && !request.allowed->Contains(row)) {
          continue;
        }
        bool possible = true;
        for (uint32_t i = essential; i-- > 0;) {
          if (heap.full() && total + below[i + 1] <= threshold) {
            possible = false;
            break;
          }
          Term& term = terms[order[i]];
          Cursor& cursor = *term.cursor;
          cursor.SkipTo(row);
          if (cursor.done() || !cursor.Decode()) continue;
          const uint32_t at = cursor.Seek(row);
          if (at < cursor.size() && cursor.rows()[at] == row) {
            total += score(term, at);
          }
        }
        if (possible) heap.Push(total, row);
      }
    }
  }
  for (const TopKHeap::Entry& entry : heap.TakeSorted()) {
    out.push_back({entry.ordinal, entry.score});
  }
  return out;
}

std::vector<float> PostingIndex::ScoreRows(
    const Request& request, std::span<const uint32_t> rows) const {
  std::vector<float> sums(rows.size(), 0.0f);
  std::vector<uint32_t> matched(rows.size(), 0);
  for (const QueryTerm& wanted : request.terms) {
    const uint32_t term =
        empty() || wanted.weight == 0.0f ? kNone : Locate(wanted.key);
    if (term == kNone) continue;
    const auto cursor = std::make_unique<Cursor>(ListOf(term));
    for (size_t i = 0; i < rows.size(); ++i) {
      if (rows[i] >= rows_) break;
      cursor->SkipTo(rows[i]);
      if (cursor->done() || !cursor->Decode()) break;
      const uint32_t at = cursor->Seek(rows[i]);
      if (at >= cursor->size() || cursor->rows()[at] != rows[i]) continue;
      ++matched[i];
      sums[i] += text_ ? request.bm25.Score(
                             wanted.weight, cursor->weights()[at],
                             request.bm25.Norm(LengthOfCode(
                                 static_cast<uint8_t>(lengths_[rows[i]]))))
                       : wanted.weight * cursor->values()[at];
    }
  }
  const size_t needed = request.all ? request.terms.size() : 1;
  for (size_t i = 0; i < rows.size(); ++i) {
    if (matched[i] < needed) sums[i] = std::numeric_limits<float>::quiet_NaN();
  }
  return sums;
}

// ---------------------------------------------------------------------------
// Writing
// ---------------------------------------------------------------------------

void PostingWriter::AddRow(uint32_t row, uint8_t length_code) {
  ++rows_with_value_;
  if (text_) {
    lengths_[row] = static_cast<char>(length_code);
    total_length_ += LengthOfCode(length_code);
  }
}

void PostingWriter::BeginTerm(uint64_t key) {
  EndTerm();
  key_ = key;
}

void PostingWriter::Add(uint32_t row, uint16_t weight) {
  list_.push_back({row, weight});
}

// Writes the list of the current term. Gaps are counted from the row after the
// previous one, so adjacent rows have gap 0.
void PostingWriter::EndTerm() {
  if (list_.empty()) return;
  ++terms_;
  if (text_) {
    AppendLe(key_, &keys_);
  } else {
    AppendLe(static_cast<uint32_t>(key_), &keys_);
  }
  AppendLe(static_cast<uint32_t>(lists_.size() / 4), &offsets_);
  const auto count = static_cast<uint32_t>(list_.size());
  AppendLe(count, &lists_);
  const auto code = [&](uint32_t row) {
    return text_ ? static_cast<uint8_t>(lengths_[row]) : uint8_t{0};
  };
  const auto magnitude = [&](uint16_t w) {  // of float16: without the sign
    return text_ ? w : static_cast<uint16_t>(w & 0x7fff);
  };
  if (count == 1) {
    AppendLe(list_[0].first, &lists_);
    // The weight comes first when it is read as the largest one, too.
    AppendLe(list_[0].second, &lists_);
    lists_.push_back(static_cast<char>(code(list_[0].first)));
    lists_.push_back('\0');
    list_.clear();
    return;
  }
  const uint32_t blocks = (count + kBlock - 1) / kBlock;
  std::string skips, body;
  const size_t head = 4 + (blocks > 1 ? size_t{blocks} * kSkipBytes : 0);
  uint32_t expected = 0;  // the first row possible
  for (uint32_t b = 0; b < blocks; ++b) {
    const uint32_t from = b * kBlock;
    const uint32_t to = std::min(count, from + kBlock);
    uint32_t widest = 0;
    uint16_t most = 0, largest = 0;
    uint8_t least = 255;
    uint32_t row = expected;
    for (uint32_t i = from; i < to; ++i) {
      widest = std::max(widest, list_[i].first - row);
      row = list_[i].first + 1;
      most = std::max(most, magnitude(list_[i].second));
      largest = std::max(largest, list_[i].second);
      least = std::min(least, code(list_[i].first));
    }
    if (blocks > 1) {
      AppendLe(list_[to - 1].first, &skips);
      AppendLe(static_cast<uint32_t>(head + body.size()), &skips);
      AppendLe(most, &skips);
      skips.push_back(static_cast<char>(least));
      skips.push_back('\0');
    }
    const unsigned bits = BitsFor(widest);
    const uint8_t form = !text_ ? kHalves : largest == 1 ? kOnes : kBytes;
    body.push_back(static_cast<char>(bits));
    body.push_back(static_cast<char>(form));
    if (blocks == 1) {
      AppendLe(most, &body);
      body.push_back(static_cast<char>(least));
      body.push_back('\0');
    }
    BitPacker packer(bits, &body);
    row = expected;
    for (uint32_t i = from; i < to; ++i) {
      packer.Add(list_[i].first - row);
      row = list_[i].first + 1;
    }
    packer.Finish();
    expected = row;
    for (uint32_t i = from; i < to && form != kOnes; ++i) {
      if (form == kBytes) {
        body.push_back(static_cast<char>(list_[i].second));
      } else {
        AppendLe(list_[i].second, &body);
      }
    }
  }
  lists_ += skips;
  lists_ += body;
  Align(4, &lists_);
  list_.clear();
}

std::string PostingWriter::Finish() && {
  EndTerm();
  std::string out;
  if (rows_with_value_ == 0) return out;
  AppendLe(static_cast<uint32_t>(lists_.size() / 4), &offsets_);
  lists_.append(kPackPadding, '\0');  // see Cursor::Decode()
  Align(8, &lists_);
  AppendLe(uint32_t{text_ ? 1u : 0u}, &out);
  AppendLe(rows_, &out);
  AppendLe(rows_with_value_, &out);
  AppendLe(terms_, &out);
  AppendLe(static_cast<uint64_t>(total_length_), &out);
  AppendLe(uint64_t{lists_.size()}, &out);
  out.reserve(out.size() + lengths_.size() + keys_.size() + offsets_.size() +
              lists_.size() + 32);
  for (std::string* part : {&lengths_, &keys_, &offsets_, &lists_}) {
    out += *part;
    std::string().swap(*part);
    Align(8, &out);
  }
  return out;
}

void PostingBuilder::AddText(uint32_t row, const std::vector<TermCount>& terms,
                             uint32_t length) {
  if (terms.empty()) return;
  writer_.AddRow(row, LengthCode(length));
  for (const TermCount& term : terms) {
    postings_.push_back(
        {term.term, row,
         static_cast<uint16_t>(std::min(term.count, kMaxTermCount))});
  }
}

void PostingBuilder::AddSparse(uint32_t row, std::string_view value) {
  uint64_t count = 0;
  if (!ReadVarint(&value, &count) || count == 0 || count > value.size() / 2) {
    return;
  }
  writer_.AddRow(row, 0);
  std::string_view weights = value.substr(value.size() - 2 * count);
  uint64_t index = 0;
  for (uint64_t i = 0; i < count; ++i) {
    uint64_t delta = 0;
    if (!ReadVarint(&value, &delta)) return;
    index += delta;
    postings_.push_back({index, row, LoadLe<uint16_t>(Bytes(weights) + 2 * i)});
  }
}

std::string PostingBuilder::Finish() && {
  std::sort(postings_.begin(), postings_.end(),
            [](const Posting& a, const Posting& b) {
              return a.key != b.key ? a.key < b.key : a.row < b.row;
            });
  for (size_t i = 0; i < postings_.size(); ++i) {
    if (i == 0 || postings_[i].key != postings_[i - 1].key) {
      writer_.BeginTerm(postings_[i].key);
    }
    writer_.Add(postings_[i].row, postings_[i].weight);
  }
  return std::move(writer_).Finish();
}

std::string MergePostings(bool text, uint32_t rows,
                          const std::vector<PostingMergeInput>& inputs) {
  PostingWriter out(text, rows);
  struct Source {
    const PostingMergeInput* input;
    uint32_t term = 0;
  };
  std::vector<Source> sources;
  // First which rows have a value, and the lengths of their texts: EndTerm()
  // needs those of all rows in a list.
  std::vector<bool> has_value(rows);
  for (const PostingMergeInput& input : inputs) {
    if (input.index->empty()) continue;
    sources.push_back({&input});
    for (uint32_t t = 0; t < input.index->terms(); ++t) {
      input.index->ForEach(t, [&](uint32_t row, uint16_t) {
        const uint32_t now = (*input.rows)[row];
        if (now == PostingMergeInput::kGone || has_value[now]) return;
        has_value[now] = true;
        out.AddRow(now, text ? input.index->length_code(row) : uint8_t{0});
      });
    }
  }
  // Then the terms of all inputs in ascending order of their keys.
  std::vector<std::pair<uint32_t, uint16_t>> list;
  for (;;) {
    uint64_t key = 0;
    bool any = false;
    for (const Source& s : sources) {
      if (s.term >= s.input->index->terms()) continue;
      const uint64_t k = s.input->index->KeyAt(s.term);
      if (!any || k < key) key = k;
      any = true;
    }
    if (!any) break;
    list.clear();
    size_t lists = 0;
    for (Source& s : sources) {
      if (s.term >= s.input->index->terms() ||
          s.input->index->KeyAt(s.term) != key) {
        continue;
      }
      ++lists;
      s.input->index->ForEach(s.term, [&](uint32_t row, uint16_t weight) {
        const uint32_t now = (*s.input->rows)[row];
        if (now != PostingMergeInput::kGone) list.push_back({now, weight});
      });
      ++s.term;
    }
    if (list.empty()) continue;
    if (lists > 1) std::sort(list.begin(), list.end());
    out.BeginTerm(key);
    for (const auto& [row, weight] : list) out.Add(row, weight);
  }
  return std::move(out).Finish();
}

float SparseScore(const std::vector<QueryTerm>& terms, std::string_view value,
                  uint32_t* matched) {
  *matched = 0;
  uint64_t count = 0;
  if (!ReadVarint(&value, &count) || count > value.size() / 2) return 0;
  const std::string_view weights = value.substr(value.size() - 2 * count);
  float sum = 0;
  uint64_t index = 0;
  size_t next = 0;  // terms are ascending
  for (uint64_t i = 0; i < count && next < terms.size(); ++i) {
    uint64_t delta = 0;
    if (!ReadVarint(&value, &delta)) break;
    index += delta;
    while (next < terms.size() && terms[next].key < index) ++next;
    if (next < terms.size() && terms[next].key == index) {
      sum += terms[next].weight *
             Float16BitsToFloat32(LoadLe<uint16_t>(Bytes(weights) + 2 * i));
      ++*matched;
    }
  }
  return sum;
}

}  // namespace aster
