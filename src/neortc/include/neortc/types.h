#pragma once

#include <cstdint>
#include <functional>
#include <string>
#include <string_view>
#include <vector>

#include "neortc/error.h"

namespace neortc {

enum class LogLevel { Debug, Info, Warning, Error };

// Callback dispatcher injected by the host. Must be thread-safe.
class Executor {
 public:
  virtual ~Executor() = default;
  virtual void Post(std::function<void()> task) = 0;
};

class Logger {
 public:
  virtual ~Logger() = default;
  virtual void Log(LogLevel level, std::string_view category,
                   std::string_view message) = 0;
};

enum class Profile { Conference, RemoteDesktop };

enum class SessionState {
  Created,
  Connecting,
  Connected,
  Disconnected,
  Failed,
  Closed,
};

struct IceServer {
  std::string uri;
  std::string username;
  std::string credential;
};

struct IceConfig {
  std::vector<IceServer> servers;
};

struct SessionConfig {
  Profile profile = Profile::Conference;
  IceConfig ice;
};

struct VideoCodecConfig {
  // Prefer hardware H.264 when available; automatically falls back to the
  // software implementation if hardware initialization fails.
  bool hardware_encoder = true;
  bool hardware_decoder = true;
};

struct RuntimeConfig {
  Executor* executor = nullptr;  // nullptr -> NeoRtc internal callback thread
  Logger* logger = nullptr;
  VideoCodecConfig video;
};

}  // namespace neortc
