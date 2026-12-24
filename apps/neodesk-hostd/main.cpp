#include <atomic>
#include <chrono>
#include <csignal>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#if defined(_WIN32)
#include "platform/windows/win_util.h"
#endif
#include "config/config.h"
#include "hostd/hostd_service.h"
#include "hostd/identity.h"
#include "ipc/endpoint_paths.h"
#include "observability/logging.h"

namespace {

std::atomic<bool> g_stop_requested{false};

void OnSignal(int) { g_stop_requested.store(true); }

void PrintUsage() {
  std::fprintf(stderr,
               "Usage: neodesk-hostd [--socket PATH] [--token-file PATH] "
               "[--config PATH] [--identity PATH] "
               "[--server-url ws://HOST:PORT] "
               "[--host-id ID] [--host-name NAME]\n");
}

}  // namespace

int main(int argc, char** argv) {
#if defined(_WIN32)
  SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
#endif
  neodesk::observability::LoggingOptions logging;
  logging.process_name = "hostd";
  logging.log_dir = neodesk::observability::DefaultLogDirectory("hostd");
  logging.console = true;
  neodesk::observability::InitializeLogging(logging);
  auto paths = neodesk::ipc::DefaultIpcPaths();
  std::string socket_path = paths.socket_path;
  std::string token_path = paths.token_path;
  std::string config_path = neodesk::config::DefaultConfigPath();
  std::string identity_path = neodesk::identity::DefaultIdentityPath();
  std::string server_url;
  std::string host_id;
  std::string host_name;

  for (int i = 1; i < argc; ++i) {
    if (std::strcmp(argv[i], "--socket") == 0 && i + 1 < argc) {
      socket_path = argv[++i];
    } else if (std::strcmp(argv[i], "--token-file") == 0 && i + 1 < argc) {
      token_path = argv[++i];
    } else if (std::strcmp(argv[i], "--config") == 0 && i + 1 < argc) {
      config_path = argv[++i];
    } else if (std::strcmp(argv[i], "--identity") == 0 && i + 1 < argc) {
      identity_path = argv[++i];
    } else if (std::strcmp(argv[i], "--server-url") == 0 && i + 1 < argc) {
      server_url = argv[++i];
    } else if (std::strcmp(argv[i], "--host-id") == 0 && i + 1 < argc) {
      host_id = argv[++i];
    } else if (std::strcmp(argv[i], "--host-name") == 0 && i + 1 < argc) {
      host_name = argv[++i];
    } else if (std::strcmp(argv[i], "--help") == 0 ||
               std::strcmp(argv[i], "-h") == 0) {
      PrintUsage();
      return 0;
    } else {
      PrintUsage();
      return 2;
    }
  }

  const std::filesystem::path runtime_dir =
      std::filesystem::path(socket_path).parent_path();
  if (!runtime_dir.empty()) {
    auto ensured = neodesk::ipc::EnsureIpcDirectory(runtime_dir.string());
    if (!ensured) {
      std::fprintf(stderr, "neodesk-hostd: %s\n",
                   ensured.error().message.c_str());
      return 1;
    }
  }

  auto token = neodesk::ipc::GenerateToken();
  if (!token) {
    std::fprintf(stderr, "neodesk-hostd: failed to generate token: %s\n",
                 token.error().message.c_str());
    return 1;
  }
  auto written = neodesk::ipc::WriteTokenFile(token_path, *token);
  if (!written) {
    std::fprintf(stderr, "neodesk-hostd: failed to write token: %s\n",
                 written.error().message.c_str());
    return 1;
  }

  neodesk::config::AppConfig config;
  auto loaded_config = neodesk::config::LoadConfig(config_path);
  if (loaded_config) {
    config = *loaded_config;
  } else {
    std::fprintf(stderr, "neodesk-hostd: ignoring config %s: %s\n",
                 config_path.c_str(), loaded_config.error().message.c_str());
  }
  if (server_url.empty()) {
    server_url = config.network.signaling_url;
  }
  std::vector<neodesk::config::IceServer> ice_servers =
      neodesk::config::BuildIceServers(config.network);

  const bool host_id_override = !host_id.empty();
  const bool host_name_override = !host_name.empty();
  bool identity_created = false;
  auto identity = neodesk::identity::LoadOrCreateIdentity(
      identity_path, "", &identity_created);
  if (!identity) {
    std::fprintf(stderr, "neodesk-hostd: failed to load identity %s: %s\n",
                 identity_path.c_str(), identity.error().message.c_str());
    return 1;
  }
  if (!host_id_override) {
    host_id = identity->device_id;
  }
  if (!host_name_override) {
    host_name = identity->device_name;
  }
  neodesk::observability::Info(
      "hostd", identity_created ? "identity.created" : "identity.loaded",
      identity_created ? "Device identity created" : "Device identity loaded",
      {{"device_id", identity->device_id},
       {"device_name", identity->device_name},
       {"identity_path", identity_path}});

  neodesk::hostd::HostdService::Options options;
  options.socket_path = socket_path;
  options.token = *token;
  options.server_url = server_url;
  options.ice_servers = std::move(ice_servers);
  options.host_id = host_id;
  options.host_name = host_name;
  options.require_control_approval = config.control.require_approval;
  auto service_result = neodesk::hostd::HostdService::Create(options);
  if (!service_result) {
    std::fprintf(stderr, "neodesk-hostd: failed to start service: %s\n",
                 service_result.error().message.c_str());
    return 1;
  }
  auto service = std::move(*service_result);
  service->Start();

  std::signal(SIGINT, OnSignal);
  std::signal(SIGTERM, OnSignal);

  std::printf("neodesk-hostd: listening on %s (signaling=%s, config=%s)\n",
              socket_path.c_str(),
              server_url.empty() ? "disabled" : server_url.c_str(),
              config_path.c_str());
  std::fflush(stdout);
  while (!g_stop_requested.load()) {
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
  }
  service->Stop();
  std::printf("neodesk-hostd: stopped\n");
  neodesk::observability::ShutdownLogging();
  return 0;
}
