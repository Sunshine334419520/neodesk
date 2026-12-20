#pragma once

#include <cstddef>
#include <string>
#include <string_view>
#include <vector>

#include <nlohmann/json.hpp>

namespace neodesk::observability {

enum class LogLevel { Debug, Info, Warn, Error };

struct LoggingOptions {
  std::string process_name = "neodesk";
  // Empty disables the rotating file sink.
  std::string log_dir;
  // Defaults to "<process_name>.log" (or ".jsonl" when json_file is true).
  std::string file_name;
  bool console = true;
  bool json_console = false;
  // Default log files are human-readable spdlog-style text (.log). Set true
  // for JSON Lines output (.jsonl), useful for server/Docker/CI ingestion.
  bool json_file = false;
  LogLevel level = LogLevel::Info;
  std::size_t max_file_bytes = 20 * 1024 * 1024;
  std::size_t max_files = 5;
  std::size_t recent_capacity = 2000;
};

std::string LevelName(LogLevel level);
std::string DefaultLogDirectory(std::string_view process_name);

// Initializes the process-wide structured logger. Safe to call again; a
// previous logger is shut down first.
void InitializeLogging(const LoggingOptions& options);
void ShutdownLogging();
bool IsLoggingInitialized();

void SetLogLevel(LogLevel level);
LogLevel GetLogLevel();
void FlushLogs();

// Recursively masks sensitive fields (keys containing token/password/secret/
// authorization/credential). Exposed for unit tests.
nlohmann::json RedactFields(nlohmann::json fields);

void Log(LogLevel level, std::string_view component, std::string_view event,
         std::string_view message,
         nlohmann::json fields = nlohmann::json::object());

void Debug(std::string_view component, std::string_view event,
           std::string_view message,
           nlohmann::json fields = nlohmann::json::object());
void Info(std::string_view component, std::string_view event,
          std::string_view message,
          nlohmann::json fields = nlohmann::json::object());
void Warn(std::string_view component, std::string_view event,
          std::string_view message,
          nlohmann::json fields = nlohmann::json::object());
void Error(std::string_view component, std::string_view event,
           std::string_view message,
           nlohmann::json fields = nlohmann::json::object());

// Returns recent log lines as JSON objects (newest last).
std::vector<std::string> RecentLogs(std::size_t limit);

}  // namespace neodesk::observability
