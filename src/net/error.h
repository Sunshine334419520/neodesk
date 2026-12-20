#pragma once

#include <string>

#include "neobase/result.h"

namespace neodesk::net {

enum class ErrorCode {
  InvalidArgument,
  InvalidState,
  Unsupported,
  ConnectionFailed,
  Timeout,
  Closed,
  ProtocolError,
  IoError,
  Internal,
};

struct Error {
  ErrorCode code = ErrorCode::Internal;
  std::string message;

  friend bool operator==(const Error&, const Error&) = default;
};

template <class T>
using Result = neobase::Result<T, Error>;

}  // namespace neodesk::net
