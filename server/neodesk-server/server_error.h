#pragma once

#include <string>

#include "neobase/result.h"

namespace neodesk::server {

enum class ErrorCode {
  InvalidArgument,
  Unauthorized,
  NotFound,
  Gone,
  Conflict,
  InvalidMessage,
  Internal,
};

struct Error {
  ErrorCode code = ErrorCode::Internal;
  std::string message;

  friend bool operator==(const Error&, const Error&) = default;
};

template <class T>
using Result = neobase::Result<T, Error>;

}  // namespace neodesk::server
