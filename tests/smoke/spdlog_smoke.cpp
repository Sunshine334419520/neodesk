#include <spdlog/sinks/stdout_color_sinks.h>
#include <spdlog/spdlog.h>
#include <spdlog/version.h>

int main() {
  auto logger = spdlog::stdout_color_mt("neodesk-smoke");
  logger->set_pattern("[%Y-%m-%d %H:%M:%S.%e] [%n] [%l] %v");
  logger->info("spdlog {}.{}.{} wired into NeoDesk build", SPDLOG_VER_MAJOR,
               SPDLOG_VER_MINOR, SPDLOG_VER_PATCH);
  spdlog::shutdown();
  return 0;
}
