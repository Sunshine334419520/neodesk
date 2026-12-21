#pragma once

#include <functional>
#include <memory>
#include <string>
#include <vector>

#include <nlohmann/json.hpp>

#include "neortc/video.h"
#include "signaling/error.h"

namespace neodesk::client {

struct ControllerSessionOptions {
  std::string server_url;  // ws://host:port
  std::string pairing_code;
  std::string participant_id = "controller";
  std::string display_name = "NeoDesk Controller";
  // Prefer VideoToolbox/Media Foundation H.264 decoding; falls back to the
  // software decoder when hardware initialization fails.
  bool hardware_decoder = true;
  neortc::VideoSink* video_sink = nullptr;
  std::function<void()> on_state_changed;
};

// Controller-side end-to-end session: pairing join -> WS signaling ->
// answerer SDP/ICE -> remote video -> control lease -> input events.
class ControllerSession {
 public:
  static std::unique_ptr<ControllerSession> Create(
      ControllerSessionOptions options);
  ~ControllerSession();

  ControllerSession(const ControllerSession&) = delete;
  ControllerSession& operator=(const ControllerSession&) = delete;

  signaling::Result<void> Start();
  void Stop();

  signaling::Result<void> RequestControl();
  signaling::Result<void> ReleaseControl();
  signaling::Result<void> SendInput(const struct ControllerInputEvent& event);
  // Requests remote capture resolution mode: "auto" | "1080p" | "720p" | "480p".
  signaling::Result<void> SetVideoResolution(const std::string& mode);

  // Diagnostics recording toggle and snapshot.
  void SetDiagnosticsEnabled(bool enabled);
  void RecordInputLatency(double capture_to_send_ms);
  nlohmann::json DiagnosticsSnapshot() const;

  // JSON state for UI: session_state, control_state, control_ready, ...
  nlohmann::json Snapshot() const;

 private:
  struct Impl;
  explicit ControllerSession(std::unique_ptr<Impl> impl);
  std::unique_ptr<Impl> impl_;
};

struct ControllerInputEvent {
  enum class Type { MouseMove, MouseButtonDown, MouseButtonUp, MouseWheel, KeyDown, KeyUp };
  Type type = Type::MouseMove;
  std::uint16_t x = 0;
  std::uint16_t y = 0;
  std::uint8_t modifiers = 0;
  std::uint8_t buttons = 0;
  std::uint8_t button = 1;
  std::int32_t wheel_delta_x = 0;
  std::int32_t wheel_delta_y = 0;
  std::uint32_t hid_usage = 0;
  std::uint32_t text_codepoint = 0;
};

}  // namespace neodesk::client
