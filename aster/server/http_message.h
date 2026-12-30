#pragma once

// HTTP requests and answers as the API sees them, free of sockets, and small
// helpers to take URLs apart and to report errors.

#include <string>
#include <string_view>
#include <vector>

#include "aster/core/status.h"

namespace aster {

struct HttpRequest {
  std::string method;
  std::string path;   // up to the '?', still encoded
  std::string query;  // behind the '?', still encoded
  std::string body;
  std::string api_key;          // X-API-Key, or Authorization: Bearer
  std::string client = {};      // X-Aster-Client
  std::string request_id = {};  // X-Request-Id
};

struct HttpResponse {
  int status = 200;
  std::string content_type = "application/json";
  std::string body;
};

namespace api {

// {"error": message} with this HTTP status.
HttpResponse JsonStatus(int code, const std::string& message);
// The same for a failed operation: this is where codes of the engine become
// those of HTTP. 499 is for a search that somebody stopped, 429 for a limit
// that was reached.
HttpResponse FromStatus(const Status& status);

// Value of `key` in a query string, still encoded. Empty when missing.
std::string QueryParam(const std::string& query, const char* key);
// Decodes %XX escapes (invalid escapes are kept verbatim). '+' is left as it
// is, also in query strings: a space has to be sent as %20.
std::string PercentDecode(const std::string& in);
// Decoded segments of a path: "/v1//a%20b" has "v1" and "a b".
std::vector<std::string> SplitPath(const std::string& path);
std::string Lower(std::string_view s);

}  // namespace api
}  // namespace aster
