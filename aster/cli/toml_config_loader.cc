// A parser for the subset of TOML that the configuration needs: tables,
// strings, whole numbers and arrays of strings. It goes line by line and
// refuses keys that it does not know, so that a typing error does not go
// unnoticed.

#include "aster/cli/toml_config_loader.h"

#include <cctype>
#include <cerrno>
#include <charconv>
#include <fstream>
#include <set>
#include <sstream>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <vector>

#include "aster/core/status.h"

namespace aster {
namespace cli {

namespace {

std::string Trim(std::string_view s) {
  size_t b = 0;
  while (b < s.size() && std::isspace(static_cast<unsigned char>(s[b]))) b++;
  size_t e = s.size();
  while (e > b && std::isspace(static_cast<unsigned char>(s[e - 1]))) e--;
  return std::string(s.substr(b, e - b));
}

std::string FormatError(const std::string& source_name, int line,
                        const std::string& message) {
  std::ostringstream os;
  os << source_name << ":" << line << ": " << message;
  return os.str();
}

bool IsBareToken(std::string_view s) {
  if (s.empty()) return false;
  auto is_ident = [](unsigned char c) -> bool {
    return std::isalnum(c) || c == '_' || c == '-';
  };
  unsigned char first = static_cast<unsigned char>(s.front());
  if (!(std::isalpha(first) || first == '_')) return false;
  for (unsigned char c : s.substr(1)) {
    if (!is_ident(c)) return false;
  }
  return true;
}

struct ParsedString {
  bool ok = false;
  std::string value;
  std::string error;
};

ParsedString ParseStringLiteral(std::string_view raw) {
  if (raw.size() < 2 || raw.front() != '"' || raw.back() != '"') {
    return ParsedString{false, {}, "expected a double-quoted string literal"};
  }
  // Minimal TOML string handling: escapes for \" \\ \n \t \r.
  std::string out;
  out.reserve(raw.size());
  for (size_t i = 1; i + 1 < raw.size(); ++i) {
    char c = raw[i];
    if (c == '"') return ParsedString{false, {}, "text after a string"};
    if (c != '\\') {
      out.push_back(c);
      continue;
    }
    if (i + 1 >= raw.size() - 1) {
      return ParsedString{false, {}, "unterminated escape sequence"};
    }
    char esc = raw[++i];
    switch (esc) {
      case '"':
        out.push_back('"');
        break;
      case '\\':
        out.push_back('\\');
        break;
      case 'n':
        out.push_back('\n');
        break;
      case 't':
        out.push_back('\t');
        break;
      case 'r':
        out.push_back('\r');
        break;
      default:
        return ParsedString{
            false, {}, std::string("unsupported escape: \\") + esc};
    }
  }
  return ParsedString{true, std::move(out), {}};
}

// Calls `visit` with every character outside of strings.
template <typename Visit>
void OutsideStrings(std::string_view text, const Visit& visit) {
  bool in_string = false;
  for (size_t i = 0; i < text.size(); ++i) {
    if (in_string && text[i] == '\\') {
      ++i;
    } else if (text[i] == '"') {
      in_string = !in_string;
    } else if (!in_string) {
      visit(i, text[i]);
    }
  }
}

// Whether the value of `key = [ ...` lacks the closing bracket.
bool IsOpenArray(std::string_view line) {
  size_t equals = std::string_view::npos;
  bool open = false;
  OutsideStrings(line, [&](size_t i, char c) {
    if (c == '=' && equals == std::string_view::npos) equals = i;
    if (equals == std::string_view::npos) return;
    if (c == '[') open = true;
    if (c == ']') open = false;
  });
  return open;
}

// An array of strings.
Result<std::vector<std::string>> ParseStringArray(std::string_view text) {
  const Status bad = Status::InvalidArgument(
      "expected an array of strings, like [\"a\", \"b\"]");
  if (text.size() < 2 || text.front() != '[' || text.back() != ']') return bad;
  text = text.substr(1, text.size() - 2);
  std::vector<std::string_view> parts;
  size_t begin = 0;
  OutsideStrings(text, [&](size_t i, char c) {
    if (c != ',') return;
    parts.push_back(text.substr(begin, i - begin));
    begin = i + 1;
  });
  // The last comma may be followed by nothing.
  if (!Trim(text.substr(begin)).empty()) parts.push_back(text.substr(begin));
  std::vector<std::string> out;
  for (const std::string_view part : parts) {
    ParsedString parsed = ParseStringLiteral(Trim(part));
    if (!parsed.ok) return bad;
    out.push_back(std::move(parsed.value));
  }
  return out;
}

Result<TomlConfig> ParseToml(std::string_view source_name,
                             std::string_view toml_text) {
  std::string cur_section;

  TomlConfig out;

  auto set_err = [&](int line, const std::string& msg) -> Result<TomlConfig> {
    return Result<TomlConfig>(Status::InvalidArgument(
        FormatError(std::string(source_name), line, msg)));
  };

  // Track duplicates for clearer errors.
  bool host_set = false;
  bool port_set = false;
  bool data_dir_set = false;
  bool wal_sync_set = false;
  bool memtable_flush_bytes_set = false;
  bool compaction_tier_threshold_set = false;
  bool max_segments_before_compact_set = false;
  bool idle_compaction_ms_set = false;
  std::set<std::string> cluster_keys;

  std::istringstream iss{std::string(toml_text)};
  std::string line;
  std::string array;  // begun on an earlier line
  int line_no = 0;
  while (std::getline(iss, line)) {
    line_no++;
    // Strip comments (TOML: # starts a comment unless inside a string).
    bool in_string = false;
    bool escaped = false;
    std::string no_comment;
    no_comment.reserve(line.size());
    for (size_t i = 0; i < line.size(); ++i) {
      char c = line[i];
      if (in_string) {
        if (escaped) {
          escaped = false;
          no_comment.push_back(c);
          continue;
        }
        if (c == '\\') {
          escaped = true;
          no_comment.push_back(c);
          continue;
        }
        if (c == '"') in_string = false;
        no_comment.push_back(c);
        continue;
      }
      if (c == '"') {
        in_string = true;
        no_comment.push_back(c);
        continue;
      }
      if (c == '#') break;
      no_comment.push_back(c);
    }

    // An array may go on over several lines. They are joined until the
    // bracket is closed; errors then have the number of the last line.
    if (!array.empty()) {
      no_comment = array + ' ' + no_comment;
      array.clear();
    }
    auto trimmed = Trim(no_comment);
    if (trimmed.empty()) continue;
    if (trimmed.front() != '[' && IsOpenArray(trimmed)) {
      array = trimmed;
      continue;
    }

    if (trimmed.front() == '[') {
      // Expect: [server], [catalog] or [cluster]
      if (trimmed.back() != ']') {
        return set_err(line_no, "unterminated table header");
      }
      cur_section = Trim(trimmed.substr(1, trimmed.size() - 2));
      if (cur_section != "server" && cur_section != "catalog" &&
          cur_section != "cluster") {
        return set_err(line_no,
                       "unknown table '" + cur_section +
                           "' (expected [server], [catalog] or [cluster])");
      }
      continue;
    }

    auto eq = trimmed.find('=');
    if (eq == std::string::npos) {
      return set_err(line_no, "expected key = value");
    }

    if (cur_section.empty()) {
      return set_err(line_no, "key/value pair must be inside a table header");
    }

    std::string key = Trim(std::string_view(trimmed).substr(0, eq));
    std::string val = Trim(std::string_view(trimmed).substr(eq + 1));
    if (key.empty()) return set_err(line_no, "missing key before '='");

    auto parse_uint = [&](const std::string& v,
                          const char* what) -> Result<uint64_t> {
      uint64_t parsed = 0;
      const char* begin = v.data();
      const char* end = v.data() + v.size();
      auto [ptr, ec] = std::from_chars(begin, end, parsed, 10);
      if (ec != std::errc{} || ptr != end) {
        return Result<uint64_t>(Status::InvalidArgument(
            std::string("expected integer for ") + what));
      }
      return Result<uint64_t>(parsed);
    };

    auto parse_sync_policy = [&](const std::string& v) -> Result<SyncPolicy> {
      std::string token = v;
      if (!token.empty() && token.front() == '"') {
        auto ps = ParseStringLiteral(token);
        if (!ps.ok) {
          return Result<SyncPolicy>(Status::InvalidArgument(ps.error));
        }
        token = ps.value;
      }
      if (token == "always") return Result<SyncPolicy>(SyncPolicy::kAlways);
      if (token == "every_ms") return Result<SyncPolicy>(SyncPolicy::kEveryMs);
      if (token == "never") return Result<SyncPolicy>(SyncPolicy::kNever);
      return Result<SyncPolicy>(Status::InvalidArgument(
          "wal_sync must be one of: \"always\", \"every_ms\", \"never\""));
    };

    if (cur_section == "server") {
      if (key == "host") {
        if (host_set) return set_err(line_no, "duplicate key: server.host");
        auto ps = ParseStringLiteral(val);
        if (!ps.ok) {
          return set_err(line_no, "server.host: " + ps.error);
        }
        if (ps.value.empty()) {
          return set_err(line_no, "server.host must be non-empty");
        }
        out.server.host = std::move(ps.value);
        host_set = true;
        continue;
      }
      if (key == "port") {
        if (port_set) return set_err(line_no, "duplicate key: server.port");
        auto r = parse_uint(val, "server.port");
        if (!r.ok()) {
          return set_err(line_no, "server.port: expected integer 0..65535");
        }
        uint64_t p = r.value();
        if (p > 65535) {
          return set_err(line_no, "server.port must be in range 0..65535");
        }
        out.server.port = static_cast<uint16_t>(p);
        port_set = true;
        continue;
      }
      return set_err(line_no, "unknown key '" + key + "' in section [server]");
    }

    if (cur_section == "catalog") {
      if (key == "data_dir") {
        if (data_dir_set)
          return set_err(line_no, "duplicate key: catalog.data_dir");
        auto ps = ParseStringLiteral(val);
        if (!ps.ok) return set_err(line_no, "catalog.data_dir: " + ps.error);
        if (ps.value.empty()) {
          return set_err(line_no, "catalog.data_dir must be non-empty");
        }
        out.catalog.data_dir = std::move(ps.value);
        data_dir_set = true;
        continue;
      }
      if (key == "wal_sync") {
        if (wal_sync_set)
          return set_err(line_no, "duplicate key: catalog.wal_sync");
        // TOML wants quotes around strings. Here a bare word is
        // accepted too.
        if (!val.empty() && val.front() != '"') {
          if (!IsBareToken(val)) {
            return set_err(line_no,
                           "catalog.wal_sync: expected string or bare token");
          }
        }
        auto r = parse_sync_policy(val);
        if (!r.ok())
          return set_err(line_no, "catalog.wal_sync: " + r.status().message());
        out.catalog.wal_sync = r.value();
        wal_sync_set = true;
        continue;
      }
      if (key == "memtable_flush_bytes") {
        if (memtable_flush_bytes_set)
          return set_err(line_no,
                         "duplicate key: catalog.memtable_flush_bytes");
        auto r = parse_uint(val, "memtable_flush_bytes");
        if (!r.ok())
          return set_err(line_no,
                         "catalog.memtable_flush_bytes: expected integer > 0");
        uint64_t v = r.value();
        if (v == 0) {
          return set_err(line_no, "catalog.memtable_flush_bytes must be > 0");
        }
        out.catalog.memtable_flush_bytes = static_cast<size_t>(v);
        memtable_flush_bytes_set = true;
        continue;
      }
      if (key == "compaction_tier_threshold") {
        if (compaction_tier_threshold_set)
          return set_err(line_no,
                         "duplicate key: catalog.compaction_tier_threshold");
        auto r = parse_uint(val, "compaction_tier_threshold");
        if (!r.ok())
          return set_err(
              line_no,
              "catalog.compaction_tier_threshold: expected integer > 0");
        uint64_t v = r.value();
        if (v == 0) {
          return set_err(line_no,
                         "catalog.compaction_tier_threshold must be > 0");
        }
        out.catalog.compaction_tier_threshold = static_cast<size_t>(v);
        compaction_tier_threshold_set = true;
        continue;
      }
      if (key == "max_segments_before_compact") {
        if (max_segments_before_compact_set)
          return set_err(line_no,
                         "duplicate key: catalog.max_segments_before_compact");
        auto r = parse_uint(val, "max_segments_before_compact");
        if (!r.ok())
          return set_err(
              line_no,
              "catalog.max_segments_before_compact: expected integer > 0");
        uint64_t v = r.value();
        if (v == 0) {
          return set_err(line_no,
                         "catalog.max_segments_before_compact must be > 0");
        }
        out.catalog.max_segments_before_compact = static_cast<size_t>(v);
        max_segments_before_compact_set = true;
        continue;
      }
      if (key == "idle_compaction_ms") {
        if (idle_compaction_ms_set)
          return set_err(line_no, "duplicate key: catalog.idle_compaction_ms");
        auto r = parse_uint(val, "idle_compaction_ms");
        if (!r.ok())
          return set_err(line_no,
                         "catalog.idle_compaction_ms: expected integer >= 0");
        out.catalog.idle_compaction_ms = r.value();
        idle_compaction_ms_set = true;
        continue;
      }
      return set_err(line_no, "unknown key '" + key + "' in section [catalog]");
    }

    if (cur_section == "cluster") {
      if (!cluster_keys.insert(key).second) {
        return set_err(line_no, "duplicate key: cluster." + key);
      }
      const auto text = [&](std::optional<std::string>* to) -> Status {
        auto parsed = ParseStringLiteral(val);
        if (!parsed.ok) return Status::InvalidArgument(parsed.error);
        if (parsed.value.empty()) return Status::InvalidArgument("empty");
        *to = std::move(parsed.value);
        return Status::Ok();
      };
      const auto list =
          [&](std::optional<std::vector<std::string>>* to) -> Status {
        auto parsed = ParseStringArray(val);
        if (!parsed.ok()) return parsed.status();
        *to = std::move(parsed).value();
        return Status::Ok();
      };
      const auto level = [&](std::optional<Consistency>* to) -> Status {
        std::optional<std::string> name;
        if (auto st = text(&name); !st.ok()) return st;
        const auto parsed = Catalog::ConsistencyFromString(*name);
        if (!parsed.ok()) return parsed.status();
        *to = parsed.value();
        return Status::Ok();
      };
      const auto number = [&](uint64_t max, auto* to) -> Status {
        const auto parsed = parse_uint(val, key.c_str());
        if (!parsed.ok() || parsed.value() < 1 || parsed.value() > max) {
          return Status::InvalidArgument("expected integer 1.." +
                                         std::to_string(max));
        }
        *to = static_cast<
            typename std::remove_pointer_t<decltype(to)>::value_type>(
            parsed.value());
        return Status::Ok();
      };
      TomlClusterConfig& cluster = out.cluster;
      Status st;
      if (key == "node_id") {
        st = text(&cluster.node_id);
      } else if (key == "address") {
        st = text(&cluster.address);
      } else if (key == "seeds") {
        st = list(&cluster.seeds);
      } else if (key == "datacenter") {
        st = text(&cluster.datacenter);
      } else if (key == "rack") {
        st = text(&cluster.rack);
      } else if (key == "voters") {
        st = number(9, &cluster.voters);
      } else if (key == "host") {
        st = text(&cluster.host);
      } else if (key == "key") {
        st = text(&cluster.key);
      } else if (key == "replication_factor") {
        st = number(64, &cluster.replication_factor);
      } else if (key == "write_consistency") {
        st = level(&cluster.write_consistency);
      } else if (key == "read_consistency") {
        st = level(&cluster.read_consistency);
      } else if (key == "request_timeout_ms") {
        st = number(60'000, &cluster.request_timeout_ms);
      } else if (key == "repair_interval_seconds") {
        st = number(31'536'000, &cluster.repair_interval_seconds);
      } else {
        return set_err(line_no,
                       "unknown key '" + key + "' in section [cluster]");
      }
      if (!st.ok()) {
        return set_err(line_no, "cluster." + key + ": " + st.message());
      }
      continue;
    }

    return set_err(line_no, "unknown parser error");
  }

  if (!array.empty()) return set_err(line_no, "unterminated array");
  return Result<TomlConfig>(std::move(out));
}

}  // namespace

Result<TomlConfig> LoadTomlConfigText(std::string_view source_name,
                                      std::string_view toml_text) {
  return ParseToml(source_name, toml_text);
}

Result<TomlConfig> LoadTomlConfigFile(const std::string& path) {
  std::ifstream in(path);
  if (!in.is_open()) {
    return Result<TomlConfig>(
        Status::IoError("failed to open config: " + path));
  }
  std::stringstream buffer;
  buffer << in.rdbuf();
  auto res = LoadTomlConfigText(path, buffer.str());
  if (!res.ok()) return res;
  return res;
}

}  // namespace cli
}  // namespace aster
