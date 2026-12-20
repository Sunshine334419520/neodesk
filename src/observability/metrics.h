#pragma once

#include <atomic>
#include <cstdint>
#include <deque>
#include <map>
#include <mutex>
#include <string>
#include <string_view>

#include <nlohmann/json.hpp>

namespace neodesk::observability {

// Thread-safe, low-overhead local metrics store.
//
// Counters and gauges are always maintained (always-on). Latency histograms
// and recording history are only collected while detailed recording is enabled
// (diagnostics panel open).
class MetricsRegistry {
 public:
  void IncrementCounter(std::string_view name, std::int64_t delta = 1);
  void SetCounter(std::string_view name, std::int64_t value);
  std::int64_t Counter(std::string_view name) const;

  void SetGauge(std::string_view name, double value);
  double Gauge(std::string_view name, double fallback = 0.0) const;

  // Enabling clears previous detailed samples and starts recording from now;
  // disabling stops and clears detailed samples.
  bool SetDetailedEnabled(bool enabled);
  bool detailed_enabled() const noexcept {
    return detailed_enabled_.load(std::memory_order_relaxed);
  }
  std::int64_t recording_started_at_ms() const noexcept {
    return recording_started_at_ms_.load(std::memory_order_relaxed);
  }

  // Hot-path safe: returns immediately when detailed recording is disabled.
  void ObserveLatency(std::string_view name, double ms);

  nlohmann::json Snapshot() const;
  void ResetAll();

 private:
  struct Histogram {
    std::deque<double> samples;
    double last = 0.0;
    double sum = 0.0;
    double min = 0.0;
    double max = 0.0;
    std::uint64_t count = 0;
  };

  mutable std::mutex mutex_;
  std::map<std::string, std::int64_t, std::less<>> counters_;
  std::map<std::string, double, std::less<>> gauges_;
  std::map<std::string, Histogram, std::less<>> latencies_;
  std::atomic<bool> detailed_enabled_{false};
  std::atomic<std::int64_t> recording_started_at_ms_{0};
};

}  // namespace neodesk::observability
