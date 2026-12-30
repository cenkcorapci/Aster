// ResolveLike(): turns "more like this row" into a search by vectors.

#include "aster/server/collection_store.h"

#include <utility>

namespace aster {

Status ResolveLike(const CollectionShape& shape, std::vector<float> vector,
                   SearchRequest* request) {
  const VectorSchema& schema = shape.vectors;
  if (!request->vector.empty()) {
    return Status::InvalidArgument("search by vector or like, not both");
  }
  if (schema.none()) {
    return Status::InvalidArgument("this collection has no vectors");
  }
  if (!schema.named()) {
    if (!request->fields.empty()) {
      return Status::InvalidArgument(
          "vectors of this collection have no names");
    }
    request->vector = std::move(vector);
  } else {
    // Fields that the request chose keep their weights; those that the row
    // has no vector for are left out. Without a choice, all of the row's
    // are searched.
    const std::vector<FieldQuery> chosen = std::move(request->fields);
    request->fields.clear();
    NamedVectors vectors = schema.Split(vector);
    if (chosen.empty()) {
      for (auto& [name, part] : vectors) {
        request->fields.push_back({name, std::move(part), request->weight});
      }
    }
    for (const FieldQuery& field : chosen) {
      if (schema.IndexOf(field.field) == VectorSchema::kNone) {
        return Status::InvalidArgument("unknown vector field: " + field.field);
      }
      if (const auto it = vectors.find(field.field); it != vectors.end()) {
        request->fields.push_back({field.field, it->second, field.weight});
      }
    }
    if (request->fields.empty()) {
      return Status::InvalidArgument("the document has none of these vectors");
    }
  }
  request->exclude = std::move(request->like);
  request->like.clear();
  return Status::Ok();
}

}  // namespace aster
