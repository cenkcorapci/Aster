// Everything here is a pure function of its arguments.

#include "aster/server/http_message.h"

#include <cctype>

#include "aster/server/json.h"

namespace aster::api {

HttpResponse JsonStatus(int code, const std::string& msg) {
  HttpResponse r;
  r.status = code;
  r.body = std::string("{\"error\":\"") + json::Escape(msg) + "\"}";
  return r;
}

HttpResponse FromStatus(const Status& st) {
  int code = 500;
  switch (st.code()) {
    case StatusCode::kOk:
      code = 200;
      break;
    case StatusCode::kNotFound:
      code = 404;
      break;
    case StatusCode::kInvalidArgument:
      code = 400;
      break;
    case StatusCode::kIoError:
      code = 500;
      break;
    case StatusCode::kCorruption:
      code = 500;
      break;
    case StatusCode::kResourceExhausted:
      code = 429;
      break;
    case StatusCode::kUnavailable:
      code = 503;
      break;
    case StatusCode::kCancelled:
      code = 499;
      break;
    case StatusCode::kAborted:
      code = 409;
      break;
    default:
      code = 500;
      break;
  }
  return JsonStatus(code, st.message().empty() ? "error" : st.message());
}

std::string QueryParam(const std::string& query, const char* key) {
  const std::string prefix = std::string(key) + "=";
  size_t i = 0;
  while (i < query.size()) {
    size_t amp = query.find('&', i);
    if (amp == std::string::npos) amp = query.size();
    const std::string part = query.substr(i, amp - i);
    if (part.rfind(prefix, 0) == 0) return part.substr(prefix.size());
    i = amp + 1;
  }
  return {};
}

std::string PercentDecode(const std::string& in) {
  auto hexval = [](char c) -> int {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
  };
  std::string out;
  out.reserve(in.size());
  for (size_t i = 0; i < in.size(); ++i) {
    if (in[i] == '%' && i + 2 < in.size() && hexval(in[i + 1]) >= 0 &&
        hexval(in[i + 2]) >= 0) {
      out += static_cast<char>(hexval(in[i + 1]) * 16 + hexval(in[i + 2]));
      i += 2;
    } else {
      out += in[i];
    }
  }
  return out;
}

std::vector<std::string> SplitPath(const std::string& path) {
  std::vector<std::string> parts;
  size_t i = 0;
  while (i < path.size()) {
    while (i < path.size() && path[i] == '/') ++i;
    if (i >= path.size()) break;
    size_t j = i;
    while (j < path.size() && path[j] != '/') ++j;
    parts.push_back(PercentDecode(path.substr(i, j - i)));
    i = j;
  }
  return parts;
}

std::string Lower(std::string_view s) {
  std::string out(s);
  for (char& c : out) {
    c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
  }
  return out;
}

}  // namespace aster::api
