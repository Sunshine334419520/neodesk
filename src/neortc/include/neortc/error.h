#pragma once

#include <string>

#include "neobase/result.h"

namespace neortc {

// Public error codes for NeoRtc. Keep this set small and stable; add new codes
// only when callers need to branch on them. Diagnostics go into Error::message.
enum class ErrorCode {
  InvalidArgument,
  InvalidState,
  NotSupported,
  Timeout,
  Closed,
  Internal,
};

struct Error {
  ErrorCode code = ErrorCode::Internal;
  std::string message;

  friend bool operator==(const Error&, const Error&) = default;
};

template <class T>
using Result = neobase::Result<T, Error>;

}  // namespace neortc
