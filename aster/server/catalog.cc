// Collections and their settings live in infos_ and, one line each, in the
// CATALOG file, which is rewritten as a whole on every change. It is written
// before a call returns, so a crash never loses an acknowledged change. Most
// methods take mu_ only to look up the Db.

#include "aster/server/catalog.h"

#include <dirent.h>
#include <fcntl.h>
#include <strings.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <charconv>
#include <chrono>
#include <cstdio>
#include <fstream>
#include <limits>
#include <sstream>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <utility>

#include "aster/columns/text_analyzer.h"
#include "aster/core/hash.h"
#include "aster/storage/atomic_file.h"

namespace aster {
namespace {

bool EqualIgnoringCase(const std::string& a, const std::string& b) {
  return a.size() == b.size() && ::strcasecmp(a.c_str(), b.c_str()) == 0;
}

uint32_t FirstSet(uint32_t a, uint32_t b, uint32_t c) {
  return a > 0 ? a : b > 0 ? b : c;
}

// A vector with the settings in effect for it.
VectorField ToField(const VectorInfo& vector, const CollectionInfo& info) {
  VectorField field;
  field.name = vector.name;
  field.dimension = vector.dimension;
  field.metric = vector.metric;
  field.encoding = vector.encoding;
  field.index = vector.index;
#if ASTER_ENABLE_HNSW
  HnswParams& hnsw = field.hnsw;
  hnsw.m = FirstSet(vector.hnsw_m, info.hnsw_m, hnsw.m);
  hnsw.ef_construction =
      FirstSet(vector.hnsw_ef_construction, info.hnsw_ef_construction,
               hnsw.ef_construction);
  hnsw.ef_search_default =
      FirstSet(vector.hnsw_ef_search_default, info.hnsw_ef_search_default,
               hnsw.ef_search_default);
#endif
  field.ivf.lists = FirstSet(vector.ivf_lists, info.ivf_lists, 0);
  field.ivf.probes = FirstSet(vector.ivf_probes, info.ivf_probes, 0);
  return field;
}

// The limits of the Db: a part of a split collection gets its share, and a
// tenth more for documents as they are not spread evenly. max_qps stays whole,
// as every part sees all searches.
ResourceLimits LimitsOf(const CollectionInfo& info) {
  ResourceLimits limits = info.resource_limits;
  const uint64_t n = info.virtual_nodes;
  if (n <= 1) return limits;
  const auto share = [n](uint64_t all) {
    return all == 0 ? 0 : all / n + all / n / 10 + 1;
  };
  limits.max_vectors = share(limits.max_vectors);
  limits.storage_quota_bytes = share(limits.storage_quota_bytes);
  if (limits.memory_budget_bytes > 0) {
    limits.memory_budget_bytes =
        std::max<size_t>(limits.memory_budget_bytes / n, size_t{1} << 20);
  }
  return limits;
}

// The only vector of a collection without named ones.
VectorInfo Unnamed(const CollectionInfo& info) {
  VectorInfo vector;
  vector.dimension = info.dimension;
  vector.metric = info.metric;
  vector.encoding = info.encoding;
  vector.index = info.index;
  return vector;
}

std::vector<std::string> SplitAt(const std::string& s, char separator) {
  std::vector<std::string> out;
  size_t begin = 0;
  for (;;) {
    const size_t end = s.find(separator, begin);
    out.push_back(s.substr(begin, end - begin));
    if (end == std::string::npos) return out;
    begin = end + 1;
  }
}

template <typename T>
bool ParseUnsigned(const std::string& s, T* out) {
  const auto [end, error] =
      std::from_chars(s.data(), s.data() + s.size(), *out);
  return error == std::errc() && end == s.data() + s.size() && !s.empty();
}

bool EnsureDir(const std::string& path) {
  if (path.empty()) return false;
  struct stat st{};
  if (::stat(path.c_str(), &st) == 0) return S_ISDIR(st.st_mode);
  return ::mkdir(path.c_str(), 0755) == 0;
}

// In the directory of a collection that is being dropped. Written before the
// collection leaves the catalog and removed last, so that a crash in between
// leaves nothing that a new collection of that name could take for its own.
constexpr const char* kDropped = "DROPPED";

bool IsDropped(const std::string& dir) {
  struct stat st{};
  return ::lstat((dir + "/" + kDropped).c_str(), &st) == 0;
}

// Best-effort recursive delete of a collection data directory.
void RemoveTree(const std::string& path) {
  DIR* dir = ::opendir(path.c_str());
  if (!dir) {
    ::remove(path.c_str());
    return;
  }
  while (dirent* ent = ::readdir(dir)) {
    const std::string name = ent->d_name;
    if (name == "." || name == ".." || name == kDropped) continue;
    const std::string child = path + "/" + name;
    struct stat st{};
    // Not stat(): what a link points to is not ours.
    if (::lstat(child.c_str(), &st) == 0 && S_ISDIR(st.st_mode)) {
      RemoveTree(child);
    } else {
      ::remove(child.c_str());
    }
  }
  ::closedir(dir);
  ::remove((path + "/" + kDropped).c_str());
  ::rmdir(path.c_str());
}

// Collections whose drop a crash interrupted.
std::unordered_set<std::string> FindDropped(const std::string& data_dir) {
  std::unordered_set<std::string> dropped;
  if (DIR* dir = ::opendir(data_dir.c_str())) {
    while (dirent* ent = ::readdir(dir)) {
      const std::string child = data_dir + "/" + ent->d_name;
      if (ent->d_name[0] != '.' && IsDropped(child)) {
        dropped.insert(ent->d_name);
      }
    }
    ::closedir(dir);
  }
  return dropped;
}

}  // namespace

Catalog::Catalog(Options options) : options_(std::move(options)) {}

Catalog::~Catalog() {
  // Close the files before another process may open them.
  dbs_.clear();
  if (lock_fd_ >= 0) ::close(lock_fd_);
}

Status Catalog::Lock() {
  // The dot keeps it apart from the directories of collections.
  const std::string path = options_.data_dir + "/CATALOG.lock";
  lock_fd_ = ::open(path.c_str(), O_CREAT | O_RDWR | O_CLOEXEC, 0644);
  if (lock_fd_ < 0) return Status::IoError("cannot create " + path);
  // Not every file system can lock; go on without on those.
  if (::flock(lock_fd_, LOCK_EX | LOCK_NB) != 0 && errno == EWOULDBLOCK) {
    return Status::Unavailable("data directory is in use by another process: " +
                               options_.data_dir);
  }
  return Status::Ok();
}

Result<std::unique_ptr<Catalog>> Catalog::Open(Options options) {
  if (options.data_dir.empty()) {
    return Status::InvalidArgument("Catalog requires data_dir");
  }
  if (!EnsureDir(options.data_dir)) {
    return Status::IoError("cannot create data_dir");
  }
  auto catalog = std::unique_ptr<Catalog>(new Catalog(std::move(options)));
  if (auto st = catalog->Lock(); !st.ok()) return st;
  if (auto st = catalog->Load(); !st.ok()) return st;
  return catalog;
}

Status Catalog::ValidateName(const std::string& name) {
  // Parts of split collections have '~' and more in their names.
  const bool part = name.find('~') != std::string::npos;
  if (name.empty() || name.size() > (part ? 160 : 128)) {
    return Status::InvalidArgument("invalid collection name");
  }
  for (char c : name) {
    const bool ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                    (c >= '0' && c <= '9') || c == '_' || c == '-' || c == '~';
    if (!ok) return Status::InvalidArgument("invalid collection name");
  }
  if (name == "CATALOG" || name == "." || name == "..") {
    return Status::InvalidArgument("reserved collection name");
  }
  return Status::Ok();
}

std::string Catalog::MetricToString(Metric m) {
  switch (m) {
    case Metric::kL2:
      return "l2";
    case Metric::kDot:
      return "dot";
    case Metric::kCosine:
      return "cosine";
    case Metric::kL1:
      return "l1";
    case Metric::kHamming:
      return "hamming";
    case Metric::kJaccard:
      return "jaccard";
  }
  return "cosine";
}

Result<Metric> Catalog::MetricFromString(const std::string& s) {
  if (s == "l2" || s == "L2") return Metric::kL2;
  if (s == "dot" || s == "DOT") return Metric::kDot;
  if (s == "cosine" || s == "COSINE") return Metric::kCosine;
  if (s == "l1" || s == "L1") return Metric::kL1;
  if (s == "hamming" || s == "HAMMING") return Metric::kHamming;
  if (s == "jaccard" || s == "JACCARD") return Metric::kJaccard;
  return Status::InvalidArgument("unknown metric");
}

std::string Catalog::EncodingToString(VectorEncoding e) {
  switch (e) {
    case VectorEncoding::kFloat32:
      return "float32";
    case VectorEncoding::kFloat16:
      return "float16";
    case VectorEncoding::kInt8Sq:
      return "int8";
    case VectorEncoding::kBinaryRabitq:
      return "binary";
    case VectorEncoding::kBits:
      return "bits";
    case VectorEncoding::kInt10:
      return "int10";
  }
  return "float32";
}

Result<VectorEncoding> Catalog::EncodingFromString(const std::string& s) {
  for (const auto e : {VectorEncoding::kFloat32, VectorEncoding::kFloat16,
                       VectorEncoding::kInt8Sq, VectorEncoding::kBinaryRabitq,
                       VectorEncoding::kBits, VectorEncoding::kInt10}) {
    if (EncodingToString(e) == s) return e;
  }
  return Status::InvalidArgument("unknown encoding");
}

std::string Catalog::IndexToString(IndexKind k) {
  switch (k) {
    case IndexKind::kHnsw:
      return "hnsw";
    case IndexKind::kIvf:
      return "ivf";
    case IndexKind::kFlat:
      return "flat";
  }
  return "hnsw";
}

Result<IndexKind> Catalog::IndexFromString(const std::string& s) {
  for (const auto k : {IndexKind::kHnsw, IndexKind::kIvf, IndexKind::kFlat}) {
    if (IndexToString(k) == s) return k;
  }
  return Status::InvalidArgument("unknown index");
}

std::string Catalog::ConsistencyToString(Consistency c) {
  switch (c) {
    case Consistency::kOne:
      return "one";
    case Consistency::kQuorum:
      return "quorum";
    case Consistency::kAll:
      return "all";
    case Consistency::kLocalOne:
      return "local_one";
    case Consistency::kLocalQuorum:
      return "local_quorum";
    case Consistency::kEachQuorum:
      return "each_quorum";
  }
  return "quorum";
}

Result<Consistency> Catalog::ConsistencyFromString(const std::string& s) {
  for (const auto c : {Consistency::kOne, Consistency::kQuorum,
                       Consistency::kAll, Consistency::kLocalOne,
                       Consistency::kLocalQuorum, Consistency::kEachQuorum}) {
    if (ConsistencyToString(c) == s) return c;
  }
  return Status::InvalidArgument(
      "consistency must be one, quorum, all, local_one, local_quorum or "
      "each_quorum");
}

Result<CollectionShape> Catalog::ShapeOf(const CollectionInfo& info) {
  std::vector<VectorField> named;
  for (const VectorInfo& vector : info.vectors) {
    named.push_back(ToField(vector, info));
  }
  auto vectors = VectorSchema::Make(ToField(Unnamed(info), info),
                                    std::move(named), !info.columns.empty());
  if (!vectors.ok()) return vectors.status();
  auto columns = ColumnSchema::Make(info.columns);
  if (!columns.ok()) return columns.status();
  return CollectionShape{std::move(vectors).value(),
                         std::move(columns).value(),
                         info.ttl_seconds,
                         info.virtual_nodes,
                         info.epoch,
                         info.layout,
                         info.next_nodes,
                         info.next_epoch,
                         info.resize_phase};
}

Status Catalog::CheckReplication(Replication* replication) {
  constexpr uint32_t kMaxReplicas = 64;
  if (replication->factor > kMaxReplicas) {
    return Status::InvalidArgument("replication_factor must be at most 64");
  }
  if (replication->datacenters.empty()) return Status::Ok();
  uint32_t total = 0;
  for (const auto& [datacenter, copies] : replication->datacenters) {
    if (!ValidateName(datacenter).ok() || copies == 0 ||
        copies > kMaxReplicas - total) {
      return Status::InvalidArgument(
          "datacenters must have valid names and 1 to 64 copies in total");
    }
    total += copies;
  }
  if (replication->factor != 0 && replication->factor != total) {
    return Status::InvalidArgument(
        "replication_factor must equal the sum of datacenters");
  }
  replication->factor = total;
  return Status::Ok();
}

Status Catalog::Check(CollectionInfo* info) {
  if (auto st = CheckReplication(&info->replication); !st.ok()) return st;
  if (info->ttl_seconds > kMaxTtlSeconds) {
    return Status::InvalidArgument("ttl_seconds too large");
  }
  for (const ColumnInfo& column : info->columns) {
    // Both name scores in the answers to searches.
    if (column.name == "vector" ||
        std::any_of(
            info->vectors.begin(), info->vectors.end(),
            [&](const VectorInfo& v) { return v.name == column.name; })) {
      return Status::InvalidArgument("column " + column.name +
                                     ": this is the name of a vector");
    }
    if (column.search && !column.text.stopwords_name.empty() &&
        !TextAnalyzer::HasStopwords(column.text.stopwords_name)) {
      std::string known;
      for (const std::string& name : TextAnalyzer::StopwordLists()) {
        known += (known.empty() ? "" : ", ") + name;
      }
      return Status::InvalidArgument("column " + column.name +
                                     ": there are stopwords for " + known);
    }
  }
  uint64_t dimension = info->dimension;
  if (!info->vectors.empty()) dimension = 0;
  for (const VectorInfo& vector : info->vectors) {
    if (vector.name.size() > 64 || !ValidateName(vector.name).ok() ||
        vector.name.find('~') != std::string::npos) {
      return Status::InvalidArgument("invalid vector name");
    }
    if (vector.dimension == 0) {
      return Status::InvalidArgument(vector.name + ": dimension must be > 0");
    }
    if (vector.dimension > kMaxDimension) {
      return Status::InvalidArgument(vector.name + ": dimension too large");
    }
    dimension += vector.dimension;
  }
  if (dimension == 0 && info->columns.empty()) {
    return Status::InvalidArgument("dimension must be > 0");
  }
  if (info->vectors.empty() && dimension > kMaxDimension) {
    return Status::InvalidArgument("dimension too large");
  }
  const auto shape = ShapeOf(*info);
  if (!shape.ok()) return shape.status();
  const std::vector<VectorField>& fields = shape.value().vectors.fields();
  // What the schema worked out goes back into the settings.
  info->dimension = static_cast<uint32_t>(dimension);
  if (info->vectors.empty() && !fields.empty()) {
    info->encoding = fields[0].encoding;
  }
  for (size_t i = 0; i < info->vectors.size(); ++i) {
    info->vectors[i].encoding = fields[i].encoding;
  }
  return Status::Ok();
}

std::string Catalog::CollectionDir(const std::string& name) const {
  return options_.data_dir + "/" + name;
}

namespace {

// Before the metric of collections with settings that releases before 1.7.0 do
// not know, so that those refuse the catalog instead of dropping the settings.
constexpr std::string_view kExtended = "ext:";

VectorEncoding ImpliedEncoding(Metric metric) {
  return IsBitMetric(metric) ? VectorEncoding::kBits : VectorEncoding::kFloat32;
}

// Escapes what separates the parts of a line, like URLs do: %XX.
void AppendEscaped(std::string_view text, std::string* out) {
  static const char kHex[] = "0123456789ABCDEF";
  for (const char c : text) {
    const auto byte = static_cast<unsigned char>(c);
    if (byte <= ' ' || byte == 0x7F || c == '%' || c == ':' || c == ',') {
      *out += '%';
      *out += kHex[byte >> 4];
      *out += kHex[byte & 15];
    } else {
      *out += c;
    }
  }
}

bool Unescape(std::string_view text, std::string* out) {
  const auto digit = [](char c) {
    return c >= '0' && c <= '9'   ? c - '0'
           : c >= 'A' && c <= 'F' ? c - 'A' + 10
                                  : -1;
  };
  for (size_t i = 0; i < text.size(); ++i) {
    if (text[i] != '%') {
      *out += text[i];
      continue;
    }
    if (i + 2 >= text.size()) return false;
    const int high = digit(text[i + 1]);
    const int low = digit(text[i + 2]);
    if (high < 0 || low < 0) return false;
    *out += static_cast<char>(high * 16 + low);
    i += 2;
  }
  return true;
}

// name:type[:tokenizer:stemmer:flags:min_length:max_length:min_prefix:
// max_prefix:k1:b:stopword list:stopword,stopword...]
std::string ColumnText(const ColumnInfo& column) {
  std::string out = column.name + ':' + ColumnTypeName(column.type);
  if (!column.search) return out;
  const TextOptions& text = column.text;
  const auto number = [&](auto value) {
    char buffer[32];
    const auto end = std::to_chars(buffer, buffer + sizeof(buffer), value).ptr;
    (out += ':').append(buffer, end);
  };
  number(static_cast<int>(text.tokenizer));
  number(static_cast<int>(text.stemmer));
  number(int{text.lowercase} | int{text.fold_accents} << 1 |
         int{text.turkish} << 2);
  for (const uint32_t length :
       {text.min_length, text.max_length, text.min_prefix, text.max_prefix}) {
    number(length);
  }
  number(text.k1);
  number(text.b);
  out += ':';
  AppendEscaped(text.stopwords_name, &out);
  out += ':';
  for (size_t i = 0; i < text.stopwords.size(); ++i) {
    if (i > 0) out += ',';
    AppendEscaped(text.stopwords[i], &out);
  }
  return out;
}

bool ParseColumnText(const std::string& in, ColumnInfo* column) {
  const std::vector<std::string> parts = SplitAt(in, ':');
  if (parts.size() != 2 && parts.size() != 13) return false;
  const auto type = ParseColumnType(parts[1]);
  if (!type) return false;
  column->name = parts[0];
  column->type = *type;
  if (parts.size() == 2) return true;
  column->search = true;
  TextOptions& text = column->text;
  uint32_t tokenizer = 0, stemmer = 0, flags = 0;
  const auto real = [](const std::string& s, float* out) {
    const auto [end, error] =
        std::from_chars(s.data(), s.data() + s.size(), *out);
    return error == std::errc() && end == s.data() + s.size();
  };
  if (!ParseUnsigned(parts[2], &tokenizer) || tokenizer > 2 ||
      !ParseUnsigned(parts[3], &stemmer) || stemmer > 1 ||
      !ParseUnsigned(parts[4], &flags) || flags > 7 ||
      !ParseUnsigned(parts[5], &text.min_length) ||
      !ParseUnsigned(parts[6], &text.max_length) ||
      !ParseUnsigned(parts[7], &text.min_prefix) ||
      !ParseUnsigned(parts[8], &text.max_prefix) || !real(parts[9], &text.k1) ||
      !real(parts[10], &text.b) || !Unescape(parts[11], &text.stopwords_name)) {
    return false;
  }
  text.tokenizer = static_cast<TextOptions::Tokenizer>(tokenizer);
  text.stemmer = static_cast<TextOptions::Stemmer>(stemmer);
  text.lowercase = (flags & 1) != 0;
  text.fold_accents = (flags & 2) != 0;
  text.turkish = (flags & 4) != 0;
  if (parts[12].empty()) return true;
  for (const std::string& word : SplitAt(parts[12], ',')) {
    if (!Unescape(word, &text.stopwords.emplace_back())) return false;
  }
  return true;
}

// One line of the CATALOG file; see the comment at Catalog.
std::string CatalogLine(const CollectionInfo& info) {
  std::ostringstream out;
  const bool named = !info.vectors.empty();
  const bool extended = info.encoding != ImpliedEncoding(info.metric) ||
                        info.index != IndexKind::kHnsw || info.ivf_lists > 0 ||
                        info.ivf_probes > 0 || !info.columns.empty() ||
                        info.ttl_seconds > 0 || info.virtual_nodes > 1 ||
                        !info.epoch.empty() || info.layout != 1 ||
                        info.resize_phase != ResizePhase::kStable;
  out << info.name << '\t' << info.dimension << '\t'
      << (extended && !named ? kExtended : "")
      << (named ? "named" : Catalog::MetricToString(info.metric)) << '\t'
      << ToString(info.storage_mode) << '\t' << info.resource_limits.max_vectors
      << '\t' << info.resource_limits.memory_budget_bytes << '\t'
      << info.resource_limits.max_qps << '\t'
      << info.resource_limits.storage_quota_bytes << '\t'
      << ToString(info.resource_limits.isolation);
#if ASTER_ENABLE_HNSW
  out << '\t' << info.hnsw_m << '\t' << info.hnsw_ef_construction << '\t'
      << info.hnsw_ef_search_default;
#else
  out << "\t0\t0\t0";
#endif
  if (named || extended) {
    out << '\t' << Catalog::EncodingToString(info.encoding) << '\t'
        << Catalog::IndexToString(info.index) << '\t' << info.ivf_lists << '\t'
        << info.ivf_probes;
  }
  for (const VectorInfo& v : info.vectors) {
    out << '\t' << v.name << ':' << v.dimension << ':'
        << Catalog::MetricToString(v.metric) << ':'
        << Catalog::EncodingToString(v.encoding) << ':'
        << Catalog::IndexToString(v.index) << ':' << v.hnsw_m << ':'
        << v.hnsw_ef_construction << ':' << v.hnsw_ef_search_default << ':'
        << v.ivf_lists << ':' << v.ivf_probes;
  }
  if (info.ttl_seconds > 0) out << "\t+ttl=" << info.ttl_seconds;
  if (info.virtual_nodes > 1 || !info.epoch.empty()) {
    out << "\t+virtual_nodes=" << info.virtual_nodes << ':' << info.epoch;
  }
  if (info.layout != 1 || info.resize_phase != ResizePhase::kStable) {
    out << "\t+layout=" << info.layout << ':'
        << static_cast<int>(info.resize_phase) << ':' << info.next_nodes << ':'
        << info.next_epoch;
  }
  for (const ColumnInfo& column : info.columns) {
    out << "\t+column=" << ColumnText(column);
  }
  out << '\n';
  return out.str();
}

bool ParseCatalogLine(const std::string& line, CollectionInfo* info) {
  const std::vector<std::string> columns = SplitAt(line, '\t');
  const size_t n = columns.size();
  // A line may end after certain groups of columns, see catalog.h. Those
  // written by older releases end early.
  if (n < 3 || (n > 4 && n < 9)) return false;
  info->name = columns[0];
  if (!ParseUnsigned(columns[1], &info->dimension)) return false;
  const bool named = columns[2] == "named";
  if (!named) {
    const bool extended = columns[2].starts_with(kExtended);
    const auto metric = Catalog::MetricFromString(
        columns[2].substr(extended ? kExtended.size() : 0));
    if (!metric.ok() || extended != (n > 12)) return false;
    info->metric = metric.value();
    info->encoding = ImpliedEncoding(info->metric);
  }
  if (n > 3) {
    const auto mode = StorageModeFromString(columns[3]);
    if (!mode) return false;
    info->storage_mode = *mode;
  }
  if (n > 4) {
    ResourceLimits& limits = info->resource_limits;
    const auto isolation = IsolationLevelFromString(columns[8]);
    if (!ParseUnsigned(columns[4], &limits.max_vectors) ||
        !ParseUnsigned(columns[5], &limits.memory_budget_bytes) ||
        !ParseUnsigned(columns[6], &limits.max_qps) ||
        !ParseUnsigned(columns[7], &limits.storage_quota_bytes) || !isolation) {
      return false;
    }
    limits.isolation = *isolation;
  }
#if ASTER_ENABLE_HNSW
  uint32_t* const hnsw[] = {&info->hnsw_m, &info->hnsw_ef_construction,
                            &info->hnsw_ef_search_default};
  for (size_t i = 0; i < 3 && 9 + i < n; ++i) {
    if (!columns[9 + i].empty() && !ParseUnsigned(columns[9 + i], hnsw[i])) {
      return false;
    }
  }
#endif
  if (n > 12) {
    if (n < 16) return false;
    const auto encoding = Catalog::EncodingFromString(columns[12]);
    const auto index = Catalog::IndexFromString(columns[13]);
    if (!encoding.ok() || !index.ok() ||
        !ParseUnsigned(columns[14], &info->ivf_lists) ||
        !ParseUnsigned(columns[15], &info->ivf_probes)) {
      return false;
    }
    info->encoding = encoding.value();
    info->index = index.value();
  }
  for (size_t i = 16; i < n; ++i) {
    if (columns[i].starts_with('+')) {
      const size_t equals = columns[i].find('=');
      if (equals == std::string::npos) return false;
      const std::string key = columns[i].substr(1, equals - 1);
      const std::string value = columns[i].substr(equals + 1);
      if (key == "ttl") {
        if (!ParseUnsigned(value, &info->ttl_seconds)) return false;
      } else if (key == "virtual_nodes") {
        const std::vector<std::string> parts = SplitAt(value, ':');
        if (parts.size() != 2 ||
            !ParseUnsigned(parts[0], &info->virtual_nodes) ||
            info->virtual_nodes < 1 || info->virtual_nodes > 1024 ||
            !Catalog::ValidateName(parts[1]).ok()) {
          return false;
        }
        info->epoch = parts[1];
      } else if (key == "layout") {
        const std::vector<std::string> parts = SplitAt(value, ':');
        uint32_t phase = 0;
        if (parts.size() != 4 || !ParseUnsigned(parts[0], &info->layout) ||
            info->layout < 1 || !ParseUnsigned(parts[1], &phase) ||
            phase > static_cast<uint32_t>(ResizePhase::kRetiring) ||
            !ParseUnsigned(parts[2], &info->next_nodes) ||
            info->next_nodes > 1024 ||
            (!parts[3].empty() && !Catalog::ValidateName(parts[3]).ok())) {
          return false;
        }
        info->resize_phase = static_cast<ResizePhase>(phase);
        info->next_epoch = parts[3];
      } else if (key == "column") {
        if (!ParseColumnText(value, &info->columns.emplace_back()))
          return false;
      } else {
        return false;  // of a later release
      }
      continue;
    }
    const std::vector<std::string> parts = SplitAt(columns[i], ':');
    if (parts.size() != 10) return false;
    const auto metric = Catalog::MetricFromString(parts[2]);
    const auto encoding = Catalog::EncodingFromString(parts[3]);
    const auto index = Catalog::IndexFromString(parts[4]);
    if (!metric.ok() || !encoding.ok() || !index.ok()) return false;
    VectorInfo v;
    v.name = parts[0];
    v.metric = metric.value();
    v.encoding = encoding.value();
    v.index = index.value();
    if (!ParseUnsigned(parts[1], &v.dimension) ||
        !ParseUnsigned(parts[5], &v.hnsw_m) ||
        !ParseUnsigned(parts[6], &v.hnsw_ef_construction) ||
        !ParseUnsigned(parts[7], &v.hnsw_ef_search_default) ||
        !ParseUnsigned(parts[8], &v.ivf_lists) ||
        !ParseUnsigned(parts[9], &v.ivf_probes)) {
      return false;
    }
    info->vectors.push_back(std::move(v));
  }
  return named == !info->vectors.empty();
}

// Settings that only mean something in a cluster.
Status CheckLocalReplication(uint32_t factor, bool datacenters) {
  if (datacenters) {
    return Status::InvalidArgument("datacenters require a cluster");
  }
  if (factor <= 1) return Status::Ok();
  return Status::InvalidArgument(
      "replication_factor above 1 needs a cluster (docs/cluster.md)");
}

}  // namespace

std::string Catalog::ToLine(const CollectionInfo& info) {
  return CatalogLine(info);
}

Result<CollectionInfo> Catalog::FromLine(const std::string& line) {
  CollectionInfo info;
  std::string text = line;
  if (text.ends_with('\n')) text.pop_back();
  if (!ParseCatalogLine(text, &info)) {
    return Status::Corruption("bad collection settings");
  }
  if (auto st = ValidateName(info.name); !st.ok()) return st;
  if (info.configured()) {
    if (auto st = Check(&info); !st.ok()) return st;
  }
  return info;
}

Result<std::shared_ptr<Db>> Catalog::OpenDb(const CollectionInfo& info) const {
  Db::Options options;
  if (info.vectors.empty()) {
    const VectorField field = ToField(Unnamed(info), info);
    options.dimension = field.dimension;
    options.metric = field.metric;
    options.vector_encoding = field.encoding;
    options.index = field.index;
    options.ivf_params = field.ivf;
#if ASTER_ENABLE_HNSW
    options.hnsw_params = field.hnsw;
#endif
  }
  for (const VectorInfo& vector : info.vectors) {
    options.vectors.push_back(ToField(vector, info));
  }
  options.columns = info.columns;
  options.data_dir = CollectionDir(info.name);
  options.wal_sync = options_.wal_sync;
  // The parts of a split collection share what a whole one gets.
  constexpr size_t kMinFlushBytes = size_t{4} << 20;
  options.memtable_flush_bytes =
      std::max(options_.memtable_flush_bytes / info.virtual_nodes,
               std::min(options_.memtable_flush_bytes, kMinFlushBytes));
  options.compaction_tier_threshold = options_.compaction_tier_threshold;
  options.max_segments_before_compact = options_.max_segments_before_compact;
  options.idle_compaction_ms = options_.idle_compaction_ms;
  options.purge_tombstones_before = [ask = options_.purge_tombstones_before,
                                     name = info.name, fence = FenceOf(info)] {
    if (fence->filling) return Timestamp{0};
    return ask ? ask(name) : std::numeric_limits<Timestamp>::max();
  };
  options.storage_mode = info.storage_mode;
  options.object_store = options_.object_store;
  options.resource_limits = LimitsOf(info);
  options.memory_budget_bytes = options.resource_limits.memory_budget_bytes;
  try {
    auto db = Db::Open(options);
    if (!db.ok()) return db.status();
    return std::shared_ptr<Db>(std::move(db.value()));
  } catch (const std::system_error& e) {  // each has threads of its own
    return Status::ResourceExhausted(
        std::string("cannot open another collection: ") + e.what());
  }
}

std::shared_ptr<Catalog::Fence> Catalog::FenceOf(
    const CollectionInfo& info) const {
  std::shared_ptr<Fence>& fence = fences_[info.name];
  if (fence == nullptr) {
    fence = std::make_shared<Fence>();
    fence->layout = info.layout;
    fence->filling = info.resize_phase == ResizePhase::kCopying;
  }
  return fence;
}

Result<Catalog::Pass> Catalog::Enter(const std::string& collection,
                                     uint32_t layout) const {
  Pass pass;
  if (layout == 0) return pass;
  {
    std::lock_guard lock(mu_);
    const auto info = infos_.find(collection);
    if (info == infos_.end()) return Status::NotFound("collection not found");
    pass.fence = FenceOf(info->second);
  }
  pass.lock = std::shared_lock<std::shared_mutex>(pass.fence->mu);
  if (pass.fence->layout > layout) {
    return Status::Aborted("the parts of the collection changed");
  }
  return pass;
}

void Catalog::ApplySearchDefaults(const CollectionInfo& info, Db& db) {
  const auto apply = [&](size_t i, const VectorField& field) {
    uint32_t ef_search = 0;
#if ASTER_ENABLE_HNSW
    ef_search = field.hnsw.ef_search_default;
#endif
    db.SetSearchDefaults(i, ef_search, field.ivf.probes);
  };
  if (info.vectors.empty()) apply(0, ToField(Unnamed(info), info));
  for (size_t i = 0; i < info.vectors.size(); ++i) {
    apply(i, ToField(info.vectors[i], info));
  }
}

Status Catalog::Load() {
  const auto dropped = FindDropped(options_.data_dir);
  const std::string path = options_.data_dir + "/CATALOG";
  std::ifstream in(path);
  if (!in && dropped.empty()) return Status::Ok();

  std::string line;
  while (std::getline(in, line)) {
    if (line.empty()) continue;
    CollectionInfo info;
    if (!ParseCatalogLine(line, &info)) {
      return Status::Corruption("bad CATALOG line");
    }
    if (auto st = ValidateName(info.name); !st.ok()) return st;
    // A crash came between the marker and the catalog without it.
    if (dropped.count(info.name) > 0) continue;

    // Lifecycle phase 1: created-but-not-configured placeholders are durable,
    // but their underlying Db is opened only during ConfigureCollection().
    if (info.configured()) {
      if (auto st = Check(&info); !st.ok()) {
        return Status::Corruption("bad CATALOG line: " + st.message());
      }
      if (auto st = SetShape(info); !st.ok()) return st;
      auto db = OpenDb(info);
      if (!db.ok()) return db.status();
      dbs_[info.name] = std::move(db).value();
    }
    infos_[info.name] = info;
  }
  if (in.bad()) return Status::IoError("cannot read CATALOG");
  if (dropped.empty()) return Status::Ok();
  // Finish the drops. The markers go last: without one, a line that is still in
  // the catalog would bring its collection back, empty.
  if (auto st = PersistCatalog(); !st.ok()) return st;
  for (const std::string& name : dropped) RemoveTree(CollectionDir(name));
  return Status::Ok();
}

Status Catalog::PersistCatalog() const {
  std::string text;
  for (const auto& [_, info] : infos_) text += CatalogLine(info);
  // Synced: losing this file means losing every collection.
  return WriteFileAtomic(options_.data_dir + "/CATALOG", text, /*sync=*/true);
}

Status Catalog::CreateCollectionCreated(const std::string& name) {
  std::lock_guard lock(mu_);
  return AddPlaceholder(name);
}

Status Catalog::AddPlaceholder(const std::string& name) {
  if (auto st = ValidateName(name); !st.ok()) return st;
  if (infos_.count(name)) {
    return Status::InvalidArgument("collection already exists");
  }
  if (dropping_.count(name)) {
    return Status(StatusCode::kUnavailable, "collection is being dropped");
  }
  // File systems may ignore case. Two collections must not share a directory.
  struct stat mine{};
  if (::stat(CollectionDir(name).c_str(), &mine) == 0) {
    if (!S_ISDIR(mine.st_mode)) {
      return Status::InvalidArgument("reserved collection name");
    }
    const auto taken = [&](const std::string& other) {
      struct stat theirs{};
      return ::stat(CollectionDir(other).c_str(), &theirs) == 0 &&
             theirs.st_ino == mine.st_ino && theirs.st_dev == mine.st_dev;
    };
    for (const auto& [other, _] : infos_) {
      if (EqualIgnoringCase(name, other) && taken(other)) {
        return Status::InvalidArgument(
            "a collection's name differs only in case: " + other);
      }
    }
    for (const std::string& other : dropping_) {
      if (EqualIgnoringCase(name, other)) {
        return Status(StatusCode::kUnavailable, "collection is being dropped");
      }
    }
  }
  if (!EnsureDir(CollectionDir(name))) {
    return Status::IoError("cannot create collection directory");
  }

  // A line needs a metric, so the placeholder has the default one. Until it
  // has vectors or columns, it is not configured.
  CollectionInfo info;
  info.name = name;
  info.dimension = 0;
  info.metric = Metric::kCosine;
  infos_[name] = info;

  if (auto st = PersistCatalog(); !st.ok()) {
    infos_.erase(name);
    return st;
  }
  return Status::Ok();
}

Status Catalog::ConfigureCollection(const CollectionInfo& info) {
  std::lock_guard lock(mu_);
  return Configure(info);
}

Status Catalog::Configure(const CollectionInfo& requested) {
  if (auto st = ValidateName(requested.name); !st.ok()) return st;
  if (auto st =
          CheckLocalReplication(requested.replication.factor,
                                !requested.replication.datacenters.empty());
      !st.ok()) {
    return st;
  }
  CollectionInfo info = requested;
  if (auto st = Check(&info); !st.ok()) return st;

  auto it = infos_.find(info.name);
  if (it == infos_.end()) {
    return Status::NotFound("collection not found");
  }
  if (it->second.configured()) {
    return Status::InvalidArgument("collection already configured");
  }

  const CollectionInfo prev = it->second;

  if (!EnsureDir(CollectionDir(info.name))) {
    return Status::IoError("cannot create collection directory");
  }

  // Persist first so recovery after a crash sees the configured dimension
  // and opens the Db during Catalog::Load().
  infos_[info.name] = info;
  if (auto st = PersistCatalog(); !st.ok()) {
    infos_[info.name] = prev;
    return st;
  }

  auto db = OpenDb(info);
  if (!db.ok()) {
    // Best-effort rollback to the previous lifecycle phase.
    infos_[info.name] = prev;
    (void)PersistCatalog();
    return db.status();
  }

  dbs_[info.name] = std::move(db).value();
  return SetShape(info);
}

Status Catalog::SetShape(const CollectionInfo& info) {
  auto shape = ShapeOf(info);
  if (!shape.ok()) return shape.status();
  shapes_[info.name] =
      std::make_shared<const CollectionShape>(std::move(shape).value());
  return Status::Ok();
}

Status Catalog::CreateCollection(const CollectionInfo& info) {
  // Both steps in one go: requests to create the same collection may race.
  std::lock_guard lock(mu_);
  return CreateLocked(info);
}

Status Catalog::CreatePart(const std::string& head,
                           const CollectionInfo& part) {
  std::lock_guard lock(mu_);
  const auto it = infos_.find(head);
  if (it == infos_.end() || it->second.layout != part.layout ||
      (it->second.epoch != part.epoch && it->second.next_epoch != part.epoch)) {
    return Status::Aborted("the parts of the collection changed");
  }
  return CreateLocked(part);
}

Status Catalog::CreateLocked(const CollectionInfo& info) {
  bool added = false;
  if (infos_.count(info.name) == 0) {
    CollectionInfo checked = info;
    if (auto st = Check(&checked); !st.ok()) return st;
    if (auto st = CheckLocalReplication(info.replication.factor,
                                        !info.replication.datacenters.empty());
        !st.ok()) {
      return st;
    }
    if (auto st = AddPlaceholder(info.name); !st.ok()) return st;
    added = true;
  }
  auto st = Configure(info);
  if (!st.ok() && added) {
    // Leave no unusable placeholder behind.
    infos_.erase(info.name);
    (void)PersistCatalog();
    ::rmdir(CollectionDir(info.name).c_str());  // if still empty
  }
  return st;
}

void CollectionChanges::ApplyTo(CollectionInfo* info) const {
  ResourceLimits& limits = info->resource_limits;
  if (max_vectors) limits.max_vectors = *max_vectors;
  if (memory_budget_bytes) limits.memory_budget_bytes = *memory_budget_bytes;
  if (max_qps) limits.max_qps = *max_qps;
  if (storage_quota_bytes) limits.storage_quota_bytes = *storage_quota_bytes;
  if (isolation) limits.isolation = *isolation;
#if ASTER_ENABLE_HNSW
  if (hnsw_ef_search_default) {
    info->hnsw_ef_search_default = *hnsw_ef_search_default;
    // Also where a vector has a value of its own.
    for (VectorInfo& vector : info->vectors) {
      vector.hnsw_ef_search_default = 0;
    }
  }
#endif
  if (ivf_probes) {
    info->ivf_probes = *ivf_probes;
    for (VectorInfo& vector : info->vectors) vector.ivf_probes = 0;
  }
  if (ttl_seconds) info->ttl_seconds = *ttl_seconds;
  if (virtual_nodes) info->virtual_nodes = *virtual_nodes;
  if (layout) info->layout = std::max(info->layout, *layout);
  if (epoch) info->epoch = *epoch;
  if (next_nodes) info->next_nodes = *next_nodes;
  if (next_epoch) info->next_epoch = *next_epoch;
  if (resize_phase) info->resize_phase = *resize_phase;
  if (datacenters) {
    info->replication.datacenters = *datacenters;
    if (!datacenters->empty()) info->replication.factor = 0;
  }
  if (replication_factor) info->replication.factor = *replication_factor;
  if (write_consistency) info->replication.write = *write_consistency;
  if (read_consistency) info->replication.read = *read_consistency;
}

Result<CollectionInfo> Catalog::UpdateCollection(
    const std::string& name, const CollectionChanges& changes) {
  if (changes.replication_factor || changes.datacenters ||
      changes.write_consistency || changes.read_consistency) {
    return Status::InvalidArgument("replication is fixed on a single server");
  }
  if (changes.ttl_seconds.value_or(0) > kMaxTtlSeconds) {
    return Status::InvalidArgument("ttl_seconds too large");
  }
  std::lock_guard update_lock(update_mu_);
  // A new generation waits for the requests that know the old one.
  std::shared_ptr<Fence> fence;
  std::unique_lock<std::shared_mutex> alone;
  if (changes.layout) {
    {
      std::lock_guard lock(mu_);
      const auto info = infos_.find(name);
      if (info != infos_.end()) fence = FenceOf(info->second);
    }
    if (fence != nullptr) alone = std::unique_lock(fence->mu);
  }
  std::shared_ptr<Db> db;
  CollectionInfo updated;
  {
    std::lock_guard lock(mu_);
    auto got = LookupDb(name);
    if (!got.ok()) return got.status();
    db = got.value();
    CollectionInfo& info = infos_.at(name);
    if (changes.expected_layout && info.layout != *changes.expected_layout) {
      return Status::Aborted("the parts of the collection changed");
    }
    const CollectionInfo previous = info;
    changes.ApplyTo(&info);
    if (auto st = PersistCatalog(); !st.ok()) {
      info = previous;
      return st;
    }
    updated = info;
    FenceOf(info)->filling = info.resize_phase == ResizePhase::kCopying;
    if (fence != nullptr) fence->layout = info.layout;
    if (auto st = SetShape(updated); !st.ok()) return st;
  }
  // Without mu_: this waits for writes in progress.
  if (auto st = db->SetResourceLimits(LimitsOf(updated)); !st.ok()) {
    return st;
  }
  ApplySearchDefaults(updated, *db);
  return updated;
}

Status Catalog::DropCollection(const std::string& name) {
  const std::string dir = CollectionDir(name);
  std::shared_ptr<Db> db;
  {
    std::lock_guard lock(mu_);
    const auto info = infos_.find(name);
    if (info == infos_.end()) {
      return Status::NotFound("collection not found");
    }
    const CollectionInfo removed = info->second;
    // From here on a crash does not undo the drop: opening the catalog
    // finishes it.
    const std::string marker = dir + "/" + kDropped;
    (void)EnsureDir(dir);
    if (auto st = WriteFileAtomic(marker, "", /*sync=*/true); !st.ok()) {
      return st;
    }
    infos_.erase(info);
    if (auto st = PersistCatalog(); !st.ok()) {
      infos_[name] = removed;
      ::remove(marker.c_str());
      return st;
    }
    if (const auto it = dbs_.find(name); it != dbs_.end()) {
      db = std::move(it->second);
      dbs_.erase(it);
    }
    shapes_.erase(name);
    fences_.erase(name);
    dropping_.insert(name);
  }
  // Requests that looked the Db up before still hold it. No new ones can, so
  // wait for them, then close the Db before its files go away.
  while (db.use_count() > 1) {
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
  }
  db.reset();
  RemoveTree(dir);
  std::lock_guard lock(mu_);
  dropping_.erase(name);
  return Status::Ok();
}

std::vector<CollectionInfo> Catalog::ListCollections() const {
  std::lock_guard lock(mu_);
  std::vector<CollectionInfo> out;
  out.reserve(infos_.size());
  for (const auto& [_, info] : infos_) out.push_back(info);
  std::ranges::sort(out, {}, &CollectionInfo::name);
  return out;
}

std::optional<CollectionInfo> Catalog::GetCollection(
    const std::string& name) const {
  std::lock_guard lock(mu_);
  auto it = infos_.find(name);
  if (it == infos_.end()) return std::nullopt;
  return it->second;
}

Result<std::shared_ptr<Db>> Catalog::LookupDb(const std::string& name) const {
  auto it = dbs_.find(name);
  if (it == dbs_.end()) {
    auto info_it = infos_.find(name);
    if (info_it == infos_.end())
      return Status::NotFound("collection not found");
    if (!info_it->second.configured()) {
      return Status(StatusCode::kUnavailable, "collection not configured");
    }
    return Status::NotFound("collection not found");
  }
  return it->second;
}

Result<CollectionInfo> Catalog::Describe(const std::string& name) const {
  auto info = GetCollection(name);
  if (!info) return Status::NotFound("collection not found");
  return *std::move(info);
}

Result<CollectionStats> Catalog::Statistics(
    const std::string& collection) const {
  auto stats = Stats(collection);
  if (!stats) return Status::NotFound("collection not found");
  return *std::move(stats);
}

Status Catalog::Write(const std::string& collection, std::vector<Row> rows,
                      const WriteOptions& options) {
  const auto pass = Enter(collection, options.layout);
  if (!pass.ok()) return pass.status();
  if (!options.raw) return UpsertBatch(collection, std::move(rows));
  const auto db = Open(collection);
  if (!db.ok()) return db.status();
  return db.value()->Merge(std::move(rows));
}

Status Catalog::Remove(const std::string& collection, const RowId& id,
                       Timestamp timestamp, const WriteOptions& options) {
  const auto pass = Enter(collection, options.layout);
  if (!pass.ok()) return pass.status();
  return Delete(collection, id, timestamp);
}

Result<std::optional<Row>> Catalog::Read(const std::string& collection,
                                         const RowId& id,
                                         std::optional<Consistency>,
                                         uint32_t layout) const {
  const auto pass = Enter(collection, layout);
  if (!pass.ok()) return pass.status();
  return Get(collection, id);
}

Result<std::vector<SearchHit>> Catalog::Find(const std::string& collection,
                                             const SearchRequest& request,
                                             std::optional<Consistency>) const {
  const auto pass = Enter(collection, request.layout);
  if (!pass.ok()) return pass.status();
  return Search(collection, request);
}

Status Catalog::Export(const std::string& collection, uint32_t piece,
                       uint32_t pieces, uint32_t layout,
                       const RowSink& sink) const {
  if (piece >= pieces) return Status::InvalidArgument("no such piece");
  auto entered = Enter(collection, layout);
  if (!entered.ok()) return entered.status();
  Pass pass = std::move(entered).value();
  const auto current = [&] {
    return layout == 0 || pass.fence->layout == layout;
  };
  if (!current()) {
    return Status::Aborted("the collection is not at this generation");
  }
  std::shared_ptr<Db> db;
  {
    std::lock_guard lock(mu_);
    auto got = LookupDb(collection);
    if (!got.ok()) return got.status();
    db = got.value();
  }
  std::vector<RowId> ids;
  db->ForEachRow([&](std::string_view id, const RowStamp&, bool) {
    if (Hash64(id) % pieces == piece) ids.emplace_back(id);
  });
  constexpr size_t kBatchBytes = size_t{4} << 20;
  std::vector<Row> rows;
  size_t bytes = 0;
  for (const RowId& id : ids) {
    Row row = db->GetRaw(id);
    if (row.id.empty()) continue;  // forgotten meanwhile
    bytes += row.vector.size() * sizeof(float) + row.metadata.size() +
             row.fields.size() + row.id.size() + 64;
    rows.push_back(std::move(row));
    if (bytes < kBatchBytes) continue;
    // Cleanup's sink writes to this same collection.
    if (layout != 0) pass.lock.unlock();
    if (auto st = sink(std::move(rows)); !st.ok()) return st;
    if (layout != 0) pass.lock.lock();
    if (!current()) {
      return Status::Aborted("the collection is not at this generation");
    }
    rows.clear();
    bytes = 0;
  }
  if (layout != 0) pass.lock.unlock();
  return rows.empty() ? Status::Ok() : sink(std::move(rows));
}

Status Catalog::FlushAll(size_t* flushed) {
  for (const CollectionInfo& info : ListCollections()) {
    if (!info.configured()) continue;  // created but not configured: no data
    const Status st = Flush(info.name);
    if (st.code() == StatusCode::kNotFound) continue;  // dropped meanwhile
    if (!st.ok()) return st;
    ++*flushed;
  }
  return Status::Ok();
}

Result<std::shared_ptr<Db>> Catalog::Open(const std::string& collection) const {
  std::lock_guard lock(mu_);
  return LookupDb(collection);
}

Status Catalog::Upsert(const std::string& collection, Row row) {
  std::shared_ptr<Db> db;
  {
    std::lock_guard lock(mu_);
    auto got = LookupDb(collection);
    if (!got.ok()) return got.status();
    db = got.value();
  }
  auto st = db->Upsert(std::move(row));
  if (st.ok()) {
    std::lock_guard lock(mu_);
    ++usage_.upserts;
  }
  return st;
}

Status Catalog::UpsertBatch(const std::string& collection,
                            std::vector<Row> rows) {
  std::shared_ptr<Db> db;
  {
    std::lock_guard lock(mu_);
    auto got = LookupDb(collection);
    if (!got.ok()) return got.status();
    db = got.value();
  }
  const size_t n = rows.size();
  auto st = db->UpsertBatch(std::move(rows));
  if (st.ok()) {
    std::lock_guard lock(mu_);
    usage_.upserts += n;
  }
  return st;
}

Status Catalog::Delete(const std::string& collection, const RowId& id,
                       Timestamp timestamp) {
  std::shared_ptr<Db> db;
  {
    std::lock_guard lock(mu_);
    auto got = LookupDb(collection);
    if (!got.ok()) return got.status();
    db = got.value();
  }
  auto st = db->Delete(id, timestamp);
  if (st.ok()) {
    std::lock_guard lock(mu_);
    ++usage_.deletes;
  }
  return st;
}

Result<std::optional<Row>> Catalog::Get(const std::string& collection,
                                        const RowId& id) const {
  std::shared_ptr<Db> db;
  {
    std::lock_guard lock(mu_);
    auto got = LookupDb(collection);
    if (!got.ok()) return got.status();
    db = got.value();
    ++usage_.gets;
  }
  return db->Get(id);
}

Result<std::vector<SearchHit>> Catalog::Search(
    const std::string& collection, const SearchRequest& request) const {
  std::shared_ptr<Db> db;
  {
    std::lock_guard lock(mu_);
    auto got = LookupDb(collection);
    if (!got.ok()) return got.status();
    db = got.value();
    ++usage_.searches;
  }
  return db->TrySearch(request);
}

Result<std::shared_ptr<const CollectionShape>> Catalog::Shape(
    const std::string& collection) const {
  std::lock_guard lock(mu_);
  if (const auto it = shapes_.find(collection); it != shapes_.end()) {
    return it->second;
  }
  const auto missing = LookupDb(collection);
  return missing.ok() ? Status::NotFound("collection not found")
                      : missing.status();
}

Status Catalog::Flush(const std::string& collection, CatalogFlushStats* stats) {
  std::shared_ptr<Db> db;
  {
    std::lock_guard lock(mu_);
    auto got = LookupDb(collection);
    if (!got.ok()) return got.status();
    db = got.value();
  }
  const auto t0 = std::chrono::steady_clock::now();
  auto st = db->Flush();
  const auto t1 = std::chrono::steady_clock::now();
  if (!st.ok()) return st;
#if ASTER_ENABLE_HNSW
  st = db->BuildPendingIndexes();
#endif
  const auto t2 = std::chrono::steady_clock::now();
  if (stats != nullptr) {
    stats->memtable_flush_seconds =
        std::chrono::duration<double>(t1 - t0).count();
    stats->index_build_seconds = std::chrono::duration<double>(t2 - t1).count();
  }
  return st;
}

Status Catalog::Compact(const std::string& collection) {
  std::shared_ptr<Db> db;
  {
    std::lock_guard lock(mu_);
    auto got = LookupDb(collection);
    if (!got.ok()) return got.status();
    db = got.value();
  }
  return db->Compact();
}

UsageStats Catalog::Usage() const {
  std::lock_guard lock(mu_);
  UsageStats u = usage_;
  std::unordered_set<std::string_view> names;
  for (const auto& [name, _] : infos_) {
    names.insert(std::string_view(name).substr(0, name.find('~')));
  }
  u.collections = names.size();
  size_t vectors = 0;
  size_t segments = 0;
  size_t mem_rows = 0;
  size_t backlog = 0;
  for (const auto& [_, db] : dbs_) {
    vectors += db->approximate_row_count();
    segments += db->segment_count();
    mem_rows += db->memtable_rows();
    const size_t seg = db->segment_count();
    if (seg > options_.compaction_tier_threshold) {
      backlog += seg - options_.compaction_tier_threshold;
    }
  }
  u.vectors_estimate = vectors;
  u.segments = segments;
  u.memtable_rows = mem_rows;
  u.compaction_backlog = backlog;
  return u;
}

std::optional<CollectionStats> Catalog::Stats(
    const std::string& collection) const {
  std::shared_ptr<Db> db;
  CollectionInfo info;
  {
    std::lock_guard lock(mu_);
    auto info_it = infos_.find(collection);
    auto db_it = dbs_.find(collection);
    if (info_it == infos_.end() || db_it == dbs_.end()) return std::nullopt;
    info = info_it->second;
    db = db_it->second;
  }
  CollectionStats s;
  s.dimension = info.dimension;
  s.metric = info.metric;
  s.vectors = info.vectors;
  s.vectors_estimate = db->approximate_row_count();
  s.segments = db->segment_count();
  s.memtable_rows = db->memtable_rows();
  s.write_memory_bytes = db->approximate_write_memory_bytes();
  s.idle_merge_pending = db->idle_merge_pending();
  s.column_bytes = db->column_bytes();
  if (s.segments > options_.compaction_tier_threshold) {
    s.compaction_backlog = s.segments - options_.compaction_tier_threshold;
  }
  return s;
}

}  // namespace aster
