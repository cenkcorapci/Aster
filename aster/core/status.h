#pragma once

#include <string>
#include <utility>
#include <variant>

namespace aster {

// Aster avoids exceptions in hot paths (see docs/code-structure.md).
// All fallible operations return Status or Result<T>.

// Why an operation failed. kCorruption: stored bytes do not pass a check.
// kUnavailable: the operation cannot be done at the moment, for example because
// too few nodes of a cluster answer. kCancelled: the caller asked to stop.
// kAborted: the operation lost against a change made at the same time.
enum class StatusCode {
  kOk = 0,
  kNotFound,
  kInvalidArgument,
  kIoError,
  kCorruption,
  kUnavailable,
  kResourceExhausted,
  kInternal,
  kCancelled,
  kAborted,
};

class Status {
 public:
  Status() : code_(StatusCode::kOk) {}
  Status(StatusCode code, std::string message)
      : code_(code), message_(std::move(message)) {}

  static Status Ok() { return Status(); }
  static Status NotFound(std::string m = "") {
    return Status(StatusCode::kNotFound, std::move(m));
  }
  static Status InvalidArgument(std::string m = "") {
    return Status(StatusCode::kInvalidArgument, std::move(m));
  }
  static Status IoError(std::string m = "") {
    return Status(StatusCode::kIoError, std::move(m));
  }
  static Status Corruption(std::string m = "") {
    return Status(StatusCode::kCorruption, std::move(m));
  }
  static Status Unavailable(std::string m = "") {
    return Status(StatusCode::kUnavailable, std::move(m));
  }
  static Status ResourceExhausted(std::string m = "") {
    return Status(StatusCode::kResourceExhausted, std::move(m));
  }
  static Status Cancelled(std::string m = "") {
    return Status(StatusCode::kCancelled, std::move(m));
  }
  static Status Aborted(std::string m = "") {
    return Status(StatusCode::kAborted, std::move(m));
  }
  static Status Internal(std::string m = "") {
    return Status(StatusCode::kInternal, std::move(m));
  }

  bool ok() const { return code_ == StatusCode::kOk; }
  StatusCode code() const { return code_; }
  const std::string& message() const { return message_; }

 private:
  StatusCode code_;
  std::string message_;
};

// A value, or the reason why there is none. Look at ok() first: value() of a
// failed result throws std::bad_variant_access.
template <typename T>
class Result {
 public:
  Result(T value) : value_(std::move(value)) {}         // NOLINT
  Result(Status status) : value_(std::move(status)) {}  // NOLINT

  bool ok() const { return std::holds_alternative<T>(value_); }
  const T& value() const& { return std::get<T>(value_); }
  T& value() & { return std::get<T>(value_); }
  // Lets `std::move(result).value()` and `Make().value()` move the value out.
  T&& value() && { return std::get<T>(std::move(value_)); }
  Status status() const {
    return ok() ? Status::Ok() : std::get<Status>(value_);
  }

 private:
  std::variant<T, Status> value_;
};

}  // namespace aster
