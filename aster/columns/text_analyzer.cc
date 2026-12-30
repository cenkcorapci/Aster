// Steps of a word: cut out of the text, lower case, accents removed, stopwords
// and lengths checked, stem. Characters are classified by ranges written down
// here, as the C++ library has no tables of Unicode. Changing any of this makes
// stored terms differ from those of queries.

#include "aster/columns/text_analyzer.h"

#include <algorithm>
#include <sstream>
#include <utility>

#include "aster/core/hash.h"

namespace aster {
namespace {

struct StopwordList {
  const char* name;
  const char* words;
};

// As they are written. The constructor changes their characters like those of a
// text.
constexpr StopwordList kStopwords[] = {
    {"english",
     "a an and are as at be but by for from had has have he her his i if in "
     "into is it its me my no not of on or our she so such that the their then "
     "there these they this to was we were what when which who will with would "
     "you your"},
    {"turkish",
     "acaba ama ancak aslında az bana bazı belki ben beni benim beri bile bir "
     "biri birkaç birşey biz bize bizi bizim böyle bu buna bunda bundan bunlar "
     "bunu bunun çok çünkü da daha dahi de defa değil diye eğer en gibi hem "
     "hep "
     "hepsi her hiç için ile ise işte kadar kez ki kim kimse mı mi mu mü nasıl "
     "ne neden nerde nerede nereye niçin niye o olan olarak oldu olduğu olur "
     "ona "
     "ondan onlar onu onun oysa sanki sen seni senin siz sizi sizin şey şimdi "
     "şu "
     "şuna şunu tüm var ve veya ya yani yok zaten"},
    {"german",
     "aber als am an auch auf aus bei bin bis bist da damit das dass dein dem "
     "den der des die dir du durch ein eine einem einen einer eines er es euer "
     "für hatte hatten hier ich ihr im in ist ja kein mein mit nach nicht noch "
     "nur oder sein sich sie sind so über um und uns unser von vor war was "
     "wenn "
     "wer wie wir wird wo zu zum zur"},
    {"french",
     "à au aux avec ce ces cette dans de des du elle en est et eux il ils je "
     "la "
     "le les leur lui ma mais me même mes moi mon ne nos notre nous on ou où "
     "par "
     "pas pour qu que qui sa se ses si son sont sur ta te tes toi ton tu un "
     "une "
     "vos votre vous y été être"},
    {"spanish",
     "a al algo como con de del donde el ella ellos en entre era es esta este "
     "esto fue ha hay la las le les lo los más me mi muy no nos o para pero "
     "por "
     "porque que qué se ser si sin sobre son su sus también te tu un una uno y "
     "ya yo"},
    {"italian",
     "a ai al alla anche che chi ci come con da dal dalla dei del della di e è "
     "gli ha i il in io la le lei lo loro lui ma mi ne nel nella noi non o per "
     "più quale quando quello questo se si sono su sua suo ti tra tu un una "
     "uno "
     "voi"},
    {"portuguese",
     "a ao aos as às com como da das de do dos e é ela elas ele eles em entre "
     "era essa esse esta este eu foi há isso isto já lhe mais mas me meu minha "
     "muito na não nas no nos nós o os ou para pela pelo por que quem se sem "
     "ser "
     "seu sua são só também te tem um uma você"},
    {"dutch",
     "aan al als bij dan dat de den der deze die dit doch door dus een en er "
     "ge "
     "geen haar had heb hebben heeft het hij hoe hun ik in is ja je kan maar "
     "me "
     "met mij mijn naar niet nog nu of om ons ook op over te tot u uit van "
     "veel "
     "voor want was wat we wel werd wie wij wordt zij zijn zo zou"},
};

// ---------------------------------------------------------------------------
// Characters
// ---------------------------------------------------------------------------

// Next character of `text`, or U+FFFD for each byte that is not UTF-8.
char32_t NextCharacter(std::string_view text, size_t* at) {
  const auto byte = [&](size_t i) -> uint32_t {
    return i < text.size() ? static_cast<uint8_t>(text[i]) : 0;
  };
  const uint32_t c = byte(*at);
  const size_t size = c < 0x80   ? 1
                      : c < 0xC0 ? 0
                      : c < 0xE0 ? 2
                      : c < 0xF0 ? 3
                                 : 4;
  if (size == 1) {
    ++*at;
    return c;
  }
  char32_t out = c & (0x7Fu >> size);
  for (size_t i = 1; i < size; ++i) {
    const uint32_t next = byte(*at + i);
    if ((next & 0xC0) != 0x80) {
      ++*at;
      return 0xFFFD;
    }
    out = out << 6 | (next & 0x3F);
  }
  *at += size == 0 ? 1 : size;
  return size == 0 ? 0xFFFD : out;
}

void AppendCharacter(char32_t c, std::string* out) {
  const auto push = [&](uint32_t b) { out->push_back(static_cast<char>(b)); };
  if (c < 0x80) {
    push(c);
  } else if (c < 0x800) {
    push(0xC0 | c >> 6);
    push(0x80 | (c & 0x3F));
  } else if (c < 0x10000) {
    push(0xE0 | c >> 12);
    push(0x80 | (c >> 6 & 0x3F));
    push(0x80 | (c & 0x3F));
  } else {
    push(0xF0 | c >> 18);
    push(0x80 | (c >> 12 & 0x3F));
    push(0x80 | (c >> 6 & 0x3F));
    push(0x80 | (c & 0x3F));
  }
}

bool IsSpace(char32_t c) {
  return c <= 0x20 || c == 0x7F || c == 0x85 || c == 0xA0 || c == 0x1680 ||
         (c >= 0x2000 && c <= 0x200B) || c == 0x2028 || c == 0x2029 ||
         c == 0x202F || c == 0x205F || c == 0x3000 || c == 0xFEFF;
}

// Scripts that do not put spaces between words.
bool IsIdeograph(char32_t c) {
  return (c >= 0x3040 && c <= 0x30FF && c != 0x30FB) ||  // kana
         (c >= 0x3400 && c <= 0x4DBF) || (c >= 0x4E00 && c <= 0x9FFF) ||
         (c >= 0xF900 && c <= 0xFAFF) || (c >= 0x20000 && c <= 0x323AF) ||
         (c >= 0x0E00 && c <= 0x0E7F);  // Thai
}

// Accents as characters of their own, behind the letter.
bool IsMark(char32_t c) { return c >= 0x300 && c <= 0x36F; }

// Everything beyond ASCII is a letter unless it is known to be something else.
bool IsWordCharacter(char32_t c) {
  if (c < 0x80) {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
           (c >= '0' && c <= '9') || c == '_';
  }
  if (c < 0xC0) return c == 0xAA || c == 0xB5 || c == 0xBA;
  if (c == 0xD7 || c == 0xF7 || c == 0xFFFD || c == 0xFEFF) return false;
  if (c >= 0x2000 && c <= 0x2BFF) {
    // Raised and lowered digits; the rest is punctuation and symbols.
    return c >= 0x2070 && c <= 0x209C;
  }
  if (c >= 0x2E00 && c <= 0x2E7F) return false;
  if (c >= 0x3000 && c <= 0x303F) return c >= 0x3005 && c <= 0x3007;
  if (c == 0x30FB || (c >= 0xFE10 && c <= 0xFE6F)) return false;
  if (c >= 0xFF00 && c <= 0xFFEF) {
    return (c >= 0xFF10 && c <= 0xFF19) || (c >= 0xFF21 && c <= 0xFF3A) ||
           (c >= 0xFF41 && c <= 0xFF5A) || (c >= 0xFF66 && c <= 0xFFDC);
  }
  if (c == 0x60C || c == 0x61B || c == 0x61F || c == 0x6D4 || c == 0x964 ||
      c == 0x965 || c == 0x37E || c == 0x387 || c == 0x5BE || c == 0x5F3 ||
      c == 0x5F4 || (c >= 0x55A && c <= 0x55F) || c == 0x589 || c == 0x58A) {
    return false;
  }
  return c < 0x1F000 || c > 0x1FAFF;  // emoji and other pictures
}

// Latin, Greek, Cyrillic, Armenian and full-width letters. Others have no
// capitals here.
char32_t Lower(char32_t c, bool turkish) {
  if (turkish && c == 'I') return 0x131;
  if (c == 0x130) return 'i';
  if (c < 0x80) return c >= 'A' && c <= 'Z' ? c + 32 : c;
  if (c < 0x100) return c >= 0xC0 && c <= 0xDE && c != 0xD7 ? c + 32 : c;
  if (c < 0x180) {
    if (c == 0x178) return 0xFF;
    // Capital and small letter take turns, in two ranges with the capital first
    // at an odd number.
    const bool odd_is_upper =
        (c >= 0x139 && c <= 0x148) || (c >= 0x179 && c <= 0x17E);
    if (c == 0x131 || c == 0x138 || c == 0x149 || c == 0x17F) return c;
    return (c % 2 == 1) == odd_is_upper ? c + 1 : c;
  }
  if (c >= 0x370 && c < 0x400) {
    if (c >= 0x391 && c <= 0x3AB) return c + 32;
    if (c == 0x386) return 0x3AC;
    if (c >= 0x388 && c <= 0x38A) return c + 37;
    if (c == 0x38C) return 0x3CC;
    if (c == 0x38E || c == 0x38F) return c + 63;
    if (c == 0x3C2) return 0x3C3;  // sigma at the end of a word
    return c;
  }
  if (c >= 0x400 && c < 0x410) return c + 80;
  if (c >= 0x410 && c < 0x430) return c + 32;
  if ((c >= 0x460 && c < 0x482) || (c >= 0x48A && c < 0x4C0) ||
      (c >= 0x4D0 && c < 0x530) || (c >= 0x1E00 && c < 0x1E96) ||
      (c >= 0x1EA0 && c < 0x1F00)) {
    return c % 2 == 0 ? c + 1 : c;
  }
  if (c >= 0x531 && c <= 0x556) return c + 48;
  if (c >= 0xFF21 && c <= 0xFF3A) return c + 32;
  return c;
}

// Letters without their accents, for U+00C0 to U+017F; two for ligatures. '.':
// stays as it is.
constexpr const char* kPlainLetters[] = {
    "A", "A", "A", "A", "A", "A", "AE", "C", "E", "E", "E", "E", "I", "I", "I",
    "I", "D", "N", "O", "O", "O", "O", "O", ".", "O", "U", "U", "U", "U", "Y",
    "TH", "ss", "a", "a", "a", "a", "a", "a", "ae", "c", "e", "e", "e", "e",
    "i", "i", "i", "i", "d", "n", "o", "o", "o", "o", "o", ".", "o", "u", "u",
    "u", "u", "y", "th", "y",
    // U+0100
    "A", "a", "A", "a", "A", "a", "C", "c", "C", "c", "C", "c", "C", "c", "D",
    "d", "D", "d", "E", "e", "E", "e", "E", "e", "E", "e", "E", "e", "G", "g",
    "G", "g", "G", "g", "G", "g", "H", "h", "H", "h", "I", "i", "I", "i", "I",
    "i", "I", "i", "I", "i", "IJ", "ij", "J", "j", "K", "k", "k", "L", "l", "L",
    "l", "L", "l", "L", "l", "L", "l", "N", "n", "N", "n", "N", "n", "n", "N",
    "n", "O", "o", "O", "o", "O", "o", "OE", "oe", "R", "r", "R", "r", "R", "r",
    "S", "s", "S", "s", "S", "s", "S", "s", "T", "t", "T", "t", "T", "t", "U",
    "u", "U", "u", "U", "u", "U", "u", "U", "u", "U", "u", "W", "w", "Y", "y",
    "Y", "Z", "z", "Z", "z", "Z", "z", "s"};
static_assert(std::size(kPlainLetters) == 0x180 - 0xC0);

// Appends a letter without its accent.
void AppendPlain(char32_t c, std::string* out) {
  if (c >= 0xC0 && c < 0x180 && kPlainLetters[c - 0xC0][0] != '.') {
    out->append(kPlainLetters[c - 0xC0]);
    return;
  }
  if (c >= 0x1EA0 && c <= 0x1EF9) {  // Vietnamese
    // The block is ordered by vowel, and capitals have even numbers.
    const char plain = c < 0x1EB8   ? 'a'
                       : c < 0x1EC8 ? 'e'
                       : c < 0x1ECC ? 'i'
                       : c < 0x1EE4 ? 'o'
                       : c < 0x1EF2 ? 'u'
                                    : 'y';
    out->push_back(c % 2 == 0 ? static_cast<char>(plain - 32) : plain);
    return;
  }
  switch (c) {  // Greek and Cyrillic, lower case
    case 0x3AC:
      c = 0x3B1;
      break;
    case 0x3AD:
      c = 0x3B5;
      break;
    case 0x3AE:
      c = 0x3B7;
      break;
    case 0x3AF:
    case 0x3CA:
    case 0x390:
      c = 0x3B9;
      break;
    case 0x3CC:
      c = 0x3BF;
      break;
    case 0x3CD:
    case 0x3CB:
    case 0x3B0:
      c = 0x3C5;
      break;
    case 0x3CE:
      c = 0x3C9;
      break;
    case 0x451:
      c = 0x435;
      break;
    case 0x439:
      c = 0x438;
      break;
    case 0x1A0:
      c = 'O';
      break;
    case 0x1A1:
      c = 'o';
      break;
    case 0x1AF:
      c = 'U';
      break;
    case 0x1B0:
      c = 'u';
      break;
    case 0x218:
      c = 'S';
      break;
    case 0x219:
      c = 's';
      break;
    case 0x21A:
      c = 'T';
      break;
    case 0x21B:
      c = 't';
      break;
    default:
      break;
  }
  AppendCharacter(c, out);
}

size_t LengthOf(std::string_view word) {  // in characters
  return static_cast<size_t>(std::count_if(
      word.begin(), word.end(),
      [](char c) { return (static_cast<uint8_t>(c) & 0xC0) != 0x80; }));
}

// The first `characters` of a word.
std::string_view Head(std::string_view word, size_t characters) {
  size_t i = 0;
  while (i < word.size() && characters > 0) {
    ++i;
    while (i < word.size() && (static_cast<uint8_t>(word[i]) & 0xC0) == 0x80)
      ++i;
    --characters;
  }
  return word.substr(0, i);
}

std::vector<TermCount> Count(std::vector<uint64_t> terms) {
  std::sort(terms.begin(), terms.end());
  std::vector<TermCount> out;
  for (uint64_t term : terms) {
    if (out.empty() || out.back().term != term) out.push_back({term, 0});
    ++out.back().count;
  }
  return out;
}

}  // namespace

TextAnalyzer::TextAnalyzer(TextOptions options) : options_(std::move(options)) {
  const auto add = [&](const std::string& word) {
    // As the words of a text look when they are compared to it.
    std::string plain;
    for (size_t at = 0; at < word.size();) {
      char32_t c = NextCharacter(word, &at);
      if (options_.lowercase) c = Lower(c, options_.turkish);
      if (options_.fold_accents) {
        if (!IsMark(c)) AppendPlain(c, &plain);
      } else {
        AppendCharacter(c, &plain);
      }
    }
    if (!plain.empty()) stopwords_.insert(std::move(plain));
  };
  for (const StopwordList& list : kStopwords) {
    if (options_.stopwords_name != list.name) continue;
    std::istringstream words(list.words);
    for (std::string word; words >> word;) add(word);
  }
  for (const std::string& word : options_.stopwords) add(word);
}

bool TextAnalyzer::HasStopwords(std::string_view name) {
  return std::any_of(
      std::begin(kStopwords), std::end(kStopwords),
      [&](const StopwordList& list) { return name == list.name; });
}

std::vector<std::string> TextAnalyzer::StopwordLists() {
  std::vector<std::string> names;
  for (const StopwordList& list : kStopwords) names.push_back(list.name);
  return names;
}

template <typename Sink>
void TextAnalyzer::ForEachWord(std::string_view text, const Sink& sink) const {
  std::string word;
  // Lower case and accents are done by now, character by character.
  const auto end_word = [&] {
    if (word.empty()) return;
    std::string whole = std::exchange(word, {});
    if (stopwords_.count(whole) > 0) return;
    const size_t length = LengthOf(whole);
    if (length < options_.min_length || length > options_.max_length) return;
    if (options_.stemmer == TextOptions::Stemmer::kEnglish) {
      whole = StemEnglish(std::move(whole));
    }
    sink(whole);
  };
  const bool by_spaces =
      options_.tokenizer == TextOptions::Tokenizer::kWhitespace;
  for (size_t at = 0; at < text.size();) {
    char32_t c = NextCharacter(text, &at);
    if (!by_spaces && (c == '\'' || c == 0x2019) && !word.empty() &&
        at < text.size()) {
      size_t next = at;
      if (IsWordCharacter(NextCharacter(text, &next))) {
        // "dog's" and "Ankara'da" are about a dog and Ankara; "don't" is one
        // word.
        size_t end = at;
        while (end < text.size()) {
          size_t after = end;
          if (!IsWordCharacter(NextCharacter(text, &after))) break;
          end = after;
        }
        const std::string_view ending = text.substr(at, end - at);
        if (options_.turkish || ending == "s" || ending == "S") {
          end_word();
          at = end;
        }
        continue;
      }
    }
    if (by_spaces ? IsSpace(c) : !IsWordCharacter(c)) {
      end_word();
      continue;
    }
    if (!by_spaces && IsIdeograph(c)) {
      end_word();
      AppendCharacter(c, &word);
      end_word();
      continue;
    }
    if (options_.lowercase) c = Lower(c, options_.turkish);
    if (!options_.fold_accents) {
      AppendCharacter(c, &word);
    } else if (!IsMark(c)) {
      AppendPlain(c, &word);
    }
  }
  end_word();
}

std::vector<std::string> TextAnalyzer::Words(std::string_view text) const {
  std::vector<std::string> out;
  ForEachWord(text, [&](const std::string& word) {
    if (options_.tokenizer == TextOptions::Tokenizer::kPrefix) {
      const size_t length = LengthOf(word);
      for (size_t n = options_.min_prefix;
           n < length && n <= options_.max_prefix; ++n) {
        out.emplace_back(Head(word, n));
      }
    }
    out.push_back(word);
  });
  return out;
}

std::vector<TermCount> TextAnalyzer::Analyze(std::string_view text,
                                             uint32_t* length) const {
  std::vector<uint64_t> terms;
  *length = 0;
  ForEachWord(text, [&](const std::string& word) {
    ++*length;
    terms.push_back(Hash64(word));
    if (options_.tokenizer != TextOptions::Tokenizer::kPrefix) return;
    const size_t characters = LengthOf(word);
    for (size_t n = options_.min_prefix;
         n < characters && n <= options_.max_prefix; ++n) {
      terms.push_back(Hash64(Head(word, n)));
    }
  });
  return Count(std::move(terms));
}

std::vector<TermCount> TextAnalyzer::AnalyzeQuery(std::string_view text) const {
  std::vector<uint64_t> terms;
  ForEachWord(text,
              [&](const std::string& word) { terms.push_back(Hash64(word)); });
  return Count(std::move(terms));
}

// ---------------------------------------------------------------------------
// M. F. Porter, "An algorithm for suffix stripping", 1980.
// ---------------------------------------------------------------------------

namespace {

// A "measure" is the number of vowel-consonant sequences in what is left of a
// word without the suffix. Most rules ask for a minimum, so that short words
// stay whole.
class Porter {
 public:
  explicit Porter(std::string word) : w_(std::move(word)) {}

  std::string Stem() {
    Step1();
    if (w_.size() > 2) {
      Step2();
      Step3();
      Step4();
      Step5();
    }
    return std::move(w_);
  }

 private:
  bool Consonant(size_t i) const {
    switch (w_[i]) {
      case 'a':
      case 'e':
      case 'i':
      case 'o':
      case 'u':
        return false;
      case 'y':
        return i == 0 || !Consonant(i - 1);
      default:
        return true;
    }
  }
  // Vowel-consonant sequences in the first `n` letters.
  int Measure(size_t n) const {
    int m = 0;
    bool vowel = false;
    for (size_t i = 0; i < n; ++i) {
      const bool consonant = Consonant(i);
      if (consonant && vowel) ++m;
      vowel = !consonant;
    }
    return m;
  }
  bool HasVowel(size_t n) const {
    for (size_t i = 0; i < n; ++i) {
      if (!Consonant(i)) return true;
    }
    return false;
  }
  bool DoubleConsonant(size_t n) const {
    return n >= 2 && w_[n - 1] == w_[n - 2] && Consonant(n - 1);
  }
  // consonant-vowel-consonant, the last not w, x or y: "hop"
  bool ShortEnd(size_t n) const {
    if (n < 3 || !Consonant(n - 1) || Consonant(n - 2) || !Consonant(n - 3)) {
      return false;
    }
    const char c = w_[n - 1];
    return c != 'w' && c != 'x' && c != 'y';
  }
  bool Ends(std::string_view suffix) const {
    return w_.size() >= suffix.size() &&
           std::string_view(w_).substr(w_.size() - suffix.size()) == suffix;
  }
  size_t Before(std::string_view suffix) const {
    return w_.size() - suffix.size();
  }
  void Replace(std::string_view suffix, std::string_view with) {
    w_.replace(Before(suffix), suffix.size(), with);
  }
  // The first pair whose suffix matches decides.
  void ReplaceFirst(
      std::initializer_list<std::pair<std::string_view, std::string_view>>
          pairs) {
    for (const auto& [suffix, with] : pairs) {
      if (!Ends(suffix)) continue;
      if (Measure(Before(suffix)) > 0) Replace(suffix, with);
      return;
    }
  }

  // Plurals, -ed, -ing, and a final y if there is a vowel before it.
  void Step1() {
    if (Ends("sses") || Ends("ies")) {
      w_.resize(w_.size() - 2);
    } else if (Ends("s") && !Ends("ss")) {
      w_.pop_back();
    }
    if (Ends("eed")) {
      if (Measure(Before("eed")) > 0) w_.pop_back();
    } else {
      for (std::string_view suffix : {"ed", "ing"}) {
        if (!Ends(suffix)) continue;
        if (!HasVowel(Before(suffix))) break;
        w_.resize(Before(suffix));
        if (Ends("at") || Ends("bl") || Ends("iz")) {
          w_ += 'e';
        } else if (DoubleConsonant(w_.size()) && w_.back() != 'l' &&
                   w_.back() != 's' && w_.back() != 'z') {
          w_.pop_back();
        } else if (Measure(w_.size()) == 1 && ShortEnd(w_.size())) {
          w_ += 'e';
        }
        break;
      }
    }
    if (Ends("y") && HasVowel(w_.size() - 1)) w_.back() = 'i';
  }

  // Steps 2 and 3 shorten or remove suffixes, step 4 removes what is left.
  void Step2() {
    ReplaceFirst({{"ational", "ate"}, {"tional", "tion"}, {"enci", "ence"},
                  {"anci", "ance"},   {"izer", "ize"},    {"bli", "ble"},
                  {"alli", "al"},     {"entli", "ent"},   {"eli", "e"},
                  {"ousli", "ous"},   {"ization", "ize"}, {"ation", "ate"},
                  {"ator", "ate"},    {"alism", "al"},    {"iveness", "ive"},
                  {"fulness", "ful"}, {"ousness", "ous"}, {"aliti", "al"},
                  {"iviti", "ive"},   {"biliti", "ble"},  {"logi", "log"}});
  }
  void Step3() {
    ReplaceFirst({{"icate", "ic"},
                  {"ative", ""},
                  {"alize", "al"},
                  {"iciti", "ic"},
                  {"ical", "ic"},
                  {"ful", ""},
                  {"ness", ""}});
  }
  void Step4() {
    for (std::string_view suffix :
         {"al", "ance", "ence", "er", "ic", "able", "ible", "ant", "ement",
          "ment", "ent", "ion", "ou", "ism", "ate", "iti", "ous", "ive",
          "ize"}) {
      if (!Ends(suffix)) continue;
      const size_t n = Before(suffix);
      if (suffix == "ion" &&
          (n == 0 || (w_[n - 1] != 's' && w_[n - 1] != 't'))) {
        return;
      }
      if (Measure(n) > 1) w_.resize(n);
      return;
    }
  }
  // A final e, and one l of a double one.
  void Step5() {
    if (Ends("e")) {
      const size_t n = w_.size() - 1;
      const int m = Measure(n);
      if (m > 1 || (m == 1 && !ShortEnd(n))) w_.pop_back();
    }
    if (Ends("ll") && Measure(w_.size()) > 1) w_.pop_back();
  }

  std::string w_;
};

}  // namespace

std::string StemEnglish(std::string word) {
  const bool plain = std::all_of(word.begin(), word.end(),
                                 [](char c) { return c >= 'a' && c <= 'z'; });
  if (!plain || word.size() <= 2) return word;
  return Porter(std::move(word)).Stem();
}

}  // namespace aster
