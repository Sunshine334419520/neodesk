#include "ui/host_ui.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <ctime>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <slint.h>

#include "client/video_presenter.h"
#include "config/config.h"
#include "ipc/client.h"
#include "main_window.h"
#include "platform/input.h"
#include "observability/logging.h"
#include "observability/metrics.h"
#include "platform/video_surface.h"

#if NEODESK_CLIENT_HAVE_RTC
#include "client/controller_session.h"
#endif

#if defined(__APPLE__)
void* NeoSlintAppKitViewRaw(slint::Window* window);
bool NeoSlintConfigureWindow(slint::Window* window, bool dark, bool resizable);
void NeoSlintFocusWindow(slint::Window* window);
bool NeoSlintWindowIsActive(slint::Window* window);
#elif defined(_WIN32)
void* NeoSlintWin32HwndRaw(slint::Window* window);
bool NeoSlintConfigureWindow(slint::Window* window, bool dark, bool resizable);
void NeoSlintFocusWindow(slint::Window* window);
bool NeoSlintWindowIsActive(slint::Window* window);
#endif

namespace neodesk::ui {
namespace {

using neodesk::ipc::IpcClient;
using neodesk::ipc::JsonResult;

// Floating bar overlay hit region (matches the session window layout).

std::string StatusForState(bool connected, const nlohmann::json& state) {
  if (!connected) {
    return "Connecting to hostd...";
  }
  if (!state.is_object()) {
    return "Connected to hostd";
  }
  const bool enabled = state.value("enabled", false);
  const std::string lease_state = state.value("lease_state", "idle");
  const std::string holder = state.value("lease_holder", "");
  const std::string session_state = state.value("session_state", "idle");
  const std::string pairing_code = state.value("pairing_code", "");
  const std::string signaling_state = state.value("signaling_state", "");
  std::string capture_state = "disabled";
  if (state.contains("capture") && state["capture"].is_object()) {
    capture_state = state["capture"].value("state", "disabled");
  }
  if (!enabled) {
    return "Hosting disabled";
  }
  if (lease_state == "pending") {
    return "Incoming control request";
  }
  if (lease_state == "granted") {
    return holder.empty() ? "Remote control active"
                          : ("Remote control active — " + holder);
  }
  if (signaling_state == "error") {
    return "Hosting enabled — signaling unavailable";
  }
  if (session_state == "connecting") {
    return "Controller connecting";
  }
  if (session_state == "connected") {
    return "Controller connected";
  }
  if (session_state == "pairing" && pairing_code.empty()) {
    return "Preparing a new pairing code";
  }
  if (session_state == "pairing") {
    return "Waiting for a controller to pair";
  }
  if (session_state == "error") {
    return "Reconnecting pairing session";
  }
  if (capture_state == "permission_denied") {
    return "Hosting enabled — Screen Recording permission required";
  }
  if (capture_state == "failed") {
    return "Hosting enabled — screen capture failed";
  }
  if (capture_state == "running") {
    return "Hosting enabled — capturing screen";
  }
  return "Hosting enabled — waiting for connections";
}

void ApplyStateJson(MainWindow& window, const nlohmann::json& state,
                    bool clear_error) {
  const bool enabled = state.value("enabled", false);
  const std::string lease_state = state.value("lease_state", "idle");
  const std::string session_id = state.value("session_id", "");
  window.set_host_enabled(enabled);
  window.set_has_session(!session_id.empty());
  window.set_pending_request(lease_state == "pending");
  window.set_control_granted(lease_state == "granted");
  window.set_session_id(slint::SharedString(session_id));
  window.set_pending_requester(
      slint::SharedString(state.value("pending_requester", "")));
  window.set_lease_state(slint::SharedString(lease_state));
  window.set_lease_holder(
      slint::SharedString(state.value("lease_holder", "")));
  window.set_pairing_code(
      slint::SharedString(state.value("pairing_code", "")));
  window.set_host_session_state(
      slint::SharedString(state.value("session_state", "idle")));
  window.set_input_state(
      slint::SharedString(state.value("input_state", "disabled")));
  const int participants = state.value("participants", 0);
  window.set_participant_count(participants);
  std::string peer_summary = "Waiting for connections";
  if (participants == 1) {
    peer_summary = "1 participant connected · View-only";
  } else if (participants > 1) {
    peer_summary =
        std::to_string(participants) + " participants connected · View-only";
  }
  window.set_peer_summary(slint::SharedString(peer_summary));
  bool screen_denied = false;
  bool input_denied = false;
  if (state.is_object() && state.contains("permissions") &&
      state["permissions"].is_object()) {
    const auto& permissions = state["permissions"];
    screen_denied = permissions.value("screen_capture", "") == "denied";
    input_denied = permissions.value("input_injection", "") == "denied";
  }
  std::string permission_warning;
  if (enabled && (screen_denied || input_denied)) {
    if (screen_denied && input_denied) {
      permission_warning =
          "Screen Recording and Accessibility permissions required — open Settings";
    } else if (screen_denied) {
      permission_warning =
          "Screen Recording permission required — open Settings";
    } else {
      permission_warning =
          "Accessibility permission required — open Settings";
    }
  }
  window.set_permission_warning(slint::SharedString(permission_warning));
  std::string capture_state = "disabled";
  if (state.is_object() && state.contains("capture") &&
      state["capture"].is_object()) {
    capture_state = state["capture"].value("state", "disabled");
  }
  window.set_capture_state(slint::SharedString(capture_state));
  window.set_status_message(
      slint::SharedString(StatusForState(window.get_connected(), state)));
  if (clear_error) {
    const std::string state_error = state.value("error", "");
    window.set_error_message(slint::SharedString(state_error));
  }
}

void ApplySessionJson(SessionWindow& window, const nlohmann::json& state) {
  const bool joined = state.value("joined", false);
  const std::string session_state = state.value("session_state", "idle");
  const std::string control_state = state.value("control_state", "idle");
  window.set_joined(joined);
  window.set_session_id(
      slint::SharedString(state.value("session_id", "")));
  window.set_host_id(slint::SharedString(state.value("host_id", "")));
  window.set_host_name(
      slint::SharedString(state.value("host_name", "")));
  window.set_session_state(slint::SharedString(session_state));
  window.set_control_state(slint::SharedString(control_state));
  window.set_control_ready(state.value("control_ready", false));
  window.set_video_mode(
      slint::SharedString(state.value("video_mode", "auto")));
  window.set_error(slint::SharedString(state.value("error", "")));
  if (!joined || session_state != "connected") {
    window.set_video_active(false);
  }
}

void ApplySettingsJson(SettingsWindow& window, const nlohmann::json& state) {
  const bool enabled = state.value("enabled", false);
  window.set_host_enabled(enabled);
  std::string capture_state = "disabled";
  std::string input_state = state.value("input_state", "disabled");
  std::string session_state = state.value("session_state", "idle");
  std::string session_id = state.value("session_id", "");
  std::string pairing_code = state.value("pairing_code", "");
  std::string lease_state = state.value("lease_state", "idle");
  std::string lease_holder = state.value("lease_holder", "");
  std::string error = state.value("error", "");
  nlohmann::json capture = nlohmann::json::object();
  if (state.is_object() && state.contains("capture") &&
      state["capture"].is_object()) {
    capture = state["capture"];
    capture_state = capture.value("state", "disabled");
  }
  auto number = [&capture](const char* key) -> std::uint64_t {
    auto it = capture.find(key);
    if (it != capture.end() && it->is_number_unsigned()) {
      return it->get<std::uint64_t>();
    }
    if (it != capture.end() && it->is_number_integer()) {
      const auto value = it->get<std::int64_t>();
      return value > 0 ? static_cast<std::uint64_t>(value) : 0;
    }
    return 0;
  };
  std::string capture_summary = capture_state;
  const auto width = number("width");
  const auto height = number("height");
  if (width > 0 && height > 0) {
    capture_summary += " · " + std::to_string(width) + "×" +
                       std::to_string(height);
  }
  std::string frames =
      std::to_string(number("captured_frames")) + " captured · " +
      std::to_string(number("delivered_frames")) + " delivered · " +
      std::to_string(number("pushed_frames")) + " pushed";
  const auto replaced = number("replaced_frames");
  const auto dropped = number("dropped_frames");
  if (replaced > 0 || dropped > 0) {
    frames += " · " + std::to_string(replaced) + " replaced · " +
              std::to_string(dropped) + " dropped";
  }
  std::string lease_summary = lease_state;
  if (!lease_holder.empty()) {
    lease_summary += " · " + lease_holder;
  }
  bool screen_granted = false;
  bool input_granted = input_state == "ready";
  if (state.is_object() && state.contains("permissions") &&
      state["permissions"].is_object()) {
    const auto& permissions = state["permissions"];
    screen_granted = permissions.value("screen_capture", "") == "granted";
    input_granted = permissions.value("input_injection", "") == "granted";
  }
  window.set_capture_state(slint::SharedString(capture_state));
  window.set_input_state(slint::SharedString(input_state));
  window.set_screen_permission_granted(screen_granted);
  window.set_input_permission_granted(input_granted);
  std::string diag_device = state.value("host_name", "");
  const std::string diag_host_id = state.value("host_id", "");
  if (!diag_host_id.empty()) {
    if (!diag_device.empty()) {
      diag_device += " · ";
    }
    diag_device += diag_host_id;
  }
  window.set_diag_device(
      slint::SharedString(diag_device.empty() ? "—" : diag_device));
  window.set_diag_session_state(slint::SharedString(session_state));
  window.set_diag_session_id(
      slint::SharedString(session_id.empty() ? "—" : session_id));
  window.set_diag_pairing_code(
      slint::SharedString(pairing_code.empty() ? "—" : pairing_code));
  window.set_diag_capture(slint::SharedString(capture_summary));
  window.set_diag_frames(slint::SharedString(frames));
  window.set_diag_input(slint::SharedString(input_state));
  window.set_diag_lease(slint::SharedString(lease_summary));
  window.set_diag_error(slint::SharedString(error));
  bool hardware_encoder = true;
  if (state.is_object() && state.contains("video") &&
      state["video"].is_object()) {
    hardware_encoder = state["video"].value("hardware_encoder", true);
  }
  window.set_hardware_encoder(hardware_encoder);
}

std::int64_t JsonInt64(const nlohmann::json& object, const char* key) {
  if (!object.is_object() || !object.contains(key)) {
    return 0;
  }
  const auto& value = object[key];
  if (value.is_number_unsigned()) {
    return static_cast<std::int64_t>(value.get<std::uint64_t>());
  }
  if (value.is_number_integer()) {
    return value.get<std::int64_t>();
  }
  return 0;
}

std::string FormatClockFromEpochMs(std::int64_t epoch_ms) {
  if (epoch_ms <= 0) {
    return "—";
  }
  const std::time_t seconds = static_cast<std::time_t>(epoch_ms / 1000);
  std::tm tm{};
#if defined(_WIN32)
  localtime_s(&tm, &seconds);
#else
  localtime_r(&seconds, &tm);
#endif
  char buffer[32];
  std::strftime(buffer, sizeof(buffer), "%H:%M:%S", &tm);
  return buffer;
}

std::string FormatNowClock() {
  const auto now = std::chrono::system_clock::now();
  const std::int64_t ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                              now.time_since_epoch())
                              .count();
  return FormatClockFromEpochMs(ms);
}

std::string FormatMetricNumber(double value, int precision = 1) {
  char buffer[64];
  std::snprintf(buffer, sizeof(buffer), "%.*f", precision, value);
  return buffer;
}

class MetricsLookup {
 public:
  MetricsLookup(const nlohmann::json& primary,
                const nlohmann::json* secondary = nullptr)
      : primary_(primary), secondary_(secondary) {}

  std::optional<double> Counter(const char* name) const {
    return Lookup("counters", name);
  }
  std::optional<double> Gauge(const char* name) const {
    return Lookup("gauges", name);
  }
  std::optional<double> P95(const char* name) const {
    for (const auto* source : Sources()) {
      if (!source || !source->is_object()) {
        continue;
      }
      const auto latencies = source->find("latencies");
      if (latencies == source->end() || !latencies->is_object()) {
        continue;
      }
      const auto item = latencies->find(name);
      if (item == latencies->end() || !item->is_object()) {
        continue;
      }
      const auto p95 = item->find("p95");
      if (p95 != item->end() && p95->is_number()) {
        return p95->get<double>();
      }
    }
    return std::nullopt;
  }
  double CounterOr(const char* name, double fallback = 0.0) const {
    const auto value = Counter(name);
    return value ? *value : fallback;
  }

 private:
  std::vector<const nlohmann::json*> Sources() const {
    std::vector<const nlohmann::json*> sources{&primary_};
    if (secondary_) {
      sources.push_back(secondary_);
    }
    return sources;
  }
  std::optional<double> Lookup(const char* section, const char* name) const {
    for (const auto* source : Sources()) {
      if (!source || !source->is_object()) {
        continue;
      }
      const auto it = source->find(section);
      if (it == source->end() || !it->is_object()) {
        continue;
      }
      const auto value = it->find(name);
      if (value != it->end() && value->is_number()) {
        return value->get<double>();
      }
    }
    return std::nullopt;
  }

  const nlohmann::json& primary_;
  const nlohmann::json* secondary_ = nullptr;
};

std::string FormatLatencyPart(const MetricsLookup& metrics, const char* name,
                              const char* label) {
  const auto p95 = metrics.P95(name);
  if (!p95) {
    return {};
  }
  return std::string(label) + " p95 " + FormatMetricNumber(*p95) + " ms";
}

std::string JoinParts(const std::vector<std::string>& parts) {
  std::string out;
  for (const auto& part : parts) {
    if (part.empty()) {
      continue;
    }
    if (!out.empty()) {
      out += " · ";
    }
    out += part;
  }
  return out.empty() ? "—" : out;
}

void ApplyHostDiagnostics(DiagnosticsWindow& window,
                          const nlohmann::json& snapshot) {
  const nlohmann::json metrics =
      snapshot.value("metrics", nlohmann::json::object());
  const nlohmann::json state =
      snapshot.value("state", nlohmann::json::object());
  const MetricsLookup lookup(metrics);
  window.set_is_host(true);
  window.set_recording(snapshot.value("recording", false));
  window.set_recording_since(slint::SharedString(FormatClockFromEpochMs(
      JsonInt64(snapshot, "recording_started_at_ms"))));
  window.set_updated_at(slint::SharedString(FormatNowClock()));
  window.set_error_message(
      slint::SharedString(state.value("error", "")));

  std::string session =
      state.value("session_state", "idle") + " · " +
      std::to_string(JsonInt64(state, "participants")) + " participant(s)";
  const std::string input_state = state.value("input_state", "disabled");
  if (input_state != "disabled") {
    session += " · input " + input_state;
  }
  window.set_host_session(slint::SharedString(session));

  const auto permissions = state.value("permissions", nlohmann::json::object());
  window.set_host_permissions(slint::SharedString(
      "screen: " + permissions.value("screen_capture", "unknown") +
      " · input: " + permissions.value("input_injection", "unknown")));

  {
    std::vector<std::string> parts;
    parts.push_back(state.value("capture_state", "disabled"));
    const auto width = lookup.Gauge("capture.width");
    const auto height = lookup.Gauge("capture.height");
    if (width && height && *width > 0 && *height > 0) {
      parts.push_back(FormatMetricNumber(*width, 0) + "×" +
                      FormatMetricNumber(*height, 0));
    }
    if (const auto fps = lookup.Gauge("capture.fps")) {
      parts.push_back(FormatMetricNumber(*fps) + " fps");
    }
    parts.push_back("captured " +
                    FormatMetricNumber(
                        lookup.CounterOr("capture.captured_frames"), 0) +
                    " / delivered " +
                    FormatMetricNumber(
                        lookup.CounterOr("capture.delivered_frames"), 0) +
                    " / dropped " +
                    FormatMetricNumber(
                        lookup.CounterOr("capture.dropped_frames"), 0));
    window.set_host_capture(slint::SharedString(JoinParts(parts)));
  }

  {
    std::vector<std::string> parts;
    parts.push_back("pushed " +
                    FormatMetricNumber(lookup.CounterOr("scheduler.pushed"), 0));
    parts.push_back("replaced " +
                    FormatMetricNumber(lookup.CounterOr("scheduler.replaced"), 0));
    parts.push_back("dropped " +
                    FormatMetricNumber(lookup.CounterOr("scheduler.dropped"), 0));
    parts.push_back(
        FormatLatencyPart(lookup, "scheduler.latency_ms", "wait"));
    window.set_host_scheduler(slint::SharedString(JoinParts(parts)));
  }

  {
    std::vector<std::string> parts;
    if (const auto fps = lookup.Gauge("encode.fps")) {
      parts.push_back(FormatMetricNumber(*fps) + " fps");
    }
    if (const auto bitrate = lookup.Gauge("encode.bitrate_kbps")) {
      parts.push_back(FormatMetricNumber(*bitrate, 0) + " kbps");
    }
    if (const auto duration = lookup.Gauge("encode.duration_ms")) {
      parts.push_back("encode " + FormatMetricNumber(*duration) + " ms");
    }
    if (lookup.Counter("encode.frames_encoded")) {
      parts.push_back("encoded " +
                      FormatMetricNumber(
                          lookup.CounterOr("encode.frames_encoded"), 0) +
                      " / key " +
                      FormatMetricNumber(
                          lookup.CounterOr("encode.key_frames"), 0));
    }
    if (const auto w = lookup.Gauge("encode.frame_width")) {
      if (const auto h = lookup.Gauge("encode.frame_height")) {
        if (*w > 0 && *h > 0) {
          parts.push_back(FormatMetricNumber(*w, 0) + "×" +
                          FormatMetricNumber(*h, 0));
        }
      }
    }
    window.set_host_encode(
        slint::SharedString(parts.empty() ? "—" : JoinParts(parts)));
  }

  {
    std::vector<std::string> parts;
    if (const auto rtt = lookup.Gauge("webrtc.rtt_ms")) {
      parts.push_back("RTT " + FormatMetricNumber(*rtt) + " ms");
    }
    if (const auto loss = lookup.Gauge("webrtc.packet_loss_percent")) {
      parts.push_back("loss " + FormatMetricNumber(*loss) + "%");
    }
    if (const auto bitrate = lookup.Gauge("webrtc.send_bitrate_kbps")) {
      parts.push_back("send " + FormatMetricNumber(*bitrate, 0) + " kbps");
    }
    if (const auto avail = lookup.Gauge("webrtc.available_send_bitrate_kbps")) {
      parts.push_back("avail " + FormatMetricNumber(*avail, 0) + " kbps");
    }
    if (lookup.Counter("webrtc.nack_count")) {
      parts.push_back("NACK " +
                      FormatMetricNumber(
                          lookup.CounterOr("webrtc.nack_count"), 0));
    }
    if (lookup.Counter("webrtc.pli_count")) {
      parts.push_back("PLI " +
                      FormatMetricNumber(
                          lookup.CounterOr("webrtc.pli_count"), 0));
    }
    window.set_host_network(
        slint::SharedString(parts.empty() ? "—" : JoinParts(parts)));
  }

  {
    std::vector<std::string> parts;
    parts.push_back("received " +
                    FormatMetricNumber(
                        lookup.CounterOr("input.events_received"), 0));
    parts.push_back("injected " +
                    FormatMetricNumber(
                        lookup.CounterOr("input.events_injected"), 0));
    parts.push_back("rejected " +
                    FormatMetricNumber(
                        lookup.CounterOr("input.rejected_no_lease"), 0));
    parts.push_back("failed " +
                    FormatMetricNumber(
                        lookup.CounterOr("input.injection_failures"), 0));
    parts.push_back(
        FormatLatencyPart(lookup, "input.inject_latency_ms", "inject"));
    window.set_host_input(slint::SharedString(JoinParts(parts)));
  }

  {
    std::vector<std::string> parts;
    parts.push_back(state.value("lease_state", "idle"));
    const std::string holder = state.value("lease_holder", "");
    if (!holder.empty()) {
      parts.push_back("holder " + holder);
    }
    const std::string requester = state.value("pending_requester", "");
    if (!requester.empty()) {
      parts.push_back("requester " + requester);
    }
    parts.push_back("req " +
                    FormatMetricNumber(lookup.CounterOr("lease.requests"), 0) +
                    " / grant " +
                    FormatMetricNumber(lookup.CounterOr("lease.grants"), 0) +
                    " / deny " +
                    FormatMetricNumber(lookup.CounterOr("lease.denies"), 0) +
                    " / revoke " +
                    FormatMetricNumber(lookup.CounterOr("lease.revokes"), 0));
    if (const auto p95 = lookup.P95("lease.pending_ms")) {
      parts.push_back("pending p95 " + FormatMetricNumber(*p95) + " ms");
    }
    if (const auto p95 = lookup.P95("lease.hold_ms")) {
      parts.push_back("hold p95 " + FormatMetricNumber(*p95) + " ms");
    }
    window.set_host_lease(slint::SharedString(JoinParts(parts)));
  }

  {
    std::vector<std::string> parts;
    parts.push_back(
        FormatLatencyPart(lookup, "latency.capture_to_submit_ms", "capture"));
    parts.push_back(FormatLatencyPart(lookup, "scheduler.latency_ms", "sched"));
    parts.push_back(
        FormatLatencyPart(lookup, "input.inject_latency_ms", "inject"));
    const std::string joined = JoinParts(parts);
    window.set_host_latency(slint::SharedString(
        joined == "—"
            ? "No detailed latency samples yet (recording starts when this "
              "window opens)"
            : joined));
  }
}

void ApplyControllerDiagnostics(DiagnosticsWindow& window,
                                const nlohmann::json& session_snapshot,
                                const nlohmann::json& ui_metrics) {
  const nlohmann::json session_metrics =
      session_snapshot.value("metrics", nlohmann::json::object());
  const nlohmann::json state =
      session_snapshot.value("state", nlohmann::json::object());
  const MetricsLookup lookup(session_metrics, &ui_metrics);
  const bool recording =
      session_snapshot.value("recording", false) ||
      ui_metrics.value("detailed_enabled", false);
  const std::int64_t started =
      JsonInt64(session_metrics, "recording_started_at_ms") != 0
          ? JsonInt64(session_metrics, "recording_started_at_ms")
          : JsonInt64(ui_metrics, "recording_started_at_ms");
  window.set_is_host(false);
  window.set_recording(recording);
  window.set_recording_since(
      slint::SharedString(FormatClockFromEpochMs(started)));
  window.set_updated_at(slint::SharedString(FormatNowClock()));
  window.set_error_message(slint::SharedString(state.value("error", "")));

  window.set_ctrl_session(slint::SharedString(
      state.value("session_state", "idle") + " · control " +
      state.value("control_state", "idle") + " · mode " +
      state.value("video_mode", "auto")));

  {
    std::vector<std::string> parts;
    const auto width = lookup.Gauge("video.width");
    const auto height = lookup.Gauge("video.height");
    if (width && height && *width > 0 && *height > 0) {
      parts.push_back(FormatMetricNumber(*width, 0) + "×" +
                      FormatMetricNumber(*height, 0));
    }
    if (const auto fps = lookup.Gauge("video.received_fps")) {
      parts.push_back("recv " + FormatMetricNumber(*fps) + " fps");
    }
    if (const auto fps = lookup.Gauge("video.decoded_fps")) {
      parts.push_back("decoded " + FormatMetricNumber(*fps) + " fps");
    }
    if (const auto bitrate = lookup.Gauge("video.receive_bitrate_kbps")) {
      parts.push_back(FormatMetricNumber(*bitrate, 0) + " kbps");
    }
    window.set_ctrl_video(
        slint::SharedString(parts.empty() ? "—" : JoinParts(parts)));
  }

  {
    std::vector<std::string> parts;
    parts.push_back("submitted " +
                    FormatMetricNumber(
                        lookup.CounterOr("render.submitted_frames"), 0));
    parts.push_back("rendered " +
                    FormatMetricNumber(
                        lookup.CounterOr("render.rendered_frames"), 0));
    parts.push_back("dropped " +
                    FormatMetricNumber(
                        lookup.CounterOr("render.dropped_frames"), 0));
    parts.push_back("skipped " +
                    FormatMetricNumber(
                        lookup.CounterOr("render.skipped_invisible_frames"), 0));
    parts.push_back("timeouts " +
                    FormatMetricNumber(
                        lookup.CounterOr("render.drawable_timeout_frames"), 0));
    if (const auto fps = lookup.Gauge("render.fps")) {
      parts.push_back(FormatMetricNumber(*fps) + " fps");
    }
    window.set_ctrl_render(slint::SharedString(JoinParts(parts)));
  }

  {
    std::vector<std::string> parts;
    if (const auto rtt = lookup.Gauge("network.rtt_ms")) {
      parts.push_back("RTT " + FormatMetricNumber(*rtt) + " ms");
    }
    if (const auto jitter = lookup.Gauge("network.jitter_ms")) {
      parts.push_back("jitter " + FormatMetricNumber(*jitter) + " ms");
    }
    if (const auto loss = lookup.Gauge("network.packet_loss_percent")) {
      parts.push_back("loss " + FormatMetricNumber(*loss) + "%");
    }
    if (const auto bitrate = lookup.Gauge("video.receive_bitrate_kbps")) {
      parts.push_back("bitrate " + FormatMetricNumber(*bitrate, 0) + " kbps");
    }
    window.set_ctrl_network(slint::SharedString(
        parts.empty() ? "Collecting WebRTC stats..." : JoinParts(parts)));
  }

  {
    std::vector<std::string> parts;
    parts.push_back("decoded " +
                    FormatMetricNumber(
                        lookup.CounterOr("network.frames_decoded"), 0));
    parts.push_back("dropped " +
                    FormatMetricNumber(
                        lookup.CounterOr("network.frames_dropped"), 0));
    parts.push_back("lost " +
                    FormatMetricNumber(
                        lookup.CounterOr("network.packets_lost"), 0));
    parts.push_back("NACK " +
                    FormatMetricNumber(
                        lookup.CounterOr("network.nack_count"), 0));
    parts.push_back("PLI " +
                    FormatMetricNumber(
                        lookup.CounterOr("network.pli_count"), 0));
    if (const auto decode_time = lookup.Gauge("decode.total_time_ms")) {
      parts.push_back("total decode " +
                      FormatMetricNumber(*decode_time) + " ms");
    }
    window.set_ctrl_decode(slint::SharedString(JoinParts(parts)));
  }

  {
    std::vector<std::string> parts;
    parts.push_back(
        FormatLatencyPart(lookup, "latency.end_to_end_ms", "end-to-end"));
    parts.push_back(FormatLatencyPart(lookup, "latency.render_ms", "render"));
    const std::string joined = JoinParts(parts);
    window.set_ctrl_latency(slint::SharedString(
        joined == "—"
            ? "No detailed latency samples yet (recording starts when this "
              "window opens)"
            : joined));
  }

  {
    auto p95_short = [&lookup](const char* name, const char* label) {
      const auto p95 = lookup.P95(name);
      if (!p95) {
        return std::string{};
      }
      return std::string(label) + " " + FormatMetricNumber(*p95);
    };
    std::vector<std::string> parts;
    parts.push_back(p95_short("latency.capture_to_receive_ms", "cap→recv"));
    parts.push_back(p95_short("latency.receive_to_decode_ms", "recv→dec"));
    parts.push_back(p95_short("latency.decode_ms", "decode"));
    parts.push_back(p95_short("latency.decode_to_submit_ms", "dec→sub"));
    parts.push_back(p95_short("latency.render_ms", "render"));
    const std::string joined = JoinParts(parts);
    window.set_ctrl_breakdown(slint::SharedString(
        joined == "—" ? "Waiting for captured frame timing..."
                      : ("p95 ms · " + joined)));
  }

  {
    std::vector<std::string> parts;
    parts.push_back("captured " +
                    FormatMetricNumber(
                        lookup.CounterOr("input.events_captured"), 0));
    parts.push_back("sent " +
                    FormatMetricNumber(
                        lookup.CounterOr("input.events_sent"), 0));
    parts.push_back("failed " +
                    FormatMetricNumber(
                        lookup.CounterOr("input.send_failures"), 0));
    parts.push_back(
        FormatLatencyPart(lookup, "input.capture_to_send_ms", "capture→send"));
    window.set_ctrl_input(slint::SharedString(JoinParts(parts)));
  }
}

void UpdateMainSessionSummary(MainWindow& window,
                              const nlohmann::json& snapshot) {
  if (!window.get_session_open()) {
    return;
  }
  const std::string host = snapshot.value("host_name", "");
  const std::string host_id = snapshot.value("host_id", "");
  const std::string state = snapshot.value("session_state", "");
  const std::string control = snapshot.value("control_state", "idle");
  std::string summary = !host.empty()
                            ? host
                            : (!host_id.empty() ? host_id : "Remote session");
  if (!state.empty()) {
    summary += " · " + state;
  }
  if (!control.empty() && control != "idle") {
    summary += " · control " + control;
  }
  window.set_session_summary(slint::SharedString(summary));
}

struct VideoRectD {
  double x = 0.0;
  double y = 0.0;
  double width = 0.0;
  double height = 0.0;
};

VideoRectD ComputeVideoContentRect(double window_w, double window_h,
                                   int frame_w, int frame_h,
                                   const platform::VideoSurfaceConfig& config) {
  const double left = std::max(0.0, static_cast<double>(config.left_inset_logical));
  const double top = std::max(0.0, static_cast<double>(config.top_inset_logical));
  const double right = std::max(0.0, static_cast<double>(config.right_inset_logical));
  const double bottom = std::max(0.0, static_cast<double>(config.bottom_inset_logical));
  const double avail_w = std::max(0.0, window_w - left - right);
  const double avail_h = std::max(0.0, window_h - top - bottom);
  if (avail_w <= 0.0 || avail_h <= 0.0) {
    return VideoRectD{left, top, avail_w, avail_h};
  }
  if (frame_w <= 0 || frame_h <= 0) {
    return VideoRectD{left, top, avail_w, avail_h};
  }
  const double fw = static_cast<double>(frame_w);
  const double fh = static_cast<double>(frame_h);
  switch (config.fit) {
    case platform::VideoFit::Fill:
      return VideoRectD{left, top, avail_w, avail_h};
    case platform::VideoFit::Cover: {
      const double scale = std::max(avail_w / fw, avail_h / fh);
      const double w = fw * scale;
      const double h = fh * scale;
      return VideoRectD{left + (avail_w - w) * 0.5,
                        top + (avail_h - h) * 0.5, w, h};
    }
    case platform::VideoFit::Contain:
    default: {
      const double scale = std::min(avail_w / fw, avail_h / fh);
      const double w = fw * scale;
      const double h = fh * scale;
      return VideoRectD{left + (avail_w - w) * 0.5,
                        top + (avail_h - h) * 0.5, w, h};
    }
  }
}

std::string Trim(std::string value) {
  while (!value.empty() &&
         (value.back() == ' ' || value.back() == '\t' ||
          value.back() == '\n' || value.back() == '\r')) {
    value.pop_back();
  }
  std::size_t start = 0;
  while (start < value.size() &&
         (value[start] == ' ' || value[start] == '\t')) {
    ++start;
  }
  return value.substr(start);
}

#if NEODESK_CLIENT_HAVE_RTC
struct ControllerHolder {
  std::mutex mutex;
  std::shared_ptr<client::ControllerSession> session;
};
#endif

}  // namespace

struct HostUi::Impl {
  Impl(Options opts, slint::ComponentHandle<MainWindow> win)
      : options(std::move(opts)), window(std::move(win)) {}

  struct SessionUi {
    explicit SessionUi(slint::ComponentHandle<SessionWindow> win)
        : window(std::move(win)) {}

    void UpdateCursorOverlay() {
      const auto physical = window->window().size();
      float scale = window->window().scale_factor();
      if (!(scale > 0.0f)) {
        scale = 1.0f;
      }
      const double window_w =
          physical.width > 0 ? static_cast<double>(physical.width) / scale
                             : 1.0;
      const double window_h =
          physical.height > 0 ? static_cast<double>(physical.height) / scale
                              : 1.0;
      int frame_w = video_width;
      int frame_h = video_height;
      if (frame_w <= 0 || frame_h <= 0) {
        frame_w = cursor_display_width;
        frame_h = cursor_display_height;
      }
      const VideoRectD content =
          ComputeVideoContentRect(window_w, window_h, frame_w, frame_h,
                                  video_config);
      const bool hide_local =
          window->get_video_active() &&
          (relative_mouse ||
           (cursor_mode_known && video_active_for_cursor &&
            (!cursor_separate || cursor_shape_valid)));
      window->set_hide_local_cursor(hide_local);
      window->set_relative_mouse(relative_mouse);

      bool show = false;
      double draw_x = 0.0;
      double draw_y = 0.0;
      double draw_w = 0.0;
      double draw_h = 0.0;
      if (cursor_mode_known && cursor_separate && cursor_visible &&
          cursor_shape_valid && cursor_display_width > 0 &&
          cursor_display_height > 0 &&
          cursor_shape_id == cursor_state_shape_id && content.width > 0.0 &&
          content.height > 0.0) {
        const double sx =
            content.width / static_cast<double>(cursor_display_width);
        const double sy =
            content.height / static_cast<double>(cursor_display_height);
        draw_x = content.x + static_cast<double>(cursor_x) * sx;
        draw_y = content.y + static_cast<double>(cursor_y) * sy;
        draw_w = static_cast<double>(cursor_shape_width) * sx;
        draw_h = static_cast<double>(cursor_shape_height) * sy;
        show = draw_w > 0.0 && draw_h > 0.0;
      }
      if (show) {
        window->set_remote_cursor_x(static_cast<float>(draw_x));
        window->set_remote_cursor_y(static_cast<float>(draw_y));
        window->set_remote_cursor_width(static_cast<float>(draw_w));
        window->set_remote_cursor_height(static_cast<float>(draw_h));
        window->set_remote_cursor_image(cursor_image);
      }
      window->set_remote_cursor_visible(show);
    }

    VideoRectD ContentRect(double window_w, double window_h) const {
      int frame_w = video_width;
      int frame_h = video_height;
      if (frame_w <= 0 || frame_h <= 0) {
        frame_w = cursor_display_width;
        frame_h = cursor_display_height;
      }
      return ComputeVideoContentRect(window_w, window_h, frame_w, frame_h,
                                     video_config);
    }

    void ResetCursorState() {
      cursor_mode_known = false;
      cursor_separate = false;
      cursor_visible = false;
      cursor_x = 0;
      cursor_y = 0;
      cursor_display_width = 0;
      cursor_display_height = 0;
      cursor_state_shape_id = 0;
      cursor_shape_valid = false;
      cursor_shape_id = 0;
      cursor_shape_width = 0;
      cursor_shape_height = 0;
      cursor_shape_hotspot_x = 0;
      cursor_shape_hotspot_y = 0;
      cursor_image = slint::Image();
      window->set_remote_cursor_visible(false);
      window->set_hide_local_cursor(false);
    }

    void ApplyCursorState(bool mode_known, bool separate, bool visible,
                          int x, int y, int display_width, int display_height,
                          std::uint64_t shape_id) {
      cursor_mode_known = mode_known;
      cursor_separate = separate;
      cursor_visible = visible;
      cursor_x = x;
      cursor_y = y;
      cursor_display_width = display_width;
      cursor_display_height = display_height;
      cursor_state_shape_id = shape_id;
      UpdateCursorOverlay();
    }

    void ApplyCursorShape(std::uint64_t id, int width, int height,
                          int hotspot_x, int hotspot_y,
                          const std::vector<std::uint8_t>& bgra) {
      if (width <= 0 || height <= 0 || width > 128 || height > 128 ||
          bgra.size() < static_cast<size_t>(width) * height * 4) {
        return;
      }
      slint::SharedPixelBuffer<slint::Rgba8Pixel> buffer(
          static_cast<std::uint32_t>(width),
          static_cast<std::uint32_t>(height));
      auto* dst = buffer.begin();
      for (size_t i = 0; i < static_cast<size_t>(width) * height; ++i) {
        const std::uint8_t b = bgra[i * 4 + 0];
        const std::uint8_t g = bgra[i * 4 + 1];
        const std::uint8_t r = bgra[i * 4 + 2];
        const std::uint8_t a = bgra[i * 4 + 3];
        dst[i].r = r;
        dst[i].g = g;
        dst[i].b = b;
        dst[i].a = a;
      }
      cursor_image = slint::Image(std::move(buffer));
      cursor_shape_valid = true;
      cursor_shape_id = id;
      cursor_shape_width = width;
      cursor_shape_height = height;
      cursor_shape_hotspot_x = hotspot_x;
      cursor_shape_hotspot_y = hotspot_y;
      window->set_remote_cursor_image(cursor_image);
      UpdateCursorOverlay();
    }

    slint::ComponentHandle<SessionWindow> window;
    std::unique_ptr<platform::VideoSurface> video_surface;
    std::unique_ptr<client::VideoSurfaceSink> video_sink;
    std::shared_ptr<std::atomic<bool>> close_requested =
        std::make_shared<std::atomic<bool>>(false);
    std::string server_url;
    std::string pairing_code;
    bool video_attached = false;
    bool configured = false;

    platform::VideoSurfaceConfig video_config;
    int video_width = 0;
    int video_height = 0;
    bool video_active_for_cursor = false;
    bool relative_mouse = false;
    bool cursor_mode_known = false;
    bool cursor_separate = false;
    bool cursor_visible = false;
    int cursor_x = 0;
    int cursor_y = 0;
    int cursor_display_width = 0;
    int cursor_display_height = 0;
    std::uint64_t cursor_state_shape_id = 0;
    bool cursor_shape_valid = false;
    std::uint64_t cursor_shape_id = 0;
    int cursor_shape_width = 0;
    int cursor_shape_height = 0;
    int cursor_shape_hotspot_x = 0;
    int cursor_shape_hotspot_y = 0;
    slint::Image cursor_image;
  };

  Options options;
  slint::ComponentHandle<MainWindow> window;
  slint::ComponentWeakHandle<MainWindow> weak_window;
  std::unique_ptr<IpcClient> client;

  slint::Timer ui_timer;
  bool stopped = false;
  bool main_window_configured = false;
  bool capture_permission_requested_ = false;
  bool hardware_decoder_ = true;
  std::string config_path_;
  config::AppConfig config_;
  config::NetworkConfig network_config_;
  std::string config_load_error_;
  int settings_refresh_ticks_ = 0;
  bool first_frame_logged_ = false;
  std::chrono::steady_clock::time_point last_fps_sample_{};
  std::uint64_t last_fps_frames_ = 0;

  struct SettingsUi {
    explicit SettingsUi(slint::ComponentHandle<SettingsWindow> win)
        : window(std::move(win)) {}

    slint::ComponentHandle<SettingsWindow> window;
    bool configured = false;
  };

  struct DiagnosticsUi {
    explicit DiagnosticsUi(slint::ComponentHandle<DiagnosticsWindow> win)
        : window(std::move(win)) {}

    slint::ComponentHandle<DiagnosticsWindow> window;
    std::shared_ptr<std::atomic<bool>> close_requested =
        std::make_shared<std::atomic<bool>>(false);
    std::string role;
    bool configured = false;
    int refresh_ticks = 0;
  };

  std::shared_ptr<SessionUi> session_ui;
  std::unique_ptr<SettingsUi> settings_ui;
  std::unique_ptr<DiagnosticsUi> diagnostics_ui;
  bool host_diagnostics_request_pending_ = false;
  std::shared_ptr<observability::MetricsRegistry> controller_ui_metrics_ =
      std::make_shared<observability::MetricsRegistry>();
  nlohmann::json last_state = nlohmann::json::object();

  std::unique_ptr<platform::InputCapture> input_capture;
  bool input_capture_started = false;

#if NEODESK_CLIENT_HAVE_RTC
  std::shared_ptr<ControllerHolder> controller_holder =
      std::make_shared<ControllerHolder>();
#endif

  void ApplyHostState(const nlohmann::json& state, bool clear_error) {
    last_state = state;
    ApplyStateJson(*window, state, clear_error);
    UpdateSettingsState();
  }

  void UpdateSettingsState() {
    if (!settings_ui) {
      return;
    }
    ApplySettingsJson(*settings_ui->window, last_state);
    settings_ui->window->set_connected(window->get_connected());
    settings_ui->window->set_status_message(window->get_status_message());
    settings_ui->window->set_error_message(window->get_error_message());
    settings_ui->window->set_diag_hostd(slint::SharedString(
        window->get_connected() ? "connected" : "offline"));
    settings_ui->window->set_capture_permission_granted(
        platform::HasInputCapturePermission());
    settings_ui->window->set_hardware_decoder(hardware_decoder_);
    settings_ui->window->set_require_control_approval(
        config_.control.require_approval);
  }

  void ConfigureSettingsWindowIfNeeded() {
    if (!settings_ui || settings_ui->configured) {
      return;
    }
#if defined(__APPLE__) || defined(_WIN32)
    if (NeoSlintConfigureWindow(&settings_ui->window->window(), true, false)) {
      settings_ui->configured = true;
    }
#else
    settings_ui->configured = true;
#endif
  }

  void ConfigureDiagnosticsWindowIfNeeded() {
    if (!diagnostics_ui || diagnostics_ui->configured) {
      return;
    }
#if defined(__APPLE__) || defined(_WIN32)
    if (NeoSlintConfigureWindow(&diagnostics_ui->window->window(), true,
                                false)) {
      diagnostics_ui->configured = true;
    }
#else
    diagnostics_ui->configured = true;
#endif
  }

  void RequestHostDiagnostics(bool enable) {
    if (!client || host_diagnostics_request_pending_) {
      return;
    }
    host_diagnostics_request_pending_ = true;
    const std::string method =
        enable ? "host.diagnostics.set_enabled" : "host.diagnostics.snapshot";
    nlohmann::json params = enable ? nlohmann::json{{"enabled", true}}
                                   : nlohmann::json::object();
    client->CallAsync(
        method, std::move(params), options.request_timeout,
        [this](JsonResult result) {
          bool ok = static_cast<bool>(result);
          nlohmann::json snapshot;
          std::string error;
          if (ok) {
            snapshot = std::move(*result);
          } else {
            error = result.error().message;
          }
          slint::invoke_from_event_loop(
              [this, ok, snapshot = std::move(snapshot),
               error = std::move(error)]() mutable {
                host_diagnostics_request_pending_ = false;
                if (stopped || !diagnostics_ui ||
                    diagnostics_ui->role != "host") {
                  return;
                }
                if (ok) {
                  ApplyHostDiagnostics(*diagnostics_ui->window, snapshot);
                } else {
                  diagnostics_ui->window->set_error_message(
                      slint::SharedString(error));
                }
              });
        });
  }

  void ApplyControllerDiagnosticsNow() {
    if (!diagnostics_ui || diagnostics_ui->role != "controller") {
      return;
    }
    nlohmann::json session_snapshot = {
        {"schema_version", 1},
        {"role", "controller"},
        {"recording", false},
        {"recording_started_at_ms", 0},
        {"state", nlohmann::json::object()},
        {"metrics", nlohmann::json::object()},
    };
#if NEODESK_CLIENT_HAVE_RTC
    std::shared_ptr<client::ControllerSession> session;
    {
      std::lock_guard<std::mutex> lock(controller_holder->mutex);
      session = controller_holder->session;
    }
    if (session) {
      session_snapshot = session->DiagnosticsSnapshot();
    }
#endif
    const auto ui_snapshot = controller_ui_metrics_->Snapshot();
    ApplyControllerDiagnostics(*diagnostics_ui->window, session_snapshot,
                               ui_snapshot);
  }

  void CloseDiagnostics() {
    if (!diagnostics_ui) {
      return;
    }
    const std::string role = diagnostics_ui->role;
    if (role == "host") {
      if (client) {
        client->CallAsync("host.diagnostics.set_enabled",
                          nlohmann::json{{"enabled", false}},
                          options.request_timeout,
                          [](JsonResult) {});
      }
    } else {
#if NEODESK_CLIENT_HAVE_RTC
      std::shared_ptr<client::ControllerSession> session;
      {
        std::lock_guard<std::mutex> lock(controller_holder->mutex);
        session = controller_holder->session;
      }
      if (session) {
        session->SetDiagnosticsEnabled(false);
      }
#endif
      controller_ui_metrics_->SetDetailedEnabled(false);
    }
    observability::Info("ui", "diagnostics.closed",
                        "Diagnostics window closed",
                        {{"role", role}});
    diagnostics_ui->window->hide();
    diagnostics_ui.reset();
    host_diagnostics_request_pending_ = false;
  }

  void OpenDiagnostics(const std::string& role) {
    if (diagnostics_ui) {
      if (diagnostics_ui->role == role) {
#if defined(__APPLE__) || defined(_WIN32)
        NeoSlintFocusWindow(&diagnostics_ui->window->window());
#endif
        return;
      }
      CloseDiagnostics();
    }
    auto diag_window = DiagnosticsWindow::create();
    diag_window->set_is_host(role == "host");
    diag_window->set_recording(true);
    diag_window->set_recording_since("—");
    diag_window->set_updated_at("—");
    diag_window->set_error_message("");
    auto close_flag = std::make_shared<std::atomic<bool>>(false);
    diag_window->on_close_diagnostics([close_flag]() {
      close_flag->store(true);
    });
    diag_window->window().on_close_requested([close_flag]() {
      close_flag->store(true);
      return slint::CloseRequestResponse::HideWindow;
    });
    auto ui = std::make_unique<DiagnosticsUi>(diag_window);
    ui->close_requested = close_flag;
    ui->role = role;
    diagnostics_ui = std::move(ui);
    observability::Info("ui", "diagnostics.opened",
                        "Diagnostics window opened",
                        {{"role", role}});
    diagnostics_ui->window->show();
    ConfigureDiagnosticsWindowIfNeeded();
#if defined(__APPLE__) || defined(_WIN32)
    NeoSlintFocusWindow(&diagnostics_ui->window->window());
#endif
    if (role == "host") {
      RequestHostDiagnostics(true);
    } else {
      controller_ui_metrics_->SetDetailedEnabled(true);
#if NEODESK_CLIENT_HAVE_RTC
      std::shared_ptr<client::ControllerSession> session;
      {
        std::lock_guard<std::mutex> lock(controller_holder->mutex);
        session = controller_holder->session;
      }
      if (session) {
        session->SetDiagnosticsEnabled(true);
      }
#endif
      ApplyControllerDiagnosticsNow();
    }
  }

  std::string JoinStunServers() const {
    std::string combined;
    for (const std::string& server : network_config_.stun_servers) {
      if (!combined.empty()) {
        combined += ", ";
      }
      combined += server;
    }
    return combined;
  }

  std::vector<std::string> SplitStunServers(const std::string& text) const {
    std::vector<std::string> servers;
    std::string current;
    auto flush = [&]() {
      const std::string trimmed = Trim(std::move(current));
      current.clear();
      if (!trimmed.empty()) {
        servers.push_back(trimmed);
      }
    };
    for (const char ch : text) {
      if (ch == ',' || ch == '\n' || ch == '\r' || ch == ';') {
        flush();
      } else {
        current.push_back(ch);
      }
    }
    flush();
    return servers;
  }

  nlohmann::json NetworkConfigJson(const config::NetworkConfig& network) const {
    nlohmann::json turns = nlohmann::json::array();
    for (const auto& server : network.turn_servers) {
      turns.push_back(nlohmann::json{{"url", server.url},
                                     {"username", server.username},
                                     {"credential", server.credential}});
    }
    return nlohmann::json{
        {"mode", config::ConnectionModeName(network.mode)},
        {"lan_discovery", network.lan_discovery},
        {"signaling_url", network.signaling_url},
        {"stun_servers", network.stun_servers},
        {"turn_servers", std::move(turns)},
    };
  }

  void PopulateNetworkFields() {
    if (!settings_ui) {
      return;
    }
    auto& sw = *settings_ui->window;
    sw.set_network_signaling_url(
        slint::SharedString(network_config_.signaling_url));
    sw.set_network_stun_servers(
        slint::SharedString(JoinStunServers()));
    if (!network_config_.turn_servers.empty()) {
      const auto& turn = network_config_.turn_servers.front();
      sw.set_network_turn_url(slint::SharedString(turn.url));
      sw.set_network_turn_username(slint::SharedString(turn.username));
      sw.set_network_turn_credential(slint::SharedString(turn.credential));
    } else {
      sw.set_network_turn_url("");
      sw.set_network_turn_username("");
      sw.set_network_turn_credential("");
    }
    sw.set_network_status(slint::SharedString(config_load_error_));
    sw.set_network_status_error(!config_load_error_.empty());
    sw.set_network_config_path(slint::SharedString(config_path_));
  }

  void SaveNetworkSettings() {
    if (!settings_ui) {
      return;
    }
    auto& sw = *settings_ui->window;
    config::AppConfig next = config_;
    config::NetworkConfig& network = next.network;
    network.signaling_url =
        Trim(std::string(std::string_view(sw.get_network_signaling_url())));
    network.stun_servers = SplitStunServers(
        std::string(std::string_view(sw.get_network_stun_servers())));
    network.turn_servers.clear();
    const std::string turn_url =
        Trim(std::string(std::string_view(sw.get_network_turn_url())));
    if (!turn_url.empty()) {
      config::TurnServer turn;
      turn.url = turn_url;
      turn.username =
          Trim(std::string(std::string_view(sw.get_network_turn_username())));
      turn.credential = Trim(
          std::string(std::string_view(sw.get_network_turn_credential())));
      network.turn_servers.push_back(std::move(turn));
    }
    config::NormalizeNetworkConfig(&network);
    auto valid = config::ValidateConfig(next);
    if (!valid) {
      sw.set_network_status(slint::SharedString(valid.error().message));
      sw.set_network_status_error(true);
      return;
    }
    auto saved = config::SaveConfig(config_path_, next);
    if (!saved) {
      sw.set_network_status(slint::SharedString(saved.error().message));
      sw.set_network_status_error(true);
      return;
    }
    config_ = next;
    network_config_ = config_.network;
    config_load_error_.clear();
    sw.set_network_status("Saved");
    sw.set_network_status_error(false);
    observability::Info("ui", "config.saved", "Network settings saved",
                        {{"config_path", config_path_},
                         {"signaling_url", network_config_.signaling_url},
                         {"stun_count", network_config_.stun_servers.size()},
                         {"turn_count", network_config_.turn_servers.size()}});

    if (!client) {
      return;
    }
    if (!client->IsConnected()) {
      sw.set_network_status(
          slint::SharedString("Saved to disk; hostd will apply it on start"));
      return;
    }
    Impl* raw = this;
    client->CallAsync(
        "host.set_network_config", NetworkConfigJson(network_config_),
        options.request_timeout,
        [raw](JsonResult result) {
          std::string status = "Saved and applied";
          bool is_error = false;
          if (result) {
            nlohmann::json state = std::move(*result);
            slint::invoke_from_event_loop([raw, state = std::move(state)]() {
              if (!raw->stopped) {
                raw->ApplyHostState(state, true);
              }
            });
          } else {
            status = "Saved; hostd update failed: " + result.error().message;
            is_error = true;
          }
          slint::invoke_from_event_loop(
              [raw, status = std::move(status), is_error]() {
                if (raw->stopped || !raw->settings_ui) {
                  return;
                }
                raw->settings_ui->window->set_network_status(
                    slint::SharedString(status));
                raw->settings_ui->window->set_network_status_error(is_error);
              });
        });
  }

  void SetRequireControlApproval(bool enabled) {
    config::AppConfig next = config_;
    next.control.require_approval = enabled;
    auto saved = config::SaveConfig(config_path_, next);
    if (!saved) {
      observability::Warn("ui", "config.save_failed",
                          "Failed to save control approval setting",
                          {{"error", saved.error().message}});
      window->set_error_message(
          slint::SharedString("Failed to save settings: " +
                              saved.error().message));
      if (settings_ui) {
        settings_ui->window->set_network_status(
            slint::SharedString("Save failed: " + saved.error().message));
        settings_ui->window->set_network_status_error(true);
      }
      return;
    }
    config_ = next;
    if (settings_ui) {
      settings_ui->window->set_require_control_approval(enabled);
    }
    observability::Info("ui", "config.saved",
                        "Control approval setting saved",
                        {{"config_path", config_path_},
                         {"require_approval", enabled}});
    CallAsync("host.set_control_approval",
              nlohmann::json{{"require_approval", enabled}});
  }

  void OpenSettings() {
    if (!settings_ui) {
      auto sw = SettingsWindow::create();
      sw->on_close_settings([this]() {
        if (settings_ui) {
          settings_ui->window->hide();
        }
      });
      sw->on_toggle_host([this](bool enabled) {
        CallAsync("host.set_enabled", {{"enabled", enabled}});
      });
      sw->on_request_permission([this](slint::SharedString kind) {
        CallAsync("host.request_permission",
                  {{"kind", std::string(std::string_view(kind))}});
      });
      sw->on_request_input_capture_permission([this]() {
        (void)platform::RequestInputCapturePermission();
        UpdateSettingsState();
      });
      sw->on_open_diagnostics([this]() { OpenDiagnostics("host"); });
      sw->on_set_hardware_encoder([this](bool enabled) {
        CallAsync("host.set_video_preferences",
                  {{"hardware_encoder", enabled}});
      });
      sw->on_set_hardware_decoder([this](bool enabled) {
        hardware_decoder_ = enabled;
        UpdateSettingsState();
      });
      sw->on_save_network_settings([this]() { SaveNetworkSettings(); });
      sw->on_set_require_control_approval([this](bool enabled) {
        SetRequireControlApproval(enabled);
      });
      settings_ui = std::make_unique<SettingsUi>(sw);
      settings_ui->window->show();
    } else {
      settings_ui->window->show();
    }
    PopulateNetworkFields();
    ConfigureSettingsWindowIfNeeded();
    UpdateSettingsState();
#if defined(__APPLE__) || defined(_WIN32)
    NeoSlintFocusWindow(&settings_ui->window->window());
#endif
  }

  void CallAsync(std::string method, nlohmann::json params) {
    if (!client) {
      return;
    }
    const auto timeout = options.request_timeout;
    Impl* raw = this;
    client->CallAsync(
        method, std::move(params), timeout,
        [raw, method](JsonResult result) {
          if (result) {
            nlohmann::json state = std::move(*result);
            slint::invoke_from_event_loop(
                [raw, state = std::move(state)]() {
                  if (!raw->stopped) {
                    raw->ApplyHostState(state, true);
                  }
                });
          } else {
            std::string message = result.error().message;
            observability::Warn("ui", "ipc.request_failed",
                                "Host RPC request failed",
                                {{"method", method}, {"error", message}});
            slint::invoke_from_event_loop(
                [raw, message = std::move(message)]() {
                  if (!raw->stopped) {
                    raw->window->set_error_message(
                        slint::SharedString(message));
                    raw->UpdateSettingsState();
                  }
                });
          }
        });
  }

  void ConfigureMainWindowIfNeeded() {
    if (main_window_configured) {
      return;
    }
#if defined(__APPLE__) || defined(_WIN32)
    if (NeoSlintConfigureWindow(&window->window(), true, false)) {
      main_window_configured = true;
    }
#else
    main_window_configured = true;
#endif
  }

  void ConfigureSessionWindowIfNeeded() {
    if (!session_ui || session_ui->configured) {
      return;
    }
#if defined(__APPLE__) || defined(_WIN32)
    if (NeoSlintConfigureWindow(&session_ui->window->window(), true, true)) {
      session_ui->configured = true;
    }
#else
    session_ui->configured = true;
#endif
  }

  void EnsureSessionVideoAttached() {
    if (!session_ui || session_ui->video_attached ||
        !session_ui->video_surface) {
      return;
    }
#if defined(__APPLE__)
    void* view = NeoSlintAppKitViewRaw(&session_ui->window->window());
#elif defined(_WIN32)
    void* view = NeoSlintWin32HwndRaw(&session_ui->window->window());
#else
    void* view = nullptr;
#endif
    if (view && session_ui->video_surface->Attach(view)) {
      session_ui->video_attached = true;
    }
  }

  void DetachSessionVideo() {
    if (session_ui && session_ui->video_surface &&
        session_ui->video_attached) {
      session_ui->video_surface->Detach();
    }
    if (session_ui) {
      session_ui->video_attached = false;
    }
  }

  void EnsureInputCaptureStarted() {
    if (input_capture_started) {
      return;
    }
    if (!input_capture) {
      auto result = platform::CreateInputCapture();
      if (!result) {
        return;
      }
      input_capture = std::move(*result);
    }
    auto started = input_capture->Start(
        [this](const platform::CapturedInputEvent& event) {
          HandleCapturedInput(event);
        });
    if (started) {
      input_capture_started = true;
    }
  }

  void SetInputCaptureTarget() {
    if (!input_capture || !input_capture_started) {
      return;
    }
#if defined(__APPLE__)
    if (session_ui) {
      input_capture->SetTargetWindow(
          NeoSlintAppKitViewRaw(&session_ui->window->window()));
    } else {
      input_capture->SetTargetWindow(nullptr);
    }
#elif defined(_WIN32)
    if (session_ui) {
      input_capture->SetTargetWindow(
          NeoSlintWin32HwndRaw(&session_ui->window->window()));
    } else {
      input_capture->SetTargetWindow(nullptr);
    }
#else
    input_capture->SetTargetWindow(nullptr);
#endif
    if (session_ui) {
      input_capture->SetRelativeMode(session_ui->relative_mouse);
    }
  }

  void SetRelativeMouseMode(bool enabled) {
    if (!session_ui) {
      return;
    }
    if (enabled &&
        session_ui->window->get_control_state() != "granted") {
      return;
    }
    if (session_ui->relative_mouse == enabled) {
      return;
    }
    session_ui->relative_mouse = enabled;
    if (input_capture && input_capture_started) {
      input_capture->SetRelativeMode(enabled);
    }
    session_ui->window->set_relative_mouse(enabled);
    session_ui->UpdateCursorOverlay();
    observability::Info("ui", enabled ? "input.relative_mouse_on"
                                      : "input.relative_mouse_off",
                        enabled ? "Relative mouse mode enabled"
                                : "Relative mouse mode disabled");
  }

  void ToggleRelativeMouse() {
    if (!session_ui) {
      return;
    }
    SetRelativeMouseMode(!session_ui->relative_mouse);
  }

  void HandleCapturedInput(const platform::CapturedInputEvent& event) {
#if NEODESK_CLIENT_HAVE_RTC
    if (!session_ui) {
      return;
    }
    if (session_ui->window->get_control_state() != "granted") {
      return;
    }
    std::shared_ptr<client::ControllerSession> session;
    {
      std::lock_guard<std::mutex> lock(controller_holder->mutex);
      session = controller_holder->session;
    }
    if (!session) {
      return;
    }
    const double width = std::max(1.0, event.window_width);
    const double height = std::max(1.0, event.window_height);
    const VideoRectD content = session_ui->ContentRect(width, height);
    const bool is_key = event.type == platform::CapturedInputEvent::Type::KeyDown ||
                        event.type == platform::CapturedInputEvent::Type::KeyUp;
    const bool is_mouse = !is_key;

    // Ctrl+Alt+Shift+M leaves relative mouse mode (the local pointer is
    // hidden and locked while relative mode is active).
    if (session_ui->relative_mouse && event.type ==
            platform::CapturedInputEvent::Type::KeyDown &&
        event.hid_usage == 0x10 && (event.modifiers & 0x07) == 0x07) {
      SetRelativeMouseMode(false);
      return;
    }

    client::ControllerInputEvent out;
    out.modifiers = event.modifiers;
    out.buttons = event.buttons;
    out.button = static_cast<std::uint8_t>(event.button);
    out.wheel_delta_x = event.wheel_delta_x;
    out.wheel_delta_y = event.wheel_delta_y;
    out.hid_usage = event.hid_usage;
    out.text_codepoint = event.text_codepoint;
    switch (event.type) {
      case platform::CapturedInputEvent::Type::MouseMove:
        out.type = client::ControllerInputEvent::Type::MouseMove;
        break;
      case platform::CapturedInputEvent::Type::MouseButtonDown:
        out.type = client::ControllerInputEvent::Type::MouseButtonDown;
        break;
      case platform::CapturedInputEvent::Type::MouseButtonUp:
        out.type = client::ControllerInputEvent::Type::MouseButtonUp;
        break;
      case platform::CapturedInputEvent::Type::MouseWheel:
        out.type = client::ControllerInputEvent::Type::MouseWheel;
        break;
      case platform::CapturedInputEvent::Type::KeyDown:
        out.type = client::ControllerInputEvent::Type::KeyDown;
        break;
      case platform::CapturedInputEvent::Type::KeyUp:
        out.type = client::ControllerInputEvent::Type::KeyUp;
        break;
    }

    if (session_ui->relative_mouse) {
      if (out.type == client::ControllerInputEvent::Type::MouseMove) {
        const double sx = (session_ui->cursor_display_width > 0 &&
                           content.width > 0.0)
                              ? static_cast<double>(session_ui->cursor_display_width) /
                                    content.width
                              : 1.0;
        const double sy = (session_ui->cursor_display_height > 0 &&
                           content.height > 0.0)
                              ? static_cast<double>(session_ui->cursor_display_height) /
                                    content.height
                              : 1.0;
        out.relative = true;
        out.delta_x = static_cast<std::int32_t>(
            std::lround(event.delta_x * sx));
        out.delta_y = static_cast<std::int32_t>(
            std::lround(event.delta_y * sy));
        if (out.delta_x == 0 && out.delta_y == 0) {
          return;
        }
      } else if (out.type == client::ControllerInputEvent::Type::MouseButtonDown ||
                 out.type == client::ControllerInputEvent::Type::MouseButtonUp ||
                 out.type == client::ControllerInputEvent::Type::MouseWheel) {
        out.relative = true;
      }
      out.x = 0;
      out.y = 0;
    } else if (is_mouse) {
      // Do not forward clicks over the floating toolbar to the remote host.
      // Slint hit bounds are logical pixels; platform input events are in
      // native window units (logical on macOS, physical on Windows).
      const auto window_physical = session_ui->window->window().size();
      float window_scale = session_ui->window->window().scale_factor();
      if (!(window_scale > 0.0f)) {
        window_scale = 1.0f;
      }
      const double logical_w =
          window_physical.width > 0
              ? static_cast<double>(window_physical.width) / window_scale
              : width;
      const double logical_h =
          window_physical.height > 0
              ? static_cast<double>(window_physical.height) / window_scale
              : height;
      const double event_per_logical_x = width / std::max(1.0, logical_w);
      const double event_per_logical_y = height / std::max(1.0, logical_h);
      const double bar_left =
          session_ui->window->get_floating_hit_left() * event_per_logical_x;
      const double bar_right =
          session_ui->window->get_floating_hit_right() * event_per_logical_x;
      const double bar_top =
          session_ui->window->get_floating_hit_top() * event_per_logical_y;
      const double bar_bottom =
          session_ui->window->get_floating_hit_bottom() * event_per_logical_y;
      if (event.window_x >= bar_left && event.window_x <= bar_right &&
          event.window_y >= bar_top && event.window_y <= bar_bottom) {
        return;
      }
      if (content.width <= 0.0 || content.height <= 0.0 ||
          event.window_x < content.x ||
          event.window_x > content.x + content.width ||
          event.window_y < content.y ||
          event.window_y > content.y + content.height) {
        return;
      }
      const double nx = std::clamp(
          (event.window_x - content.x) / content.width, 0.0, 1.0);
      const double ny = std::clamp(
          (event.window_y - content.y) / content.height, 0.0, 1.0);
      out.x = static_cast<std::uint16_t>(std::lround(nx * 65535.0));
      out.y = static_cast<std::uint16_t>(std::lround(ny * 65535.0));
    } else {
      out.x = 0;
      out.y = 0;
    }

    controller_ui_metrics_->IncrementCounter("input.events_captured");
    const auto send_start = std::chrono::steady_clock::now();
    auto sent = session->SendInput(out);
    if (sent) {
      controller_ui_metrics_->ObserveLatency(
          "input.capture_to_send_ms",
          std::chrono::duration<double, std::milli>(
              std::chrono::steady_clock::now() - send_start)
              .count());
    }
#else
    (void)event;
#endif
  }

  void Tick() {
    if (stopped) {
      return;
    }
    ConfigureMainWindowIfNeeded();
    ConfigureSettingsWindowIfNeeded();
    ConfigureDiagnosticsWindowIfNeeded();
    if (settings_ui && (++settings_refresh_ticks_ % 5 == 0)) {
      UpdateSettingsState();
    }
    if (diagnostics_ui) {
      if (diagnostics_ui->close_requested->load()) {
        CloseDiagnostics();
      } else if (++diagnostics_ui->refresh_ticks % 3 == 0) {
        if (diagnostics_ui->role == "host") {
          if (!host_diagnostics_request_pending_) {
            RequestHostDiagnostics(false);
          }
        } else {
          ApplyControllerDiagnosticsNow();
        }
      }
    }
    if (!session_ui) {
      if (input_capture && input_capture_started) {
        input_capture->SetEnabled(false);
      }
      return;
    }
    ConfigureSessionWindowIfNeeded();
    if (session_ui->close_requested->load()) {
      CloseControllerSession();
      return;
    }
    const bool joined = session_ui->window->get_joined();
    const bool connected = joined &&
                           session_ui->window->get_session_state() == "connected";
    if (connected) {
      EnsureSessionVideoAttached();
    } else if (session_ui->video_attached) {
      DetachSessionVideo();
    }
    const bool active = session_ui->video_attached && connected;
    if (session_ui->window->get_video_active() != active) {
      session_ui->window->set_video_active(active);
    }
    session_ui->video_active_for_cursor = active;
    if (session_ui->video_surface) {
      const auto surface_stats = session_ui->video_surface->Stats();
      controller_ui_metrics_->SetCounter(
          "render.submitted_frames",
          static_cast<std::int64_t>(surface_stats.submitted_frames));
      controller_ui_metrics_->SetCounter(
          "render.rendered_frames",
          static_cast<std::int64_t>(surface_stats.rendered_frames));
      controller_ui_metrics_->SetCounter(
          "render.dropped_frames",
          static_cast<std::int64_t>(surface_stats.dropped_frames));
      controller_ui_metrics_->SetCounter(
          "render.skipped_invisible_frames",
          static_cast<std::int64_t>(surface_stats.skipped_invisible_frames));
      controller_ui_metrics_->SetCounter(
          "render.drawable_timeout_frames",
          static_cast<std::int64_t>(surface_stats.drawable_timeout_frames));
      if (surface_stats.width > 0 && surface_stats.height > 0) {
        controller_ui_metrics_->SetGauge("video.width", surface_stats.width);
        controller_ui_metrics_->SetGauge("video.height", surface_stats.height);
        session_ui->video_width = surface_stats.width;
        session_ui->video_height = surface_stats.height;
      }
    }
    if (!connected && session_ui->cursor_mode_known) {
      session_ui->ResetCursorState();
      SetRelativeMouseMode(false);
    }
    if (session_ui->relative_mouse) {
#if defined(__APPLE__) || defined(_WIN32)
      if (!NeoSlintWindowIsActive(&session_ui->window->window())) {
        SetRelativeMouseMode(false);
      }
#else
      if (!active) {
        SetRelativeMouseMode(false);
      }
#endif
    }
    if (active || session_ui->relative_mouse) {
      session_ui->UpdateCursorOverlay();
    }
    if (session_ui->video_surface && active) {
      const auto stats = session_ui->video_surface->Stats();
      if (stats.width > 0 && stats.height > 0) {
        const std::string resolution =
            std::to_string(stats.width) + "×" + std::to_string(stats.height);
        if (std::string(std::string_view(
                session_ui->window->get_resolution_text())) != resolution) {
          session_ui->window->set_resolution_text(
              slint::SharedString(resolution));
        }
        if (!first_frame_logged_) {
          first_frame_logged_ = true;
          observability::Info("ui", "video.first_frame",
                              "First remote video frame rendered",
                              {{"width", stats.width},
                               {"height", stats.height}});
        }
      }
      const auto now = std::chrono::steady_clock::now();
      if (last_fps_sample_.time_since_epoch().count() == 0) {
        last_fps_sample_ = now;
        last_fps_frames_ = stats.submitted_frames;
      } else if (now - last_fps_sample_ >= std::chrono::milliseconds{500}) {
        const double seconds =
            std::chrono::duration<double>(now - last_fps_sample_).count();
        const std::uint64_t delta =
            stats.submitted_frames >= last_fps_frames_
                ? stats.submitted_frames - last_fps_frames_
                : 0;
        const double fps = seconds > 0.0
                               ? static_cast<double>(delta) / seconds
                               : 0.0;
        last_fps_sample_ = now;
        last_fps_frames_ = stats.submitted_frames;
        controller_ui_metrics_->SetGauge("render.fps", fps);
        char buffer[32];
        std::snprintf(buffer, sizeof(buffer), "%.0f fps", fps);
        session_ui->window->set_fps_text(slint::SharedString(buffer));
      }
    } else if (session_ui) {
      last_fps_sample_ = std::chrono::steady_clock::time_point{};
      last_fps_frames_ = 0;
      if (session_ui->window->get_fps_text() != "0 fps") {
        session_ui->window->set_fps_text("0 fps");
      }
      if (session_ui->window->get_resolution_text() != "—") {
        session_ui->window->set_resolution_text("—");
      }
    }
    const bool should_capture = joined &&
        session_ui->window->get_control_state() == "granted";
    if (should_capture) {
      if (!capture_permission_requested_) {
        capture_permission_requested_ = true;
        if (!platform::HasInputCapturePermission()) {
          (void)platform::RequestInputCapturePermission();
        }
      }
      EnsureInputCaptureStarted();
      if (input_capture && input_capture_started) {
        SetInputCaptureTarget();
        input_capture->SetEnabled(true);
      }
    } else {
      capture_permission_requested_ = false;
      if (session_ui->relative_mouse) {
        SetRelativeMouseMode(false);
      }
      if (input_capture && input_capture_started) {
        input_capture->SetEnabled(false);
      }
    }
  }

  void FocusSession() {
    if (!session_ui) {
      return;
    }
#if defined(__APPLE__) || defined(_WIN32)
    NeoSlintFocusWindow(&session_ui->window->window());
#else
    session_ui->window->show();
#endif
  }

#if NEODESK_CLIENT_HAVE_RTC
  void StartControllerSessionNow() {
    if (stopped || !session_ui || session_ui->close_requested->load()) {
      return;
    }
    auto weak_session =
        slint::ComponentWeakHandle<SessionWindow>(session_ui->window);
    auto weak_main = weak_window;
    std::weak_ptr<ControllerHolder> weak_holder = controller_holder;
    // Attach the video surface first so its D3D11 device can be shared with
    // the hardware decoder for zero-copy native frame display.
    if (session_ui->video_surface && !session_ui->video_attached) {
      EnsureSessionVideoAttached();
    }
    client::ControllerSessionOptions session_options;
    session_options.server_url = session_ui->server_url;
    session_options.pairing_code = session_ui->pairing_code;
    session_options.participant_id = "controller-" + std::to_string(options.pid);
    session_options.display_name = "NeoDesk Controller";
    session_options.hardware_decoder = hardware_decoder_;
    session_options.ice_servers = config::BuildIceServers(network_config_);
    if (session_ui->video_surface) {
      session_options.gpu_device.type =
          session_ui->video_surface->NativeDeviceType();
      session_options.gpu_device.handle =
          session_ui->video_surface->NativeDeviceHandle();
    }
    session_options.video_sink = session_ui->video_sink.get();
    session_options.on_state_changed = [weak_session, weak_main,
                                        weak_holder]() {
      auto holder = weak_holder.lock();
      if (!holder) {
        return;
      }
      std::shared_ptr<client::ControllerSession> session;
      {
        std::lock_guard<std::mutex> lock(holder->mutex);
        session = holder->session;
      }
      if (!session) {
        return;
      }
      nlohmann::json snapshot = session->Snapshot();
      slint::invoke_from_event_loop(
          [weak_session, weak_main, snapshot = std::move(snapshot)]() {
            if (auto locked_session = weak_session.lock()) {
              ApplySessionJson(**locked_session, snapshot);
            }
            if (auto locked_main = weak_main.lock()) {
              UpdateMainSessionSummary(**locked_main, snapshot);
            }
          });
    };
    std::weak_ptr<SessionUi> weak_ui = session_ui;
    session_options.on_cursor_state =
        [weak_ui](const client::RemoteCursorState& state) {
          const bool mode_known =
              state.mode != client::RemoteCursorState::Mode::Unknown;
          const bool separate =
              state.mode == client::RemoteCursorState::Mode::Separate;
          const bool visible = state.visible;
          const int x = state.x;
          const int y = state.y;
          const int display_width = state.display_width;
          const int display_height = state.display_height;
          const std::uint64_t shape_id = state.shape_id;
          slint::invoke_from_event_loop([weak_ui, mode_known, separate,
                                         visible, x, y, display_width,
                                         display_height, shape_id]() {
            if (auto ui = weak_ui.lock()) {
              ui->ApplyCursorState(mode_known, separate, visible, x, y,
                                   display_width, display_height, shape_id);
            }
          });
        };
    session_options.on_cursor_shape =
        [weak_ui](const client::RemoteCursorShape& shape) {
          const std::uint64_t id = shape.id;
          const int width = shape.width;
          const int height = shape.height;
          const int hotspot_x = shape.hotspot_x;
          const int hotspot_y = shape.hotspot_y;
          std::vector<std::uint8_t> pixels = shape.bgra;
          slint::invoke_from_event_loop(
              [weak_ui, id, width, height, hotspot_x, hotspot_y,
               pixels = std::move(pixels)]() mutable {
                if (auto ui = weak_ui.lock()) {
                  ui->ApplyCursorShape(id, width, height, hotspot_x,
                                       hotspot_y, pixels);
                }
              });
        };
    auto created = client::ControllerSession::Create(std::move(session_options));
    std::shared_ptr<client::ControllerSession> session(std::move(created));
    {
      std::lock_guard<std::mutex> lock(controller_holder->mutex);
      controller_holder->session = session;
    }
    auto started = session->Start();
    if (!started) {
      {
        std::lock_guard<std::mutex> lock(controller_holder->mutex);
        if (controller_holder->session == session) {
          controller_holder->session.reset();
        }
      }
      session->Stop();
      observability::Error("ui", "controller.connect_failed",
                           "Controller session failed to start",
                           {{"error", started.error().message}});
      if (session_ui) {
        session_ui->window->set_joined(false);
        session_ui->window->set_session_state("failed");
        session_ui->window->set_control_state("idle");
        session_ui->window->set_control_ready(false);
        session_ui->window->set_video_active(false);
        session_ui->window->set_error(
            slint::SharedString(started.error().message));
      }
      window->set_session_summary(
          slint::SharedString("Connection failed: " + started.error().message));
      return;
    }
    if (session_ui) {
      ApplySessionJson(*session_ui->window, session->Snapshot());
    }
  }

  void RequestControl() {
    std::shared_ptr<client::ControllerSession> session;
    {
      std::lock_guard<std::mutex> lock(controller_holder->mutex);
      session = controller_holder->session;
    }
    if (!session) {
      return;
    }
    if (!platform::HasInputCapturePermission()) {
      observability::Info("ui", "permissions.request",
                          "Requesting Input Monitoring permission",
                          {{"kind", "input_monitoring"}});
      (void)platform::RequestInputCapturePermission();
    }
    auto result = session->RequestControl();
    if (!result && session_ui) {
      session_ui->window->set_error(
          slint::SharedString(result.error().message));
    }
  }

  void ReleaseControl() {
    std::shared_ptr<client::ControllerSession> session;
    {
      std::lock_guard<std::mutex> lock(controller_holder->mutex);
      session = controller_holder->session;
    }
    if (!session) {
      return;
    }
    auto result = session->ReleaseControl();
    if (!result && session_ui) {
      session_ui->window->set_error(
          slint::SharedString(result.error().message));
    }
  }

  void CycleResolution() {
    if (!session_ui) {
      return;
    }
    const std::string current(
        std::string_view(session_ui->window->get_video_mode()));
    std::string next = "auto";
    if (current == "auto") {
      next = "1080p";
    } else if (current == "1080p") {
      next = "720p";
    } else if (current == "720p") {
      next = "480p";
    }
    std::shared_ptr<client::ControllerSession> session;
    {
      std::lock_guard<std::mutex> lock(controller_holder->mutex);
      session = controller_holder->session;
    }
    if (!session) {
      return;
    }
    auto result = session->SetVideoResolution(next);
    if (!result) {
      session_ui->window->set_error(
          slint::SharedString(result.error().message));
      return;
    }
    session_ui->window->set_video_mode(slint::SharedString(next));
  }
#endif

  void ConnectController() {
#if !NEODESK_CLIENT_HAVE_RTC
    window->set_connect_error(
        "Controller requires a build with NeoRtc (NEODESK_BUILD_NEORTC=ON)");
    return;
#else
    if (session_ui) {
      FocusSession();
      return;
    }
    const std::string server_url = Trim(network_config_.signaling_url);
    const std::string code =
        Trim(std::string(std::string_view(window->get_join_code())));
    if (server_url.empty()) {
      window->set_connect_error(
          "Configure a signaling server in Settings before connecting");
      return;
    }
    if (code.empty()) {
      window->set_connect_error("Pairing code is required");
      return;
    }
    window->set_connect_error("");
    window->set_join_code("");
    capture_permission_requested_ = false;
    first_frame_logged_ = false;
    controller_ui_metrics_->ResetAll();
    observability::Info("ui", "controller.connect_requested",
                        "Opening controller session window",
                        {{"server_url", server_url}});

    auto session_window = SessionWindow::create();
    session_window->set_joined(false);
    session_window->set_host_name("");
    session_window->set_host_id("");
    session_window->set_session_id("");
    session_window->set_session_state("connecting");
    session_window->set_control_state("idle");
    session_window->set_control_ready(false);
    session_window->set_error("");
    session_window->set_video_active(false);
    session_window->set_fps_text("0 fps");
    session_window->set_resolution_text("—");
    session_window->set_video_mode("auto");
    session_window->window().set_size(
        slint::LogicalSize({1120.0f, 740.0f}));

    auto ui = std::make_shared<SessionUi>(session_window);
    ui->server_url = server_url;
    ui->pairing_code = code;
    ui->video_surface = platform::CreateNativeVideoSurface();
    if (ui->video_surface) {
      platform::VideoSurfaceConfig video_config;
      video_config.top_inset_logical = 0;
      video_config.bottom_inset_logical = 0;
      video_config.left_inset_logical = 0;
      video_config.right_inset_logical = 0;
      video_config.fit = platform::VideoFit::Contain;
      video_config.vsync = true;
      ui->video_config = video_config;
      ui->video_surface->SetConfig(video_config);
      auto metrics = controller_ui_metrics_;
      ui->video_surface->SetPresentationCallback(
          [metrics](const platform::PresentedFrameInfo& info) {
            const std::int64_t submit_us =
                static_cast<std::int64_t>(info.frame_timestamp_us);
            if (submit_us > 0 && info.presented_at_us > submit_us) {
              metrics->ObserveLatency(
                  "latency.render_ms",
                  static_cast<double>(info.presented_at_us - submit_us) /
                      1000.0);
            }
            if (info.capture_timestamp_us > 0 &&
                info.presented_at_us > info.capture_timestamp_us) {
              const double total_ms = static_cast<double>(
                                          info.presented_at_us -
                                          info.capture_timestamp_us) /
                                      1000.0;
              if (total_ms < 600000.0) {
                metrics->ObserveLatency("latency.end_to_end_ms", total_ms);
              }
              if (info.receive_timestamp_us > 0 &&
                  info.receive_timestamp_us > info.capture_timestamp_us) {
                metrics->ObserveLatency(
                    "latency.capture_to_receive_ms",
                    static_cast<double>(info.receive_timestamp_us -
                                        info.capture_timestamp_us) /
                        1000.0);
              }
            }
            if (info.receive_timestamp_us > 0 &&
                info.decode_start_us > info.receive_timestamp_us) {
              metrics->ObserveLatency(
                  "latency.receive_to_decode_ms",
                  static_cast<double>(info.decode_start_us -
                                      info.receive_timestamp_us) /
                      1000.0);
            }
            if (info.decode_start_us > 0 &&
                info.decode_finish_us > info.decode_start_us) {
              metrics->ObserveLatency(
                  "latency.decode_ms",
                  static_cast<double>(info.decode_finish_us -
                                      info.decode_start_us) /
                      1000.0);
            }
            if (info.decode_finish_us > 0 &&
                submit_us > info.decode_finish_us) {
              metrics->ObserveLatency(
                  "latency.decode_to_submit_ms",
                  static_cast<double>(submit_us - info.decode_finish_us) /
                      1000.0);
            }
          });
      ui->video_sink =
          std::make_unique<client::VideoSurfaceSink>(*ui->video_surface);
    }

    session_window->on_request_control([this]() { RequestControl(); });
    session_window->on_release_control([this]() { ReleaseControl(); });
    session_window->on_cycle_resolution([this]() { CycleResolution(); });
    session_window->on_open_diagnostics(
        [this]() { OpenDiagnostics("controller"); });
    session_window->on_toggle_relative_mouse(
        [this]() { ToggleRelativeMouse(); });
    auto close_flag = ui->close_requested;
    session_window->on_disconnect_session([close_flag]() {
      close_flag->store(true);
    });
    session_window->window().on_close_requested([close_flag]() {
      close_flag->store(true);
      return slint::CloseRequestResponse::HideWindow;
    });

    session_ui = std::move(ui);
    window->set_session_open(true);
    window->set_session_summary("Opening session window...");
    window->set_connect_error("");
    session_ui->window->show();
    ConfigureSessionWindowIfNeeded();
    slint::Timer::single_shot(std::chrono::milliseconds{40}, [this]() {
      if (!stopped) {
        StartControllerSessionNow();
      }
    });
#endif
  }

  void CloseControllerSession() {
    if (diagnostics_ui && diagnostics_ui->role == "controller") {
      CloseDiagnostics();
    }
#if NEODESK_CLIENT_HAVE_RTC
    std::shared_ptr<client::ControllerSession> session;
    {
      std::lock_guard<std::mutex> lock(controller_holder->mutex);
      session = std::move(controller_holder->session);
    }
    if (session) {
      session->Stop();
      session.reset();
    }
#endif
    if (session_ui && session_ui->relative_mouse) {
      SetRelativeMouseMode(false);
    }
    if (input_capture && input_capture_started) {
      input_capture->SetTargetWindow(nullptr);
      input_capture->SetEnabled(false);
      input_capture->SetRelativeMode(false);
    }
    last_fps_sample_ = std::chrono::steady_clock::time_point{};
    last_fps_frames_ = 0;
    capture_permission_requested_ = false;
    if (session_ui) {
      DetachSessionVideo();
      session_ui->window->hide();
      session_ui.reset();
    }
    observability::Info("ui", "controller.session_window_closed",
                        "Controller session window closed");
    window->set_session_open(false);
    window->set_session_summary("");
  }

  void Stop() {
    if (stopped) {
      return;
    }
    CloseDiagnostics();
    stopped = true;
    ui_timer.stop();
    if (input_capture) {
      input_capture->SetRelativeMode(false);
      input_capture->SetTargetWindow(nullptr);
      input_capture->SetEnabled(false);
      if (input_capture_started) {
        input_capture->Stop();
      }
      input_capture_started = false;
      input_capture.reset();
    }
#if NEODESK_CLIENT_HAVE_RTC
    std::shared_ptr<client::ControllerSession> session;
    {
      std::lock_guard<std::mutex> lock(controller_holder->mutex);
      session = std::move(controller_holder->session);
    }
    if (session) {
      session->Stop();
      session.reset();
    }
#endif
    if (session_ui) {
      DetachSessionVideo();
      session_ui->window->hide();
      session_ui.reset();
    }
    if (settings_ui) {
      settings_ui->window->hide();
      settings_ui.reset();
    }
    if (client) {
      client->Stop();
    }
  }
};

ipc::Result<std::unique_ptr<HostUi>> HostUi::Create(Options options) {
  if (options.socket_path.empty() || options.token.empty()) {
    return ipc::Error{ipc::ErrorCode::InvalidArgument,
                      "socket path and token must not be empty"};
  }
  auto window = MainWindow::create();

  auto impl = std::make_unique<Impl>(std::move(options), window);
  impl->weak_window = slint::ComponentWeakHandle<MainWindow>(window);
  impl->config_path_ = impl->options.config_path.empty()
                           ? config::DefaultConfigPath()
                           : impl->options.config_path;
  auto loaded_config = config::LoadConfig(impl->config_path_);
  if (loaded_config) {
    impl->config_ = *loaded_config;
  } else {
    impl->config_load_error_ = loaded_config.error().message;
    observability::Warn("ui", "config.load_failed", "Failed to load config",
                        {{"config_path", impl->config_path_},
                         {"error", impl->config_load_error_}});
  }
  impl->network_config_ = impl->config_.network;
  if (!impl->options.default_server_url.empty()) {
    impl->network_config_.signaling_url = impl->options.default_server_url;
  }

  IpcClient::Options client_options;
  client_options.socket_path = impl->options.socket_path;
  client_options.handshake.client_name = "neodesk-ui";
  client_options.handshake.pid = impl->options.pid;
  client_options.handshake.token = impl->options.token;
  client_options.handshake.timeout = std::chrono::milliseconds{3000};
  client_options.reconnect.enabled = true;
  client_options.reconnect.initial_delay = std::chrono::milliseconds{100};
  client_options.reconnect.max_delay = std::chrono::milliseconds{2000};
  auto client = IpcClient::Create(std::move(client_options));
  if (!client) {
    return ipc::Error{client.error().code, client.error().message};
  }
  impl->client = std::move(*client);

  Impl* raw_ipc = impl.get();
  impl->client->OnConnected([raw_ipc]() {
    slint::invoke_from_event_loop([raw_ipc]() {
      if (raw_ipc->stopped) {
        return;
      }
      raw_ipc->window->set_connected(true);
      raw_ipc->window->set_error_message("");
      raw_ipc->window->set_status_message("Connected to hostd");
      observability::Info("ui", "ipc.connected", "Connected to hostd");
      raw_ipc->UpdateSettingsState();
    });
  });
  impl->client->OnDisconnected([raw_ipc](const ipc::Error&) {
    slint::invoke_from_event_loop([raw_ipc]() {
      if (raw_ipc->stopped) {
        return;
      }
      raw_ipc->window->set_connected(false);
      raw_ipc->window->set_status_message(
          "Disconnected from hostd — retrying...");
      observability::Warn("ui", "ipc.disconnected",
                          "Disconnected from hostd, retrying");
      raw_ipc->UpdateSettingsState();
    });
  });
  impl->client->RegisterEventHandler(
      "host.state_changed", [raw_ipc](const nlohmann::json& params) {
        slint::invoke_from_event_loop([raw_ipc, params]() {
          if (!raw_ipc->stopped) {
            raw_ipc->ApplyHostState(params, true);
          }
        });
      });

  Impl* raw_impl = impl.get();
  window->on_toggle_host([raw_impl](bool enabled) {
    raw_impl->CallAsync("host.set_enabled", {{"enabled", enabled}});
  });
  window->on_approve([raw_impl]() {
    raw_impl->CallAsync("host.session.approve", nlohmann::json::object());
  });
  window->on_deny([raw_impl]() {
    raw_impl->CallAsync("host.session.deny", nlohmann::json::object());
  });
  window->on_revoke([raw_impl]() {
    raw_impl->CallAsync("host.session.revoke", nlohmann::json::object());
  });
  window->on_request_permission([raw_impl](slint::SharedString kind) {
    raw_impl->CallAsync("host.request_permission",
                        {{"kind", std::string(std::string_view(kind))}});
  });
  window->on_connect_controller([raw_impl]() {
    raw_impl->ConnectController();
  });
  window->on_focus_session([raw_impl]() { raw_impl->FocusSession(); });
  window->on_open_settings([raw_impl]() { raw_impl->OpenSettings(); });

  return std::unique_ptr<HostUi>(new HostUi(std::move(impl)));
}

HostUi::HostUi(std::unique_ptr<Impl> impl) : impl_(std::move(impl)) {}

HostUi::~HostUi() { Stop(); }

int HostUi::Run(std::optional<std::chrono::milliseconds> auto_quit) {
  impl_->client->Start();
  impl_->ui_timer.start(slint::TimerMode::Repeated,
                        std::chrono::milliseconds{100},
                        [impl = impl_.get()]() { impl->Tick(); });
  if (auto_quit) {
    slint::Timer::single_shot(*auto_quit, [] { slint::quit_event_loop(); });
  }
  if (impl_->options.open_settings) {
    Impl* raw = impl_.get();
    slint::Timer::single_shot(std::chrono::milliseconds{250}, [raw]() {
      if (!raw->stopped) {
        raw->OpenSettings();
      }
    });
  }
  if (!impl_->options.auto_pair_code.empty()) {
    Impl* raw = impl_.get();
    slint::Timer::single_shot(std::chrono::milliseconds{250}, [raw]() {
      if (raw->stopped) {
        return;
      }
      raw->window->set_join_code(
          slint::SharedString(raw->options.auto_pair_code));
      raw->ConnectController();
    });
  }
  impl_->window->run();
  Stop();
  return 0;
}

void HostUi::Stop() {
  if (impl_) {
    impl_->Stop();
  }
}

}  // namespace neodesk::ui
