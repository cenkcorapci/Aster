#pragma once

// Between the JSON of the HTTP API and the types of the engine: reads
// documents, settings and searches, checks them, and writes what is found. The
// routes are in http_api.cc; docs/tutorials/http-api.md describes the format.

#include <cstddef>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "aster/core/status.h"
#include "aster/core/types.h"
#include "aster/query/refine.h"
#include "aster/server/catalog.h"
#include "aster/server/http_message.h"
#include "aster/server/json.h"

namespace aster::api {

// 1 to 512 bytes, without slashes, backslashes and NUL, and not "." or "..".
bool ValidDocId(const std::string& id);

// Finds out what a collection's documents look like, once, when the first
// document asks. `collection` must outlive it.
class ShapeOf {
 public:
  ShapeOf(const CollectionStore* catalog, const std::string& collection)
      : catalog_(catalog), collection_(collection) {}
  Status Get(const CollectionShape** out) {
    if (shape_ == nullptr) {
      auto shape = catalog_->Shape(collection_);
      if (!shape.ok()) return shape.status();
      shape_ = std::move(shape).value();
    }
    *out = shape_.get();
    return Status::Ok();
  }

 private:
  const CollectionStore* catalog_;
  const std::string& collection_;
  std::shared_ptr<const CollectionShape> shape_;
};

// Reads everything but the id of a document. `now`: its timestamp if it has
// none.
Status ParseDocument(const json::Object& doc, Timestamp now, ShapeOf& shape,
                     Row* row);
std::string DescribeDocument(const Row& row, const CollectionShape& shape);

// Reads the body that creates a collection. Returns the answer for an invalid
// one. The name is left alone.
std::optional<HttpResponse> ParseNewCollection(const json::Object& body,
                                               CollectionInfo* info);
// Reads the body that changes one, which may only have what can be changed.
std::optional<HttpResponse> ParseUpdate(const json::Object& body,
                                        CollectionChanges* changes);
// The configuration in effect, with the names that PUT and PATCH take.
std::string DescribeCollection(const CollectionInfo& info);

// Reads what to search for and how. InvalidArgument when it makes no sense.
Status ParseSearch(const json::Object& body, SearchRequest* out);
// Reads "columns" of a search: names, or "*" for all of them. Positions in the
// schema, ascending.
Status ParseReturned(const json::Object& body, const ColumnSchema& schema,
                     std::vector<size_t>* out);
// Appends the answer to a search. `shape` may be null when no columns were
// `returned` and nothing was refined.
void AppendHits(const RefinedHits& found, const Refinement& refinement,
                const CollectionShape* shape,
                const std::vector<size_t>& returned, std::string* out);

}  // namespace aster::api
