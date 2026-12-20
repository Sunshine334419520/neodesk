#include <atomic>
#include <chrono>
#include <csignal>
#include <cstdio>
#include <cstring>
#include <string>
#include <thread>

#include "observability/logging.h"
#include "server/neodesk-server/signaling_server.h"

namespace {

std::atomic<bool> g_stop_requested{false};

void OnSignal(int) { g_stop_requested.store(true); }

void PrintUsage() {
  std::fprintf(stderr,
               "Usage: neodesk-server [--host ADDR] [--port PORT] "
               "[--session-ttl-sec SECONDS]\n");
}

}  // namespace

int main(int argc, char** argv) {
  neodesk::observability::LoggingOptions logging;
  logging.process_name = "neodesk-server";
  logging.log_dir = neodesk::observability::DefaultLogDirectory("neodesk-server");
  logging.console = true;
  neodesk::observability::InitializeLogging(logging);
  neodesk::server::SignalingServerOptions options;
  for (int i = 1; i < argc; ++i) {
    if (std::strcmp(argv[i], "--host") == 0 && i + 1 < argc) {
      options.host = argv[++i];
    } else if (std::strcmp(argv[i], "--port") == 0 && i + 1 < argc) {
      options.port = static_cast<std::uint16_t>(std::stoi(argv[++i]));
    } else if (std::strcmp(argv[i], "--session-ttl-sec") == 0 &&
               i + 1 < argc) {
      options.session_ttl =
          std::chrono::milliseconds(std::stoll(argv[++i]) * 1000);
    } else if (std::strcmp(argv[i], "--help") == 0 ||
               std::strcmp(argv[i], "-h") == 0) {
      PrintUsage();
      return 0;
    } else {
      PrintUsage();
      return 2;
    }
  }

  auto server_result = neodesk::server::SignalingServer::Create(options);
  if (!server_result) {
    std::fprintf(stderr, "neodesk-server: %s\n",
                 server_result.error().message.c_str());
    return 1;
  }
  auto server = std::move(*server_result);
  if (auto started = server->Start(); !started) {
    std::fprintf(stderr, "neodesk-server: %s\n",
                 started.error().message.c_str());
    return 1;
  }
  std::signal(SIGINT, OnSignal);
  std::signal(SIGTERM, OnSignal);
  std::printf("neodesk-server: listening on %s:%u (http + ws /ws)\n",
              options.host.c_str(), static_cast<unsigned>(server->port()));
  std::fflush(stdout);
  neodesk::observability::Info(
      "server", "server.started", "Signaling server started",
      {{"host", options.host}, {"port", server->port()}});
  while (!g_stop_requested.load()) {
    std::this_thread::sleep_for(std::chrono::milliseconds{50});
  }
  server->Stop();
  std::printf("neodesk-server: stopped\n");
  neodesk::observability::Info("server", "server.stopped",
                               "Signaling server stopped");
  neodesk::observability::ShutdownLogging();
  return 0;
}
