#pragma once

#include <string>

#include "neobase/result.h"

namespace neodesk::ipc {

enum class ErrorCode {
  InvalidArgument,
  InvalidMessage,
  AuthenticationFailed,
  UnsupportedVersion,
  Timeout,
  RemoteError,
  ConnectionClosed,
  IoError,
  NotImplemented,
  Internal,
};

struct Error {
  ErrorCode code = ErrorCode::Internal;
  std::string message;

  friend bool operator==(const Error&, const Error&) = default;
};

template <class T>
using Result = neobase::Result<T, Error>;

}  // namespace neodesk::ipc
