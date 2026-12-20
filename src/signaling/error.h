#pragma once

#include <string>

#include "neobase/result.h"

namespace neodesk::signaling {

enum class ErrorCode {
  InvalidArgument,
  InvalidState,
  NetworkError,
  Timeout,
  Closed,
  ServerRejected,
  InvalidResponse,
  Unsupported,
  Internal,
};

struct Error {
  ErrorCode code = ErrorCode::Internal;
  std::string message;

  friend bool operator==(const Error&, const Error&) = default;
};

template <class T>
using Result = neobase::Result<T, Error>;

}  // namespace neodesk::signaling
