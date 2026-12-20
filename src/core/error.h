#pragma once

#include <string>

#include "neobase/result.h"

namespace neodesk::core {

enum class ErrorCode {
  InvalidArgument,
  InvalidState,
  PermissionDenied,
  NotFound,
  Internal,
};

struct Error {
  ErrorCode code = ErrorCode::Internal;
  std::string message;

  friend bool operator==(const Error&, const Error&) = default;
};

template <class T>
using Result = neobase::Result<T, Error>;

}  // namespace neodesk::core
