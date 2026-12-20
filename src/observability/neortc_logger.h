#pragma once

#include <string>
#include <string_view>

#include "neortc/types.h"
#include "observability/logging.h"

namespace neodesk::observability {

// Bridges neortc::Logger into NeoDesk's structured logger without making the
// observability library or NeoRtc depend on each other's implementation.
class NeoRtcLoggerAdapter final : public neortc::Logger {
 public:
  void Log(neortc::LogLevel level, std::string_view category,
           std::string_view message) override {
    const std::string event =
        category.empty() ? std::string("rtc.log") : std::string(category);
    switch (level) {
      case neortc::LogLevel::Debug:
        Debug("rtc", event, message);
        break;
      case neortc::LogLevel::Info:
        Info("rtc", event, message);
        break;
      case neortc::LogLevel::Warning:
        Warn("rtc", event, message);
        break;
      case neortc::LogLevel::Error:
        Error("rtc", event, message);
        break;
    }
  }
};

}  // namespace neodesk::observability
