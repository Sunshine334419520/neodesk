#if defined(_WIN32)
#include <process.h>
#else
#include <unistd.h>
#endif

#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <optional>
#include <string>

#if defined(_WIN32)
#include "platform/windows/win_util.h"
#endif
#include "config/config.h"
#include "ipc/endpoint_paths.h"
#include "observability/logging.h"
#include "ui/host_ui.h"

namespace {

std::uint64_t CurrentProcessId() {
#if defined(_WIN32)
  return static_cast<std::uint64_t>(::_getpid());
#else
  return static_cast<std::uint64_t>(::getpid());
#endif
}

void PrintUsage() {
  std::fprintf(
      stderr,
      "Usage: neodesk [--socket PATH] [--token-file PATH] [--token TOKEN] "
      "[--config PATH] [--server-url ws://HOST:PORT] [--auto-pair CODE] "
      "[--open-settings] [--smoke MS]\n");
}

}  // namespace

int main(int argc, char** argv) {
#if defined(_WIN32)
  SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
#endif
  neodesk::observability::LoggingOptions logging;
  logging.process_name = "neodesk";
  logging.log_dir = neodesk::observability::DefaultLogDirectory("neodesk");
  logging.console = true;
  neodesk::observability::InitializeLogging(logging);
  auto paths = neodesk::ipc::DefaultIpcPaths();
  std::string socket_path = paths.socket_path;
  std::string token_path = paths.token_path;
  std::string token_override;
  std::string config_path = neodesk::config::DefaultConfigPath();
  std::string server_url;
  std::string auto_pair_code;
  bool open_settings = false;
  std::optional<std::chrono::milliseconds> auto_quit;

  for (int i = 1; i < argc; ++i) {
    if (std::strcmp(argv[i], "--socket") == 0 && i + 1 < argc) {
      socket_path = argv[++i];
    } else if (std::strcmp(argv[i], "--token-file") == 0 && i + 1 < argc) {
      token_path = argv[++i];
    } else if (std::strcmp(argv[i], "--token") == 0 && i + 1 < argc) {
      token_override = argv[++i];
    } else if (std::strcmp(argv[i], "--config") == 0 && i + 1 < argc) {
      config_path = argv[++i];
    } else if (std::strcmp(argv[i], "--server-url") == 0 && i + 1 < argc) {
      server_url = argv[++i];
    } else if (std::strcmp(argv[i], "--auto-pair") == 0 && i + 1 < argc) {
      auto_pair_code = argv[++i];
    } else if (std::strcmp(argv[i], "--open-settings") == 0) {
      open_settings = true;
    } else if (std::strcmp(argv[i], "--smoke") == 0 && i + 1 < argc) {
      auto_quit = std::chrono::milliseconds(std::stoi(argv[++i]));
    } else if (std::strcmp(argv[i], "--help") == 0 ||
               std::strcmp(argv[i], "-h") == 0) {
      PrintUsage();
      return 0;
    } else {
      PrintUsage();
      return 2;
    }
  }

  std::string token = token_override;
  if (token.empty()) {
    auto read = neodesk::ipc::ReadTokenFile(token_path);
    if (!read) {
      std::fprintf(stderr, "neodesk: cannot read hostd token: %s\n",
                   read.error().message.c_str());
      return 1;
    }
    token = *read;
  }

  neodesk::ui::HostUi::Options options;
  options.socket_path = socket_path;
  options.token = std::move(token);
  options.pid = CurrentProcessId();
  options.config_path = config_path;
  options.default_server_url = server_url;
  options.auto_pair_code = auto_pair_code;
  options.open_settings = open_settings;
  auto ui_result = neodesk::ui::HostUi::Create(std::move(options));
  if (!ui_result) {
    std::fprintf(stderr, "neodesk: failed to create UI: %s\n",
                 ui_result.error().message.c_str());
    return 1;
  }
  auto ui = std::move(*ui_result);
  const int code = ui->Run(auto_quit);
  neodesk::observability::ShutdownLogging();
  return code;
}
