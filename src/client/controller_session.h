#pragma once

#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <vector>

#include <nlohmann/json.hpp>

#include "config/config.h"
#include "neortc/types.h"
#include "neortc/video.h"
#include "signaling/error.h"

namespace neodesk::client {

struct RemoteCursorShape {
  std::uint64_t id = 0;
  int width = 0;
  int height = 0;
  int hotspot_x = 0;
  int hotspot_y = 0;
  std::vector<std::uint8_t> bgra;  // width * height * 4, straight alpha
};

struct RemoteCursorState {
  enum class Mode { Unknown, Embedded, Separate };
  Mode mode = Mode::Unknown;
  bool visible = false;
  int x = 0;  // top-left of cursor bitmap in display-local pixels
  int y = 0;
  int display_width = 0;
  int display_height = 0;
  std::uint64_t shape_id = 0;
};

struct ControllerSessionOptions {
  std::string server_url;  // ws://host:port
  std::string pairing_code;
  std::string participant_id = "controller";
  std::string display_name = "NeoDesk Controller";
  // Prefer VideoToolbox/Media Foundation H.264 decoding; falls back to the
  // software decoder when hardware initialization fails.
  bool hardware_decoder = true;
  // Optional native GPU device shared with the video surface for zero-copy
  // hardware decode output (Windows: "d3d11" + ID3D11Device*).
  neortc::NativeDevice gpu_device;
  // STUN/TURN servers from the persisted network configuration.
  std::vector<config::IceServer> ice_servers;
  neortc::VideoSink* video_sink = nullptr;
  std::function<void()> on_state_changed;
  std::function<void(const RemoteCursorShape&)> on_cursor_shape;
  std::function<void(const RemoteCursorState&)> on_cursor_state;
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
  // Relative mouse mode: movement/wheel deltas use screen coordinates
  // (+x right, +y down), and button/wheel events do not move the remote cursor.
  bool relative = false;
  std::int32_t delta_x = 0;
  std::int32_t delta_y = 0;
};

}  // namespace neodesk::client
