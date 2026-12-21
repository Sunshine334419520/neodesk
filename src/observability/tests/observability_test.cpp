#include <gtest/gtest.h>

#include <filesystem>
#include <fstream>
#include <string>

#include "observability/logging.h"
#include "observability/metrics.h"

namespace {

using neodesk::observability::InitializeLogging;
using neodesk::observability::LoggingOptions;
using neodesk::observability::MetricsRegistry;
using neodesk::observability::RecentLogs;
using neodesk::observability::RedactFields;
using neodesk::observability::ShutdownLogging;

TEST(ObservabilityTest, StructuredLoggingRingBufferAndRedaction) {
  const auto dir = std::filesystem::temp_directory_path() /
                   "neodesk-observability-test";
  std::filesystem::remove_all(dir);
  LoggingOptions options;
  options.process_name = "test-proc";
  options.log_dir = dir.string();
  options.console = false;
  options.json_file = true;
  options.level = neodesk::observability::LogLevel::Info;
  InitializeLogging(options);

  neodesk::observability::Info(
      "session", "session.created", "session created",
      {{"session_id", "sess-1"}, {"host_token", "top-secret"}});
  neodesk::observability::Debug("session", "debug.event", "should be filtered");
  neodesk::observability::FlushLogs();

  const auto recent = RecentLogs(10);
  ASSERT_EQ(recent.size(), 1u);
  const auto parsed = nlohmann::json::parse(recent.back());
  EXPECT_EQ(parsed["process"], "test-proc");
  EXPECT_EQ(parsed["level"], "info");
  EXPECT_EQ(parsed["component"], "session");
  EXPECT_EQ(parsed["event"], "session.created");
  EXPECT_EQ(parsed["fields"]["session_id"], "sess-1");
  EXPECT_EQ(parsed["fields"]["host_token"], "[REDACTED]");

  {
    std::ifstream file(dir / "test-proc.jsonl");
    std::string line;
    ASSERT_TRUE(std::getline(file, line));
    const auto file_json = nlohmann::json::parse(line);
    EXPECT_EQ(file_json["event"], "session.created");
    EXPECT_EQ(file_json["fields"]["host_token"], "[REDACTED]");
  }

  ShutdownLogging();
  std::filesystem::remove_all(dir);
}

TEST(ObservabilityTest, HumanReadableLogFileByDefault) {
  const auto dir = std::filesystem::temp_directory_path() /
                   "neodesk-observability-human-test";
  std::filesystem::remove_all(dir);
  LoggingOptions options;
  options.process_name = "human-proc";
  options.log_dir = dir.string();
  options.console = false;
  InitializeLogging(options);

  neodesk::observability::Info(
      "session", "session.created", "session created",
      {{"session_id", "sess-1"}, {"host_token", "top-secret"}});
  neodesk::observability::FlushLogs();

  {
    std::ifstream file(dir / "human-proc.log");
    std::string line;
    ASSERT_TRUE(std::getline(file, line));
    EXPECT_NE(line.find("[info] [session] session.created: session created"),
              std::string::npos);
    EXPECT_NE(line.find("host_token=[REDACTED]"), std::string::npos);
    EXPECT_EQ(line.find("top-secret"), std::string::npos);
    EXPECT_NE(line.rfind("{", 0), 0u);
  }

  ShutdownLogging();
  std::filesystem::remove_all(dir);
}

TEST(ObservabilityTest, RedactsNestedSensitiveFields) {
  nlohmann::json input = {
      {"session_id", "s1"},
      {"access_token", "abc"},
      {"nested", {{"password", "pw"}, {"normal", "ok"}}},
      {"list", nlohmann::json::array({{{"secret_value", "x"}}})}};
  const auto redacted = RedactFields(input);
  EXPECT_EQ(redacted["session_id"], "s1");
  EXPECT_EQ(redacted["access_token"], "[REDACTED]");
  EXPECT_EQ(redacted["nested"]["password"], "[REDACTED]");
  EXPECT_EQ(redacted["nested"]["normal"], "ok");
  EXPECT_EQ(redacted["list"][0]["secret_value"], "[REDACTED]");
}

TEST(ObservabilityTest, MetricsDetailedGatingAndPercentiles) {
  MetricsRegistry registry;
  registry.IncrementCounter("input.events_received", 3);
  registry.IncrementCounter("input.events_received", 2);
  registry.SetGauge("capture.fps", 30.0);
  EXPECT_EQ(registry.Counter("input.events_received"), 5);
  EXPECT_DOUBLE_EQ(registry.Gauge("capture.fps", 0.0), 30.0);

  // Detailed latency is ignored while disabled.
  registry.ObserveLatency("render.latency_ms", 12.0);
  EXPECT_TRUE(registry.Snapshot()["latencies"].empty());

  EXPECT_TRUE(registry.SetDetailedEnabled(true));
  EXPECT_TRUE(registry.SetDetailedEnabled(true));  // idempotent
  for (int i = 1; i <= 100; ++i) {
    registry.ObserveLatency("render.latency_ms", static_cast<double>(i));
  }
  registry.ObserveLatency("input.inject_latency_ms", 4.5);
  const auto snapshot = registry.Snapshot();
  EXPECT_TRUE(snapshot["detailed_enabled"].get<bool>());
  EXPECT_GT(snapshot["recording_started_at_ms"].get<std::int64_t>(), 0);
  const auto& latency = snapshot["latencies"]["render.latency_ms"];
  EXPECT_EQ(latency["count"], 100);
  EXPECT_DOUBLE_EQ(latency["last"], 100.0);
  EXPECT_DOUBLE_EQ(latency["avg"], 50.5);
  EXPECT_DOUBLE_EQ(latency["min"], 1.0);
  EXPECT_DOUBLE_EQ(latency["max"], 100.0);
  EXPECT_NEAR(latency["p50"].get<double>(), 50.0, 1.0);
  EXPECT_NEAR(latency["p95"].get<double>(), 95.0, 1.0);
  EXPECT_NEAR(latency["p99"].get<double>(), 99.0, 1.0);
  EXPECT_DOUBLE_EQ(snapshot["latencies"]["input.inject_latency_ms"]["last"],
                   4.5);

  // Disabling clears detailed samples; counters/gauges remain.
  EXPECT_FALSE(registry.SetDetailedEnabled(false));
  const auto stopped = registry.Snapshot();
  EXPECT_TRUE(stopped["latencies"].empty());
  EXPECT_EQ(stopped["counters"]["input.events_received"], 5);
  EXPECT_DOUBLE_EQ(stopped["gauges"]["capture.fps"], 30.0);
}

}  // namespace
