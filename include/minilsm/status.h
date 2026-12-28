#pragma once

#include <cstdint>
#include <string>
#include <utility>

namespace minilsm {

enum class StatusCode : uint8_t {
  kOk = 0,
  kNotFound = 1,
  kIOError = 2,
  kCorruption = 3,
  kInvalidArgument = 4,
};

class Status {
 public:
  Status() : code_(StatusCode::kOk) {}
  Status(StatusCode code, std::string message)
      : code_(code), message_(std::move(message)) {}

  static Status OK() { return Status(); }
  static Status NotFound(std::string message = "not found") {
    return Status(StatusCode::kNotFound, std::move(message));
  }
  static Status IOError(std::string message) {
    return Status(StatusCode::kIOError, std::move(message));
  }
  static Status Corruption(std::string message) {
    return Status(StatusCode::kCorruption, std::move(message));
  }
  static Status InvalidArgument(std::string message) {
    return Status(StatusCode::kInvalidArgument, std::move(message));
  }

  bool ok() const { return code_ == StatusCode::kOk; }
  bool IsNotFound() const { return code_ == StatusCode::kNotFound; }
  StatusCode code() const { return code_; }
  const std::string& message() const { return message_; }
  std::string ToString() const {
    if (ok()) return "OK";
    const char* name = "Unknown";
    switch (code_) {
      case StatusCode::kNotFound: name = "NotFound"; break;
      case StatusCode::kIOError: name = "IOError"; break;
      case StatusCode::kCorruption: name = "Corruption"; break;
      case StatusCode::kInvalidArgument: name = "InvalidArgument"; break;
      default: break;
    }
    return std::string(name) + ": " + message_;
  }

 private:
  StatusCode code_;
  std::string message_;
};

}  // namespace minilsm