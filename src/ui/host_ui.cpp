#include "ui/host_ui.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <utility>

#include <slint.h>

#include "client/video_presenter.h"
#include "ipc/client.h"
#include "main_window.h"
#include "platform/input.h"
#include "platform/video_surface.h"

#if NEODESK_CLIENT_HAVE_RTC
#include "client/controller_session.h"
#endif

#if defined(__APPLE__)
void* NeoSlintAppKitViewRaw(slint::Window* window);
bool NeoSlintConfigureWindow(slint::Window* window, bool dark, bool resizable);
void NeoSlintFocusWindow(slint::Window* window);
#endif

namespace neodesk::ui {
namespace {

using neodesk::ipc::IpcClient;
using neodesk::ipc::JsonResult;

// Floating bar overlay hit region (matches the session window layout).
constexpr double kFloatingBarReserveHeight = 80.0;
constexpr double kFloatingBarMaxWidth = 700.0;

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

    slint::ComponentHandle<SessionWindow> window;
    std::unique_ptr<platform::VideoSurface> video_surface;
    std::unique_ptr<client::VideoSurfaceSink> video_sink;
    std::shared_ptr<std::atomic<bool>> close_requested =
        std::make_shared<std::atomic<bool>>(false);
    std::string server_url;
    std::string pairing_code;
    bool video_attached = false;
    bool configured = false;
  };

  Options options;
  slint::ComponentHandle<MainWindow> window;
  slint::ComponentWeakHandle<MainWindow> weak_window;
  std::unique_ptr<IpcClient> client;

  slint::Timer ui_timer;
  bool stopped = false;
  bool main_window_configured = false;
  bool capture_permission_requested_ = false;
  int settings_refresh_ticks_ = 0;
  std::chrono::steady_clock::time_point last_fps_sample_{};
  std::uint64_t last_fps_frames_ = 0;

  struct SettingsUi {
    explicit SettingsUi(slint::ComponentHandle<SettingsWindow> win)
        : window(std::move(win)) {}

    slint::ComponentHandle<SettingsWindow> window;
    bool configured = false;
  };

  std::unique_ptr<SessionUi> session_ui;
  std::unique_ptr<SettingsUi> settings_ui;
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
  }

  void ConfigureSettingsWindowIfNeeded() {
    if (!settings_ui || settings_ui->configured) {
      return;
    }
#if defined(__APPLE__)
    if (NeoSlintConfigureWindow(&settings_ui->window->window(), true, false)) {
      settings_ui->configured = true;
    }
#else
    settings_ui->configured = true;
#endif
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
      settings_ui = std::make_unique<SettingsUi>(sw);
      settings_ui->window->show();
    } else {
      settings_ui->window->show();
    }
    ConfigureSettingsWindowIfNeeded();
    UpdateSettingsState();
#if defined(__APPLE__)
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
        [raw](JsonResult result) {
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
#if defined(__APPLE__)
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
#if defined(__APPLE__)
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
    if (view && session_ui->video_surface->Attach(view)) {
      session_ui->video_attached = true;
    }
#endif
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
#else
    input_capture->SetTargetWindow(nullptr);
#endif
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
    // Do not forward clicks over the floating status bar to the remote host.
    if (event.window_y >=
        event.window_height - kFloatingBarReserveHeight) {
      const double bar_left =
          (event.window_width - kFloatingBarMaxWidth) * 0.5;
      if (event.window_x >= bar_left &&
          event.window_x <= bar_left + kFloatingBarMaxWidth) {
        return;
      }
    }
    const double nx = std::clamp(event.window_x / width, 0.0, 1.0);
    const double ny = std::clamp(event.window_y / height, 0.0, 1.0);
    client::ControllerInputEvent out;
    out.x = static_cast<std::uint16_t>(std::lround(nx * 65535.0));
    out.y = static_cast<std::uint16_t>(std::lround(ny * 65535.0));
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
    (void)session->SendInput(out);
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
    if (settings_ui && (++settings_refresh_ticks_ % 5 == 0)) {
      UpdateSettingsState();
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
      if (input_capture && input_capture_started) {
        input_capture->SetEnabled(false);
      }
    }
  }

  void FocusSession() {
    if (!session_ui) {
      return;
    }
#if defined(__APPLE__)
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
    client::ControllerSessionOptions session_options;
    session_options.server_url = session_ui->server_url;
    session_options.pairing_code = session_ui->pairing_code;
    session_options.participant_id = "controller-" + std::to_string(options.pid);
    session_options.display_name = "NeoDesk Controller";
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
    const std::string server_url =
        Trim(std::string(std::string_view(window->get_server_url())));
    const std::string code =
        Trim(std::string(std::string_view(window->get_join_code())));
    if (server_url.empty() || code.empty()) {
      window->set_connect_error("Server URL and pairing code are required");
      return;
    }
    window->set_connect_error("");
    window->set_join_code("");
    capture_permission_requested_ = false;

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

    auto ui = std::make_unique<SessionUi>(session_window);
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
      ui->video_surface->SetConfig(video_config);
      ui->video_sink =
          std::make_unique<client::VideoSurfaceSink>(*ui->video_surface);
    }

    session_window->on_request_control([this]() { RequestControl(); });
    session_window->on_release_control([this]() { ReleaseControl(); });
    session_window->on_cycle_resolution([this]() { CycleResolution(); });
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
    if (input_capture && input_capture_started) {
      input_capture->SetTargetWindow(nullptr);
      input_capture->SetEnabled(false);
    }
    last_fps_sample_ = std::chrono::steady_clock::time_point{};
    last_fps_frames_ = 0;
    capture_permission_requested_ = false;
    if (session_ui) {
      DetachSessionVideo();
      session_ui->window->hide();
      session_ui.reset();
    }
    window->set_session_open(false);
    window->set_session_summary("");
  }

  void Stop() {
    if (stopped) {
      return;
    }
    stopped = true;
    ui_timer.stop();
    if (input_capture) {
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
  if (!impl->options.default_server_url.empty()) {
    window->set_server_url(
        slint::SharedString(impl->options.default_server_url));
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
