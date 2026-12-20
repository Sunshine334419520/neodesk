#pragma once

#include <memory>

#include "neortc/error.h"
#include "neortc/session.h"
#include "neortc/types.h"

namespace neortc {

// Owns libwebrtc threads, the PeerConnectionFactory and the default callback
// executor. Must outlive all Sessions created from it.
class Runtime {
 public:
  virtual ~Runtime() = default;

  static Result<std::unique_ptr<Runtime>> Create(RuntimeConfig config);

  virtual Result<std::unique_ptr<Session>> CreateSession(
      SessionConfig config) = 0;
};

}  // namespace neortc
