#include "observability/logging.h"

#include <algorithm>
#include <chrono>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <ctime>
#include <deque>
#include <filesystem>
#include <memory>
#include <mutex>
#include <string>
#include <utility>

#include <spdlog/common.h>
#include <spdlog/details/log_msg.h>
#include <spdlog/formatter.h>
#include <spdlog/logger.h>
#include <spdlog/sinks/rotating_file_sink.h>
#include <spdlog/sinks/stdout_color_sinks.h>
#include <spdlog/spdlog.h>

namespace neodesk::observability {
namespace {

std::string FormatUtcTimestamp(spdlog::log_clock::time_point tp) {
  using namespace std::chrono;
  const auto system_tp = time_point_cast<milliseconds>(tp);
  const std::time_t seconds = system_clock::to_time_t(system_tp);
  const auto ms =
      duration_cast<milliseconds>(system_tp.time_since_epoch()).count() %
      1000;
  std::tm tm{};
#if defined(_WIN32)
  gmtime_s(&tm, &seconds);
#else
  gmtime_r(&seconds, &tm);
#endif
  char base[32];
  std::strftime(base, sizeof(base), "%Y-%m-%dT%H:%M:%S", &tm);
  char buffer[48];
  std::snprintf(buffer, sizeof(buffer), "%s.%03lldZ", base,
                static_cast<long long>(ms < 0 ? ms + 1000 : ms));
  return buffer;
}

std::string FormatLocalClock(spdlog::log_clock::time_point tp) {
  using namespace std::chrono;
  const auto system_tp = time_point_cast<milliseconds>(tp);
  const std::time_t seconds = system_clock::to_time_t(system_tp);
  const auto ms =
      duration_cast<milliseconds>(system_tp.time_since_epoch()).count() %
      1000;
  std::tm tm{};
#if defined(_WIN32)
  localtime_s(&tm, &seconds);
#else
  localtime_r(&seconds, &tm);
#endif
  char base[32];
  std::strftime(base, sizeof(base), "%Y-%m-%d %H:%M:%S", &tm);
  char buffer[48];
  std::snprintf(buffer, sizeof(buffer), "%s.%03lld", base,
                static_cast<long long>(ms < 0 ? ms + 1000 : ms));
  return buffer;
}

const char* SpdlogLevelName(spdlog::level::level_enum level) {
  switch (level) {
    case spdlog::level::trace:
      return "trace";
    case spdlog::level::debug:
      return "debug";
    case spdlog::level::info:
      return "info";
    case spdlog::level::warn:
      return "warn";
    case spdlog::level::err:
      return "error";
    case spdlog::level::critical:
      return "critical";
    case spdlog::level::off:
      return "off";
    default:
      return "info";
  }
}

class StructuredFormatter final : public spdlog::formatter {
 public:
  explicit StructuredFormatter(std::string process_name)
      : process_name_(std::move(process_name)) {}

  void format(const spdlog::details::log_msg& msg,
              spdlog::memory_buf_t& dest) override {
    const std::string ts = FormatUtcTimestamp(msg.time);
    const std::string prefix =
        "{\"ts\":\"" + ts + "\",\"level\":\"" +
        SpdlogLevelName(msg.level) + "\",\"process\":\"" +
        Escape(process_name_) + "\",";
    dest.append(prefix.data(), prefix.data() + prefix.size());
    const std::string_view payload(msg.payload.data(), msg.payload.size());
    if (payload.size() >= 2 && payload.front() == '{' &&
        payload.back() == '}') {
      dest.append(payload.data() + 1, payload.data() + payload.size());
    } else {
      const std::string fallback =
          "\"message\":\"" + Escape(std::string(payload)) + "\"}";
      dest.append(fallback.data(), fallback.data() + fallback.size());
      dest.push_back('\n');
      return;
    }
    if (dest[dest.size() - 1] != '}') {
      dest.push_back('}');
    }
    dest.push_back('\n');
  }

  std::unique_ptr<spdlog::formatter> clone() const override {
    return std::make_unique<StructuredFormatter>(process_name_);
  }

 private:
  static std::string Escape(const std::string& value) {
    const std::string quoted = nlohmann::json(value).dump();
    return quoted.size() >= 2 ? quoted.substr(1, quoted.size() - 2)
                              : std::string();
  }

  std::string process_name_;
};

class ConsoleFormatter final : public spdlog::formatter {
 public:
  void format(const spdlog::details::log_msg& msg,
              spdlog::memory_buf_t& dest) override {
    std::string component;
    std::string event;
    std::string message;
    nlohmann::json fields = nlohmann::json::object();
    try {
      const auto payload = nlohmann::json::parse(
          std::string(msg.payload.data(), msg.payload.size()));
      if (payload.is_object()) {
        component = payload.value("component", "");
        event = payload.value("event", "");
        message = payload.value("message", "");
        if (payload.contains("fields") && payload["fields"].is_object()) {
          fields = payload["fields"];
        }
      }
    } catch (const std::exception&) {
      message.assign(msg.payload.data(), msg.payload.size());
    }
    std::string line = "[" + FormatLocalClock(msg.time) + "] [" +
                       SpdlogLevelName(msg.level) + "]";
    if (!component.empty()) {
      line += " [" + component + "]";
    }
    if (!event.empty()) {
      line += " " + event;
    }
    if (!message.empty()) {
      line += (event.empty() ? " " : ": ") + message;
    }
    if (!fields.empty()) {
      for (auto it = fields.begin(); it != fields.end(); ++it) {
        line += " " + it.key() + "=";
        if (it.value().is_string()) {
          line += it.value().get<std::string>();
        } else {
          line += it.value().dump();
        }
      }
    }
    line.push_back('\n');
    dest.append(line.data(), line.data() + line.size());
  }

  std::unique_ptr<spdlog::formatter> clone() const override {
    return std::make_unique<ConsoleFormatter>();
  }
};

spdlog::level::level_enum ToSpdlog(LogLevel level) {
  switch (level) {
    case LogLevel::Debug:
      return spdlog::level::debug;
    case LogLevel::Info:
      return spdlog::level::info;
    case LogLevel::Warn:
      return spdlog::level::warn;
    case LogLevel::Error:
      return spdlog::level::err;
  }
  return spdlog::level::info;
}

std::string ToLower(std::string_view value) {
  std::string out(value);
  std::transform(out.begin(), out.end(), out.begin(), [](unsigned char ch) {
    return static_cast<char>(std::tolower(ch));
  });
  return out;
}

bool IsSensitiveKey(std::string_view key) {
  const std::string lowered = ToLower(key);
  return lowered.find("token") != std::string::npos ||
         lowered.find("password") != std::string::npos ||
         lowered.find("secret") != std::string::npos ||
         lowered.find("authorization") != std::string::npos ||
         lowered.find("credential") != std::string::npos;
}

nlohmann::json RedactValue(const nlohmann::json& value) {
  if (value.is_object()) {
    nlohmann::json result = nlohmann::json::object();
    for (auto it = value.begin(); it != value.end(); ++it) {
      if (IsSensitiveKey(it.key())) {
        result[it.key()] = "[REDACTED]";
      } else {
        result[it.key()] = RedactValue(it.value());
      }
    }
    return result;
  }
  if (value.is_array()) {
    nlohmann::json result = nlohmann::json::array();
    for (const auto& item : value) {
      result.push_back(RedactValue(item));
    }
    return result;
  }
  return value;
}

struct LogState {
  std::mutex mutex;
  std::shared_ptr<spdlog::logger> logger;
  std::string process_name = "neodesk";
  std::deque<std::string> recent;
  std::size_t recent_capacity = 2000;
  LogLevel level = LogLevel::Info;
  bool initialized = false;
};

LogState& State() {
  static LogState state;
  return state;
}

std::string MakeFullJsonLine(spdlog::log_clock::time_point time,
                             LogLevel level, const std::string& process_name,
                             const std::string& payload) {
  const std::string quoted_process = nlohmann::json(process_name).dump();
  const std::string escaped_process =
      quoted_process.size() >= 2
          ? quoted_process.substr(1, quoted_process.size() - 2)
          : std::string();
  std::string prefix = "{\"ts\":\"" + FormatUtcTimestamp(time) +
                       "\",\"level\":\"" + LevelName(level) +
                       "\",\"process\":\"" + escaped_process + "\",";
  if (payload.size() >= 2 && payload.front() == '{' &&
      payload.back() == '}') {
    prefix.append(payload.data() + 1, payload.size() - 1);
  } else {
    prefix += "\"message\":" + nlohmann::json(payload).dump() + "}";
    return prefix;
  }
  return prefix;
}

}  // namespace

std::string LevelName(LogLevel level) {
  switch (level) {
    case LogLevel::Debug:
      return "debug";
    case LogLevel::Info:
      return "info";
    case LogLevel::Warn:
      return "warn";
    case LogLevel::Error:
      return "error";
  }
  return "info";
}

std::string DefaultLogDirectory(std::string_view process_name) {
  (void)process_name;
#if defined(_WIN32)
  const char* local = std::getenv("LOCALAPPDATA");
  if (local && *local) {
    return std::string(local) + "\\NeoDesk\\Logs";
  }
  return "NeoDesk\\Logs";
#elif defined(__APPLE__)
  const char* home = std::getenv("HOME");
  if (home && *home) {
    return std::string(home) + "/Library/Logs/NeoDesk";
  }
  return "NeoDeskLogs";
#else
  const char* state = std::getenv("XDG_STATE_HOME");
  if (state && *state) {
    return std::string(state) + "/neodesk/logs";
  }
  const char* home = std::getenv("HOME");
  if (home && *home) {
    return std::string(home) + "/.local/state/neodesk/logs";
  }
  return "neodesk-logs";
#endif
}

nlohmann::json RedactFields(nlohmann::json fields) {
  return RedactValue(fields);
}

void InitializeLogging(const LoggingOptions& options) {
  ShutdownLogging();
  std::vector<spdlog::sink_ptr> sinks;
  const std::string process_name =
      options.process_name.empty() ? "neodesk" : options.process_name;
  try {
    if (options.console) {
      auto console = std::make_shared<spdlog::sinks::stdout_color_sink_mt>();
      if (options.json_console) {
        console->set_formatter(
            std::make_unique<StructuredFormatter>(process_name));
      } else {
        console->set_formatter(std::make_unique<ConsoleFormatter>());
      }
      sinks.push_back(console);
    }
    if (!options.log_dir.empty()) {
      std::error_code ec;
      std::filesystem::create_directories(options.log_dir, ec);
      const std::string default_extension =
          options.json_file ? ".jsonl" : ".log";
      const std::string file_name = options.file_name.empty()
                                        ? process_name + default_extension
                                        : options.file_name;
      const std::string path =
          (std::filesystem::path(options.log_dir) / file_name).string();
      auto file = std::make_shared<spdlog::sinks::rotating_file_sink_mt>(
          path, options.max_file_bytes, options.max_files, false);
      if (options.json_file) {
        file->set_formatter(
            std::make_unique<StructuredFormatter>(process_name));
      } else {
        file->set_formatter(std::make_unique<ConsoleFormatter>());
      }
      sinks.push_back(file);
    }
  } catch (const std::exception& error) {
    std::fprintf(stderr, "observability: failed to create log sinks: %s\n",
                 error.what());
  }
  auto logger = std::make_shared<spdlog::logger>(process_name, sinks.begin(),
                                                  sinks.end());
  logger->set_level(ToSpdlog(options.level));
  logger->flush_on(spdlog::level::info);
  LogState& state = State();
  {
    std::lock_guard<std::mutex> lock(state.mutex);
    state.logger = std::move(logger);
    state.process_name = process_name;
    state.recent_capacity =
        options.recent_capacity > 0 ? options.recent_capacity : 2000;
    state.recent.clear();
    state.level = options.level;
    state.initialized = true;
  }
}

void ShutdownLogging() {
  LogState& state = State();
  std::shared_ptr<spdlog::logger> logger;
  {
    std::lock_guard<std::mutex> lock(state.mutex);
    logger = std::move(state.logger);
    state.initialized = false;
    state.recent.clear();
  }
  if (logger) {
    logger->flush();
  }
}

bool IsLoggingInitialized() {
  LogState& state = State();
  std::lock_guard<std::mutex> lock(state.mutex);
  return state.initialized && state.logger != nullptr;
}

void SetLogLevel(LogLevel level) {
  LogState& state = State();
  std::lock_guard<std::mutex> lock(state.mutex);
  state.level = level;
  if (state.logger) {
    state.logger->set_level(ToSpdlog(level));
  }
}

LogLevel GetLogLevel() {
  LogState& state = State();
  std::lock_guard<std::mutex> lock(state.mutex);
  return state.level;
}

void FlushLogs() {
  LogState& state = State();
  std::shared_ptr<spdlog::logger> logger;
  {
    std::lock_guard<std::mutex> lock(state.mutex);
    logger = state.logger;
  }
  if (logger) {
    logger->flush();
  }
}

void Log(LogLevel level, std::string_view component, std::string_view event,
         std::string_view message, nlohmann::json fields) {
  LogState& state = State();
  std::lock_guard<std::mutex> lock(state.mutex);
  if (!state.logger || !state.initialized) {
    return;
  }
  const auto spd_level = ToSpdlog(level);
  if (!state.logger->should_log(spd_level)) {
    return;
  }
  nlohmann::json payload = {
      {"component", std::string(component)},
      {"event", std::string(event)},
      {"message", std::string(message)},
  };
  if (!fields.is_null() && !fields.empty()) {
    payload["fields"] = RedactFields(std::move(fields));
  }
  const std::string encoded = payload.dump();
  const auto now = spdlog::log_clock::now();
  state.recent.push_back(
      MakeFullJsonLine(now, level, state.process_name, encoded));
  while (state.recent.size() > state.recent_capacity) {
    state.recent.pop_front();
  }
  state.logger->log(spd_level, "{}", encoded);
}

void Debug(std::string_view component, std::string_view event,
           std::string_view message, nlohmann::json fields) {
  Log(LogLevel::Debug, component, event, message, std::move(fields));
}

void Info(std::string_view component, std::string_view event,
          std::string_view message, nlohmann::json fields) {
  Log(LogLevel::Info, component, event, message, std::move(fields));
}

void Warn(std::string_view component, std::string_view event,
          std::string_view message, nlohmann::json fields) {
  Log(LogLevel::Warn, component, event, message, std::move(fields));
}

void Error(std::string_view component, std::string_view event,
           std::string_view message, nlohmann::json fields) {
  Log(LogLevel::Error, component, event, message, std::move(fields));
}

std::vector<std::string> RecentLogs(std::size_t limit) {
  LogState& state = State();
  std::lock_guard<std::mutex> lock(state.mutex);
  if (limit == 0 || state.recent.empty()) {
    return {};
  }
  const std::size_t count = std::min(limit, state.recent.size());
  return std::vector<std::string>(state.recent.end() - count,
                                  state.recent.end());
}

}  // namespace neodesk::observability
