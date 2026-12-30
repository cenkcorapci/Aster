// Building a schema checks everything about its fields, so that the other
// methods can rely on them.

#include "aster/db/vector_schema.h"

#include <algorithm>
#include <cmath>
#include <limits>
#include <utility>

namespace aster {
namespace {

// What an SSTable header can hold (kMaxDimension there).
constexpr uint64_t kMaxJoinedDimension = 16384;

// Bit metrics imply kBits, which no other metric can use. Sets it where the
// caller left the default.
Status SetEncoding(VectorField* field) {
  if (IsBitMetric(field->metric)) {
    if (field->encoding != VectorEncoding::kFloat32 &&
        field->encoding != VectorEncoding::kBits) {
      return Status::InvalidArgument(
          "hamming and jaccard vectors are always stored as bits");
    }
    field->encoding = VectorEncoding::kBits;
  } else if (field->encoding == VectorEncoding::kBits) {
    return Status::InvalidArgument(
        "vectors stored as bits need the hamming or jaccard metric");
  }
  return Status::Ok();
}

}  // namespace

Result<VectorSchema> VectorSchema::Make(VectorField unnamed,
                                        std::vector<VectorField> named,
                                        bool optional) {
  VectorSchema out;
  out.optional_ = optional;
  out.none_ = optional && named.empty() && unnamed.dimension == 0;
  // There is still one field, so that code for a single unnamed vector
  // works. It must not ask for an index or codes.
  if (out.none_) {
    unnamed.index = IndexKind::kFlat;
    unnamed.encoding = VectorEncoding::kFloat32;
  }
  out.named_ = !named.empty();
  if (out.named_) {
    out.fields_ = std::move(named);
  } else {
    out.fields_.push_back(std::move(unnamed));
  }
  if (out.fields_.size() > VectorLayout::kMaxParts) {
    return Status::InvalidArgument("too many vector fields");
  }
  std::vector<VectorLayout::Part> parts;
  uint64_t dimension = 0;
  for (size_t i = 0; i < out.fields_.size(); ++i) {
    VectorField& field = out.fields_[i];
    if (out.named_ && (field.name.empty() || field.dimension == 0)) {
      return Status::InvalidArgument("vector fields need a name and dimension");
    }
    // IndexOf() finds the first field of a name.
    if (out.IndexOf(field.name) != i) {
      return Status::InvalidArgument("duplicate vector field");
    }
    if (auto st = SetEncoding(&field); !st.ok()) return st;
    out.metrics_.push_back(field.metric);
    parts.push_back({field.dimension, field.encoding, 0, 0});
    dimension += field.dimension;
    if (field.dimension > kMaxJoinedDimension) {
      return Status::InvalidArgument("vectors have too many dimensions");
    }
  }
  if (out.named_) {
    if (dimension > kMaxJoinedDimension) {
      return Status::InvalidArgument("vector fields have too many dimensions");
    }
    out.layout_ = VectorLayout(std::move(parts));
  }
  return out;
}

size_t VectorSchema::IndexOf(std::string_view name) const {
  for (size_t i = 0; i < fields_.size(); ++i) {
    if (fields_[i].name == name) return i;
  }
  return kNone;
}

VectorLayout VectorSchema::LayoutFor(uint32_t dimension) const {
  return named_ ? layout_ : VectorLayout(fields_[0].encoding, dimension);
}

VectorView VectorSchema::PartOf(VectorView joined, size_t field) const {
  if (!named_) return joined;
  const VectorLayout::Part& part = layout_.parts()[field];
  if (joined.size() != layout_.dimension() ||
      !VectorLayout::Has(joined, part)) {
    return {};
  }
  return joined.subspan(part.first, part.dimension);
}

Status VectorSchema::Join(const NamedVectors& vectors,
                          std::vector<float>* joined) const {
  if (!named_) {
    return Status::InvalidArgument("vectors of this collection have no names");
  }
  if (vectors.empty() && !optional_) {
    return Status::InvalidArgument("vectors required");
  }
  // NaN marks a missing vector. No real one contains it, as CheckField()
  // requires finite values.
  joined->assign(layout_.dimension(), std::numeric_limits<float>::quiet_NaN());
  for (const auto& [name, vector] : vectors) {
    const size_t field = IndexOf(name);
    if (field == kNone) {
      return Status::InvalidArgument("unknown vector field: " + name);
    }
    if (auto st = CheckField(field, vector); !st.ok()) return st;
    std::copy(vector.begin(), vector.end(),
              joined->begin() + layout_.parts()[field].first);
  }
  return Status::Ok();
}

NamedVectors VectorSchema::Split(VectorView joined) const {
  NamedVectors out;
  if (!named_) return out;
  for (size_t i = 0; i < fields_.size(); ++i) {
    const VectorView v = PartOf(joined, i);
    if (!v.empty()) out[fields_[i].name].assign(v.begin(), v.end());
  }
  return out;
}

Status VectorSchema::CheckField(size_t index, VectorView vector) const {
  const VectorField& field = fields_[index];
  const std::string prefix = named_ ? field.name + ": " : "";
  if (field.dimension != 0 && vector.size() != field.dimension) {
    return Status::InvalidArgument(prefix + "vector dimension mismatch");
  }
  if (IsBitMetric(field.metric)) {
    for (float x : vector) {
      if (x != 0.0f && x != 1.0f) {
        return Status::InvalidArgument(
            prefix + "hamming and jaccard vectors may hold only 0 and 1");
      }
    }
  } else {
    float largest = 0.0f;
    float squares = 0.0f;
    for (float x : vector) {
      if (!std::isfinite(x)) {
        return Status::InvalidArgument(prefix + "vector values must be finite");
      }
      largest = std::max(largest, std::abs(x));
      squares += x * x;
    }
    // Scores are floats too, and must not become infinite or undefined.
    // 65504 is the largest float16.
    if (!std::isfinite(squares) ||
        (field.encoding == VectorEncoding::kFloat16 && largest > 65504.0f)) {
      return Status::InvalidArgument(prefix + "vector values are too large");
    }
  }
  return Status::Ok();
}

Status VectorSchema::Check(VectorView joined) const {
  if (none_) {
    return joined.empty() ? Status::Ok()
                          : Status::InvalidArgument(
                                "rows of this collection have no vectors");
  }
  if (!named_) return CheckField(0, joined);
  if (joined.size() != layout_.dimension()) {
    return Status::InvalidArgument("vectors of this collection have names");
  }
  bool any = false;
  for (size_t i = 0; i < fields_.size(); ++i) {
    const VectorView v = PartOf(joined, i);
    if (v.empty()) continue;
    any = true;
    if (auto st = CheckField(i, v); !st.ok()) return st;
  }
  return any || optional_ ? Status::Ok()
                          : Status::InvalidArgument("vectors required");
}

}  // namespace aster
