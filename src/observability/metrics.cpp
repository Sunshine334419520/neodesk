#include "observability/metrics.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <utility>
#include <vector>

namespace neodesk::observability {
namespace {

constexpr std::size_t kMaxLatencySamples = 1024;

std::int64_t NowEpochMs() {
  return std::chrono::duration_cast<std::chrono::milliseconds>(
             std::chrono::system_clock::now().time_since_epoch())
      .count();
}

double Percentile(std::vector<double> values, double percentile) {
  if (values.empty()) {
    return 0.0;
  }
  std::sort(values.begin(), values.end());
  const double rank = percentile * static_cast<double>(values.size() - 1);
  const auto index = static_cast<std::size_t>(std::llround(rank));
  return values[std::min(index, values.size() - 1)];
}

}  // namespace

void MetricsRegistry::IncrementCounter(std::string_view name,
                                       std::int64_t delta) {
  std::lock_guard<std::mutex> lock(mutex_);
  counters_[std::string(name)] += delta;
}

void MetricsRegistry::SetCounter(std::string_view name, std::int64_t value) {
  std::lock_guard<std::mutex> lock(mutex_);
  counters_[std::string(name)] = value;
}

std::int64_t MetricsRegistry::Counter(std::string_view name) const {
  std::lock_guard<std::mutex> lock(mutex_);
  auto it = counters_.find(name);
  return it == counters_.end() ? 0 : it->second;
}

void MetricsRegistry::SetGauge(std::string_view name, double value) {
  std::lock_guard<std::mutex> lock(mutex_);
  gauges_[std::string(name)] = value;
}

double MetricsRegistry::Gauge(std::string_view name, double fallback) const {
  std::lock_guard<std::mutex> lock(mutex_);
  auto it = gauges_.find(name);
  return it == gauges_.end() ? fallback : it->second;
}

bool MetricsRegistry::SetDetailedEnabled(bool enabled) {
  const bool previous =
      detailed_enabled_.exchange(enabled, std::memory_order_acq_rel);
  if (previous == enabled) {
    return enabled;
  }
  std::lock_guard<std::mutex> lock(mutex_);
  latencies_.clear();
  if (enabled) {
    recording_started_at_ms_.store(NowEpochMs(), std::memory_order_relaxed);
  } else {
    recording_started_at_ms_.store(0, std::memory_order_relaxed);
  }
  return enabled;
}

void MetricsRegistry::ObserveLatency(std::string_view name, double ms) {
  if (!detailed_enabled_.load(std::memory_order_relaxed)) {
    return;
  }
  if (!std::isfinite(ms) || ms < 0.0) {
    ms = 0.0;
  }
  std::lock_guard<std::mutex> lock(mutex_);
  Histogram& histogram = latencies_[std::string(name)];
  histogram.last = ms;
  histogram.sum += ms;
  if (histogram.count == 0) {
    histogram.min = ms;
    histogram.max = ms;
  } else {
    histogram.min = std::min(histogram.min, ms);
    histogram.max = std::max(histogram.max, ms);
  }
  histogram.count++;
  histogram.samples.push_back(ms);
  while (histogram.samples.size() > kMaxLatencySamples) {
    histogram.samples.pop_front();
  }
}

nlohmann::json MetricsRegistry::Snapshot() const {
  std::lock_guard<std::mutex> lock(mutex_);
  nlohmann::json counters = nlohmann::json::object();
  for (const auto& [name, value] : counters_) {
    counters[name] = value;
  }
  nlohmann::json gauges = nlohmann::json::object();
  for (const auto& [name, value] : gauges_) {
    gauges[name] = value;
  }
  nlohmann::json latencies = nlohmann::json::object();
  for (const auto& [name, histogram] : latencies_) {
    const std::vector<double> samples(histogram.samples.begin(),
                                      histogram.samples.end());
    latencies[name] = {
        {"count", histogram.count},
        {"last", histogram.last},
        {"avg", histogram.count > 0
                    ? histogram.sum / static_cast<double>(histogram.count)
                    : 0.0},
        {"min", histogram.min},
        {"max", histogram.max},
        {"p50", Percentile(samples, 0.50)},
        {"p95", Percentile(samples, 0.95)},
        {"p99", Percentile(samples, 0.99)},
    };
  }
  return nlohmann::json{
      {"detailed_enabled",
       detailed_enabled_.load(std::memory_order_relaxed)},
      {"recording_started_at_ms",
       recording_started_at_ms_.load(std::memory_order_relaxed)},
      {"counters", std::move(counters)},
      {"gauges", std::move(gauges)},
      {"latencies", std::move(latencies)},
  };
}

void MetricsRegistry::ResetAll() {
  {
    std::lock_guard<std::mutex> lock(mutex_);
    counters_.clear();
    gauges_.clear();
    latencies_.clear();
  }
  detailed_enabled_.store(false, std::memory_order_relaxed);
  recording_started_at_ms_.store(0, std::memory_order_relaxed);
}

}  // namespace neodesk::observability
