// Columns, their compressed form in segments, text analysis and the inverted
// index.

#include <algorithm>
#include <chrono>
#include <cmath>
#include <map>
#include <random>
#include <set>

#include <gtest/gtest.h>

#include "aster/columns/bit_pack.h"
#include "aster/columns/column.h"
#include "aster/columns/column_store.h"
#include "aster/columns/postings.h"
#include "aster/columns/text_analyzer.h"
#include "aster/core/hash.h"
#include "aster/core/topk_heap.h"

namespace aster {
namespace {

using Words = std::vector<std::string>;

TEST(Column, NumbersAreCanonical) {
  EXPECT_EQ(CanonicalNumber("007.50"), "7.5");
  EXPECT_EQ(CanonicalNumber("-0.0"), "0");
  EXPECT_EQ(CanonicalNumber("+12"), "12");
  EXPECT_EQ(CanonicalNumber("-0.001"), "-0.001");
  EXPECT_EQ(CanonicalNumber(std::string(100, '9')), std::string(100, '9'));
  for (const char* bad : {"", "-", ".5", "5.", "1e5", "1 ", "0x1", "1.2.3"}) {
    EXPECT_FALSE(CanonicalNumber(bad)) << bad;
  }
  EXPECT_FALSE(CanonicalNumber(std::string(101, '9')));
}

TEST(Column, NumbersCompareAndAdd) {
  std::mt19937_64 rng(1);
  const auto number = [&] {
    // Hundredths, so that integers can check the arithmetic.
    return (static_cast<int64_t>(rng() % 2000000) - 1000000) >> (rng() % 20);
  };
  const auto text = [](int64_t hundredths) {
    const int64_t a = std::abs(hundredths);
    const std::string cents = std::to_string(a % 100);
    return *CanonicalNumber((hundredths < 0 ? "-" : "") +
                            std::to_string(a / 100) + "." +
                            (cents.size() < 2 ? "0" : "") + cents);
  };
  for (int i = 0; i < 20000; ++i) {
    const int64_t a = number(), b = number();
    const int c = CompareNumbers(text(a), text(b));
    EXPECT_EQ((c > 0) - (c < 0), (a > b) - (a < b))
        << text(a) << " " << text(b);
    EXPECT_EQ(AddNumbers(text(a), text(b)), text(a + b))
        << text(a) << " + " << text(b);
  }
  EXPECT_EQ(AddNumbers("99999999999999999999.9", "0.1"),
            "100000000000000000000");
}

TEST(Column, SparseRoundTrip) {
  const auto value =
      SparseValue({{70000, 3, 4294967295u, 9}, {0.5f, -2, 1, 0}});
  ASSERT_TRUE(value.ok());
  const auto back = SparseOf(value.value());
  ASSERT_TRUE(back.ok());
  EXPECT_EQ(back.value().indices,
            (std::vector<uint32_t>{3, 70000, 4294967295u}));
  EXPECT_EQ(back.value().values, (std::vector<float>{-2, 0.5f, 1}));
  EXPECT_FALSE(SparseValue({{1, 1}, {1, 2}}).ok());
  EXPECT_FALSE(SparseValue({{1}, {1, 2}}).ok());
  EXPECT_FALSE(SparseValue({{1}, {NAN}}).ok());
  EXPECT_FALSE(SparseValue({{1}, {1e6f}}).ok());
  for (size_t cut = 0; cut < value.value().size(); ++cut) {
    EXPECT_FALSE(SparseOf(value.value().substr(0, cut)).ok()) << cut;
  }
}

TEST(Column, SchemaChecksValues) {
  auto schema = ColumnSchema::Make({{"n", ColumnType::kInt},
                                    {"s", ColumnType::kString},
                                    {"b", ColumnType::kBigNumber}});
  ASSERT_TRUE(schema.ok());
  const auto check = [&](size_t column, const std::string& value) {
    std::string fields;
    AppendField(column, value, &fields);
    return schema.value().Check(fields).ok();
  };
  EXPECT_TRUE(check(0, IntValue(-5)));
  EXPECT_FALSE(check(0, "5"));
  EXPECT_TRUE(check(1, std::string(256, 'x')));
  EXPECT_FALSE(check(1, std::string(257, 'x')));
  std::string wide;
  for (int i = 0; i < 256; ++i) wide += "ş";
  EXPECT_TRUE(check(1, wide));
  EXPECT_FALSE(check(1, "\xff"));
  EXPECT_FALSE(check(1, "\xC0\xAF"));
  EXPECT_FALSE(check(2, "01"));
  EXPECT_FALSE(check(3, "x"));
  std::string twice;
  AppendField(0, IntValue(1), &twice);
  AppendField(0, IntValue(1), &twice);
  EXPECT_FALSE(schema.value().Check(twice).ok());
  EXPECT_FALSE(schema.value().Check("\x01\xff").ok());
  EXPECT_FALSE(ColumnSchema::Make({{"a b", ColumnType::kInt}}).ok());
  EXPECT_FALSE(
      ColumnSchema::Make({{"a", ColumnType::kInt}, {"a", ColumnType::kInt}})
          .ok());
  EXPECT_FALSE(ColumnSchema::Make({{"a", ColumnType::kInt, true}}).ok());
}

const std::vector<ColumnInfo> kAll = {
    {"int", ColumnType::kInt},       {"float", ColumnType::kFloat},
    {"big", ColumnType::kBigNumber}, {"string", ColumnType::kString},
    {"text", ColumnType::kText},     {"json", ColumnType::kJson},
    {"sparse", ColumnType::kSparse}, {"unused", ColumnType::kInt}};

std::string RandomFields(std::mt19937_64& rng, int style) {
  std::string fields;
  const auto maybe = [&] {
    return style != 1 && (style == 0 || rng() % 3 > 0);
  };
  if (maybe()) {
    const uint64_t shift = style == 2 ? 0 : 40;
    AppendField(0, IntValue(static_cast<int64_t>(rng()) >> shift), &fields);
  }
  if (maybe()) {
    const double decimal = static_cast<double>(rng() % 100000) / 100.0;
    const double v = style == 0   ? decimal
                     : style == 2 ? std::bit_cast<double>(rng() >> 2)
                                  : static_cast<double>(static_cast<float>(
                                        static_cast<double>(rng()) / 1e15));
    AppendField(1, FloatValue(v), &fields);
  }
  if (maybe()) AppendField(2, std::to_string(rng() % 1000000), &fields);
  if (maybe()) {
    AppendField(3,
                style == 0 ? "brand " + std::to_string(rng() % 50)
                           : std::string(rng() % 256, 'a' + rng() % 26),
                &fields);
  }
  if (maybe()) {
    std::string text;
    for (size_t n = rng() % 60; n > 0; --n)
      text += "w" + std::to_string(rng() % 999) + " ";
    AppendField(4, text, &fields);
  }
  if (maybe()) AppendField(5, "{\"a\":" + std::to_string(rng()) + "}", &fields);
  if (maybe()) {
    AppendField(
        6, SparseValue({{uint32_t(rng() % 1000), 5000}, {1.5f, 2}}).value(),
        &fields);
  }
  return fields;
}

TEST(ColumnStore, ReadsBackEveryRow) {
  for (int style = 0; style < 4; ++style) {
    for (uint32_t rows : {1u, 1023u, 1024u, 5000u}) {
      std::mt19937_64 rng(rows + style);
      ColumnStoreBuilder builder(kAll);
      std::vector<std::string> fields;
      std::vector<uint64_t> expiry;
      for (uint32_t i = 0; i < rows; ++i) {
        fields.push_back(RandomFields(rng, style));
        expiry.push_back(style == 3 && i % 5 == 0 ? 1'700'000'000 + rng() % 9999
                                                  : 0);
        builder.Add(fields.back(), expiry.back());
      }
      const std::string payload = std::move(builder).Finish();
      if (style == 1) {
        EXPECT_TRUE(payload.empty());
        continue;
      }
      const auto store = ColumnStore::Parse(payload, rows);
      ASSERT_TRUE(store.ok());
      EXPECT_FALSE(store.value().Has(7));
      for (uint32_t i = 0; i < rows; ++i) {
        ASSERT_EQ(store.value().Fields(i), fields[i]) << style << " " << i;
        ASSERT_EQ(store.value().Int(ColumnStore::kExpiry, i),
                  static_cast<int64_t>(expiry[i]));
        std::string value;
        const auto expected = FindField(fields[i], 3);
        ASSERT_EQ(store.value().Get(3, i, &value), expected.has_value());
        if (expected) {
          ASSERT_EQ(value, *expected);
        }
      }
      // A reader keeps chunks: every column, in any order of the rows.
      ColumnStore::Reader reader(store.value());
      for (uint32_t k = 0; k < rows * 3; ++k) {
        const auto i = static_cast<uint32_t>(rng() % rows);
        const size_t column = rng() % kAll.size();
        std::string value;
        const auto expected = FindField(fields[i], column);
        ASSERT_EQ(reader.Get(column, i, &value), expected.has_value());
        if (expected) {
          ASSERT_EQ(value, *expected);
        }
      }
    }
  }
}

TEST(ColumnStore, IsSmall) {
  std::mt19937_64 rng(1);
  ColumnStoreBuilder builder({{"price", ColumnType::kFloat},
                              {"brand", ColumnType::kString},
                              {"stock", ColumnType::kInt}});
  constexpr uint32_t kRows = 100'000;
  for (uint32_t i = 0; i < kRows; ++i) {
    std::string fields;
    AppendField(0, FloatValue(static_cast<double>(rng() % 100000) / 100),
                &fields);
    AppendField(1, "brand number " + std::to_string(rng() % 200), &fields);
    AppendField(2, IntValue(static_cast<int64_t>(rng() % 1000)), &fields);
    builder.Add(fields, 0);
  }
  const std::string payload = std::move(builder).Finish();
  const auto store = ColumnStore::Parse(payload, kRows);
  ASSERT_TRUE(store.ok());
  // 17 bits instead of 64, 8 instead of about 120, 10 instead of 64.
  EXPECT_LT(store.value().ColumnBytes(0), kRows * 18 / 8);
  EXPECT_LT(store.value().ColumnBytes(1), kRows * 9 / 8 + 8000);
  EXPECT_LT(store.value().ColumnBytes(2), kRows * 11 / 8);
}

TEST(ColumnStore, SurvivesDamage) {
  std::mt19937_64 rng(3);
  ColumnStoreBuilder builder(kAll);
  for (int i = 0; i < 1500; ++i) builder.Add(RandomFields(rng, i % 4), i % 7);
  const std::string payload = std::move(builder).Finish();
  for (size_t cut = 0; cut < 200; ++cut) {
    (void)ColumnStore::Parse(std::string_view(payload).substr(0, cut), 1500);
  }
  for (int round = 0; round < 3000; ++round) {
    std::string damaged = payload;
    for (int k = 0; k < 3; ++k) {
      const size_t at = rng() % (round % 2 ? damaged.size() : 2000);
      damaged[at] = static_cast<char>(rng());
    }
    const auto store = ColumnStore::Parse(damaged, 1500);
    if (!store.ok()) continue;
    for (uint32_t row = 0; row < 1500; row += 97)
      (void)store.value().Fields(row);
  }
}

TEST(TextAnalyzer, CutsTextIntoWords) {
  TextOptions options;
  EXPECT_EQ(
      TextAnalyzer(options).Words("The Café's  naïve-ish Œuvre, 3.5x don't"),
      (Words{"the", "cafe", "naive", "ish", "oeuvre", "3", "5x", "dont"}));
  EXPECT_EQ(TextAnalyzer(options).Words("東京タワー ok"),
            (Words{"東", "京", "タ", "ワ", "ー", "ok"}));
  EXPECT_EQ(TextAnalyzer(options).Words("ΟΔΟΣ Привет Ёлка"),
            (Words{"οδοσ", "привет", "елка"}));
  options.fold_accents = false;
  EXPECT_EQ(TextAnalyzer(options).Words("CAFÉ"), (Words{"café"}));
  options.lowercase = false;
  EXPECT_EQ(TextAnalyzer(options).Words("CAFÉ"), (Words{"CAFÉ"}));
  options = {};
  options.tokenizer = TextOptions::Tokenizer::kWhitespace;
  EXPECT_EQ(TextAnalyzer(options).Words(" AB-12/c  x\t"),
            (Words{"ab-12/c", "x"}));
  options = {};
  options.turkish = true;
  options.fold_accents = false;
  options.stopwords_name = "turkish";
  EXPECT_EQ(TextAnalyzer(options).Words("ISPARTA ve İzmir'de Çay"),
            (Words{"ısparta", "izmir", "çay"}));
  options = {};
  options.stopwords_name = "english";
  options.stopwords = {"FOO"};
  options.min_length = 2;
  options.max_length = 5;
  EXPECT_EQ(TextAnalyzer(options).Words("the foo x quick elephants"),
            (Words{"quick"}));
  options = {};
  options.tokenizer = TextOptions::Tokenizer::kPrefix;
  options.max_prefix = 3;
  EXPECT_EQ(TextAnalyzer(options).Words("müzik a"),
            (Words{"mu", "muz", "muzik", "a"}));
  for (const char* odd : {"\xff\xfe", "\xe2\x82", "a\xcc", "'", "''s"}) {
    (void)TextAnalyzer({}).Words(odd);
  }
}

TEST(TextAnalyzer, StemsEnglish) {
  const std::map<std::string, std::string> expected = {
      {"caresses", "caress"},
      {"ponies", "poni"},
      {"cats", "cat"},
      {"feed", "feed"},
      {"agreed", "agre"},
      {"plastered", "plaster"},
      {"motoring", "motor"},
      {"sing", "sing"},
      {"conflated", "conflat"},
      {"hopping", "hop"},
      {"falling", "fall"},
      {"filing", "file"},
      {"happy", "happi"},
      {"sky", "sky"},
      {"relational", "relat"},
      {"conditional", "condit"},
      {"vietnamization", "vietnam"},
      {"triplicate", "triplic"},
      {"hopefulness", "hope"},
      {"goodness", "good"},
      {"adoption", "adopt"},
      {"replacement", "replac"},
      {"rate", "rate"},
      {"cease", "ceas"},
      {"controll", "control"},
      {"roll", "roll"},
      {"connections", "connect"},
      {"is", "is"}};
  for (const auto& [word, stem] : expected) EXPECT_EQ(StemEnglish(word), stem);
}

TEST(Postings, LengthCodes) {
  for (uint32_t n = 0; n <= 40; ++n) EXPECT_EQ(LengthOfCode(LengthCode(n)), n);
  for (uint32_t n = 41; n < 100000; n += 7) {
    EXPECT_NEAR(LengthOfCode(LengthCode(n)), n, n * 0.03) << n;
  }
  EXPECT_EQ(LengthCode(4'000'000'000u), 255);
}

struct Corpus {
  bool text;
  uint32_t rows;
  std::vector<std::string> sparse;            // values, when not text
  std::vector<std::vector<TermCount>> terms;  // when text
  std::vector<uint32_t> lengths;

  std::string Build(uint32_t begin, uint32_t end) const {
    PostingBuilder builder(text, end - begin);
    for (uint32_t i = begin; i < end; ++i) {
      if (text) {
        builder.AddText(i - begin, terms[i], lengths[i]);
      } else {
        builder.AddSparse(i - begin, sparse[i]);
      }
    }
    return std::move(builder).Finish();
  }
};

// Few frequent terms and many rare ones, as in real texts.
uint64_t Skewed(std::mt19937_64& rng, uint32_t terms) {
  const double u = static_cast<double>(rng() >> 11) / 9007199254740992.0;
  return static_cast<uint64_t>(std::pow(static_cast<double>(terms), u)) - 1;
}

Corpus MakeCorpus(bool text, uint32_t rows, uint32_t terms, uint64_t seed) {
  std::mt19937_64 rng(seed);
  Corpus corpus{text, rows, {}, {}, {}};
  for (uint32_t i = 0; i < rows; ++i) {
    std::map<uint64_t, uint32_t> counts;
    const uint32_t length = rng() % 11 == 0 ? 0 : 1 + rng() % 40;
    for (uint32_t k = 0; k < length; ++k) ++counts[Skewed(rng, terms)];
    if (text) {
      std::vector<TermCount> list;
      for (const auto& [term, count] : counts) {
        list.push_back({Hash64(std::to_string(term)), count});
      }
      std::sort(list.begin(), list.end(),
                [](const auto& a, const auto& b) { return a.term < b.term; });
      corpus.terms.push_back(list);
      corpus.lengths.push_back(length);
    } else {
      SparseVector v;
      for (const auto& [term, count] : counts) {
        v.indices.push_back(static_cast<uint32_t>(term));
        v.values.push_back(static_cast<float>(rng() % 1000) / 300.0f *
                           (rng() % 9 == 0 ? -1.0f : 1.0f));
      }
      corpus.sparse.push_back(SparseValue(v).value());
    }
  }
  return corpus;
}

void CheckSearches(const Corpus& corpus, const PostingIndex& index,
                   uint32_t terms, int queries) {
  std::mt19937_64 rng(corpus.rows + terms);
  Bm25 bm25;
  bm25.rows = index.rows_with_value();
  bm25.average_length = static_cast<double>(index.total_length()) /
                        std::max(1u, index.rows_with_value());
  for (int q = 0; q < queries; ++q) {
    PostingIndex::Request request;
    request.bm25 = bm25;
    request.top_k = 1 + rng() % 30;
    request.all = q % 4 == 3;
    std::map<uint64_t, float> wanted;
    for (size_t n = 1 + rng() % 8; n > 0; --n) {
      const uint64_t term = Skewed(rng, terms);
      if (corpus.text) {
        const uint64_t key = Hash64(std::to_string(term));
        wanted[key] = Bm25::Idf(bm25.rows, index.RowsWith(key));
      } else {
        wanted[term] = static_cast<float>(rng() % 100 + 1) / 50.0f *
                       (rng() % 7 == 0 ? -1.0f : 1.0f);
      }
    }
    for (const auto& [key, weight] : wanted)
      request.terms.push_back({key, weight});
    RowMask hidden(corpus.rows), allowed(corpus.rows);
    for (uint32_t i = 0; i < corpus.rows; ++i) {
      if (rng() % 5 == 0) hidden.Insert(i);
      if (rng() % 2 == 0) allowed.Insert(i);
    }
    if (q % 3 > 0) request.hidden = &hidden;
    if (q % 5 == 0) request.allowed = &allowed;

    TopKHeap heap(request.top_k);
    for (uint32_t i = 0; i < corpus.rows; ++i) {
      if (request.hidden && hidden.Contains(i)) continue;
      if (request.allowed && !allowed.Contains(i)) continue;
      uint32_t matched = 0;
      float score = 0;
      if (corpus.text) {
        for (const TermCount& t : corpus.terms[i]) {
          const auto it = wanted.find(t.term);
          if (it == wanted.end()) continue;
          ++matched;
          score += bm25.Score(
              it->second, static_cast<float>(t.count),
              bm25.Norm(LengthOfCode(LengthCode(corpus.lengths[i]))));
        }
      } else {
        score = SparseScore(request.terms, corpus.sparse[i], &matched);
      }
      if (matched == 0 || (request.all && matched < wanted.size())) continue;
      heap.Push(score, i);
    }
    const auto expected = heap.TakeSorted();
    const auto got = index.Search(request);
    ASSERT_EQ(got.size(), expected.size()) << q;
    std::vector<uint32_t> found = {0};
    for (const auto& e : expected) {
      if (e.ordinal != 0) found.push_back(e.ordinal);
    }
    std::sort(found.begin(), found.end());
    const std::vector<float> again = index.ScoreRows(request, found);
    for (const auto& e : expected) {
      const auto at = std::lower_bound(found.begin(), found.end(), e.ordinal);
      ASSERT_NEAR(again[at - found.begin()], e.score,
                  1e-4 * (1 + std::fabs(e.score)));
    }
    for (size_t i = 0; i < got.size(); ++i) {
      // Sums are rounded differently, so equal rows may change places.
      ASSERT_NEAR(got[i].score, expected[i].score,
                  1e-4 * (1 + std::fabs(expected[i].score)))
          << q << " " << i;
    }
  }
}

TEST(Postings, SearchFindsWhatAFullScanFinds) {
  for (bool text : {false, true}) {
    for (const auto& [rows, terms] : std::vector<std::pair<uint32_t, uint32_t>>{
             {1, 3}, {100, 20}, {4097, 300}, {30000, 5000}}) {
      const Corpus corpus = MakeCorpus(text, rows, terms, rows + text);
      const std::string payload = corpus.Build(0, rows);
      const auto index = PostingIndex::Parse(payload, rows);
      ASSERT_TRUE(index.ok());
      CheckSearches(corpus, index.value(), terms, rows > 10000 ? 60 : 200);
      if (HasFatalFailure()) return;
    }
  }
}

TEST(Postings, MergeIsTheSameAsBuildingAnew) {
  for (bool text : {false, true}) {
    const Corpus corpus = MakeCorpus(text, 6000, 700, 5 + text);
    const std::string a = corpus.Build(0, 2500), b = corpus.Build(2500, 6000);
    const auto first = PostingIndex::Parse(a, 2500);
    const auto second = PostingIndex::Parse(b, 3500);
    ASSERT_TRUE(first.ok() && second.ok());
    // Rows of the two alternate in the result, and every seventh is gone.
    std::vector<PostingMergeInput> inputs = {{&first.value(), nullptr},
                                             {&second.value(), nullptr}};
    std::vector<uint32_t> origin;
    std::vector<uint32_t> places(6000, PostingMergeInput::kGone);
    for (uint32_t i = 0; i < 3500; ++i) {
      for (uint32_t row : {i, 2500 + i}) {
        if ((row == i && i >= 2500) || row % 7 == 0) continue;
        places[row] = static_cast<uint32_t>(origin.size());
        origin.push_back(row);
      }
    }
    const std::vector<uint32_t> of_a(places.begin(), places.begin() + 2500);
    const std::vector<uint32_t> of_b(places.begin() + 2500, places.end());
    inputs[0].rows = &of_a;
    inputs[1].rows = &of_b;
    Corpus merged{text, static_cast<uint32_t>(origin.size()), {}, {}, {}};
    for (uint32_t row : origin) {
      if (text) {
        merged.terms.push_back(corpus.terms[row]);
        merged.lengths.push_back(corpus.lengths[row]);
      } else {
        merged.sparse.push_back(corpus.sparse[row]);
      }
    }
    const std::string got = MergePostings(text, merged.rows, inputs);
    const std::string expected = merged.Build(0, merged.rows);
    ASSERT_EQ(got.size(), expected.size());
    const auto differ = std::mismatch(got.begin(), got.end(), expected.begin());
    EXPECT_TRUE(got == expected)
        << text << " at " << differ.first - got.begin();
  }
}

TEST(Postings, SurvivesDamage) {
  std::mt19937_64 rng(9);
  for (bool text : {false, true}) {
    const Corpus corpus = MakeCorpus(text, 3000, 50, 8);
    const std::string payload = corpus.Build(0, 3000);
    for (int round = 0; round < 1500; ++round) {
      std::string damaged = payload;
      for (int k = 0; k < 4; ++k) {
        damaged[rng() % damaged.size()] = static_cast<char>(rng());
      }
      const auto index = PostingIndex::Parse(damaged, 3000);
      if (!index.ok()) continue;
      PostingIndex::Request request;
      for (uint64_t t = 0; t < 6; ++t) {
        request.terms.push_back({text ? Hash64(std::to_string(t)) : t, 1.0f});
      }
      (void)index.value().Search(request);
      for (uint32_t t = 0; t < std::min(60u, index.value().terms()); ++t) {
        index.value().ForEach(t, [](uint32_t, uint16_t) {});
      }
    }
  }
}

// Distances that add up to more than 32 bits must not send a search backwards.
TEST(Postings, DamagedListsStayInBounds) {
  constexpr uint32_t kRows = 20000;
  std::string list;
  AppendLe<uint32_t>(2, &list);
  list += std::string("\x20\x02", 2);  // 32 bits, weights as they are
  AppendLe<uint16_t>(0x3c00, &list);
  AppendLe<uint16_t>(0, &list);
  AppendLe<uint32_t>(9000, &list);
  AppendLe<uint32_t>(uint32_t{0} - 9001 + 100, &list);  // back to row 100
  AppendLe<uint32_t>(0x3c003c00, &list);
  while (list.size() % 4 != 0) list += '\0';
  const auto words = static_cast<uint32_t>(list.size() / 4);
  list.append(8, '\0');
  while (list.size() % 8 != 0) list += '\0';
  std::string payload;
  for (const uint32_t v : {0u, kRows, 2u, 1u}) AppendLe(v, &payload);
  AppendLe<uint64_t>(0, &payload);
  AppendLe<uint64_t>(list.size(), &payload);
  for (const uint32_t v : {7u, 0u, 0u, words}) AppendLe(v, &payload);
  payload += list;
  const auto index = PostingIndex::Parse(payload, kRows);
  ASSERT_TRUE(index.ok()) << index.status().message();
  PostingIndex::Request request;
  request.terms = {{7, 1.0f}};
  EXPECT_TRUE(index.value().Search(request).empty());
}

}  // namespace
}  // namespace aster
