#pragma once

// Which vectors the rows of a collection have, and how several named ones are
// joined into the single vector that the storage layers handle. Used by Db and
// by the server to check requests. See docs/indexing.md §4.4 and
// docs/vector-encoding.md.

#include <map>
#include <string>
#include <string_view>
#include <vector>

#include "aster/core/status.h"
#include "aster/core/types.h"
#include "aster/index/vector_field.h"
#include "aster/vector/vector_encoding.h"

namespace aster {

// A row's vectors by field name.
using NamedVectors = std::map<std::string, std::vector<float>>;

// The vectors rows have: a single one without a name, or named ones, of which
// each row has at least one. The engine stores named vectors joined into
// Row::vector, in field order, with NaN for those a row does not have.
class VectorSchema {
 public:
  VectorSchema() = default;
  // `unnamed` counts when `named` is empty. Its dimension may be 0: unknown.
  // `optional`: rows may come without any vector, as they have columns. If the
  // dimension is 0 as well, none of them has one.
  static Result<VectorSchema> Make(VectorField unnamed,
                                   std::vector<VectorField> named,
                                   bool optional = false);

  bool named() const { return named_; }
  // Rows have no vectors at all, only columns.
  bool none() const { return none_; }
  const std::vector<VectorField>& fields() const { return fields_; }
  const std::vector<Metric>& metrics() const { return metrics_; }
  // Position in fields(), or kNone.
  static constexpr size_t kNone = static_cast<size_t>(-1);
  size_t IndexOf(std::string_view name) const;
  // How rows are packed. `dimension` matters when that of the schema is 0.
  VectorLayout LayoutFor(uint32_t dimension) const;
  // The vector of a field within a joined one; empty if the row has none. A
  // view into `joined`. Without named vectors, `joined` itself.
  VectorView PartOf(VectorView joined, size_t field) const;

  // Between named vectors and the joined form. Join() checks every vector
  // with CheckField() and fails on unknown names; Split() leaves out what
  // the row does not have, and is empty for a schema without names.
  Status Join(const NamedVectors& vectors, std::vector<float>* joined) const;
  NamedVectors Split(VectorView joined) const;
  // Whether a live row can be stored.
  Status Check(VectorView joined) const;
  // Whether `vector` can be stored in, or compared to, a field.
  Status CheckField(size_t field, VectorView vector) const;

 private:
  bool named_ = false;
  bool none_ = false;
  bool optional_ = false;
  std::vector<VectorField> fields_;
  std::vector<Metric> metrics_;
  VectorLayout layout_;
};

}  // namespace aster
