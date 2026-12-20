# 屏幕采集（Screen Capture）

> 状态：macOS v0 已实现（ScreenCaptureKit）· 记录于 2026-12-20
>
> 接口：`src/platform/screen_capture.h`；实现：`src/platform/macos/screen_capture_screencapturekit.mm`。

## 1. 定位与分层

- `platform` 提供与业务无关的屏幕采集抽象与各平台原生实现；不依赖 NeoRtc、协议或 UI。
- `hostd` 负责采集生命周期（被控开启时启动、被控关闭或 hostd 停止时停止），当前回调丢弃帧，后续接入 hostd 帧调度/背压与 NeoRtc 编码管线。
- 输出保留平台原生 `CVPixelBuffer`（IOSurface-backed），避免 CPU 拷贝；`ScreenFrame::buffer_ref` 以引用计数维持句柄生命周期。

## 2. 公共接口（`platform/screen_capture.h`）

- `ListDisplays()`：枚举活动显示器（`DisplayInfo`：平台 ID、逻辑位置/尺寸、原生像素宽高、scale、是否主屏）。
  - macOS 使用 CoreGraphics；像素尺寸取自 `CGDisplayModeGetPixelWidth/Height`（兼容“看起来像”缩放模式）。
- 权限辅助：`HasScreenCapturePermission()` / `RequestScreenCapturePermission()`（macOS TCC Screen Recording）。
- `ScreenCaptureConfig`：目标显示器（空 = 主屏）、最大宽高（默认 1920×1080，0 表示不限）、最大帧率（默认 30）、是否采集光标、像素格式（NV12 默认 / BGRA8）。
- `ScreenCapturer`：
  - `Start(config, on_frame, on_error)`：同步启动；校验配置 → 检查权限 → 解析显示器与输出尺寸（保持宽高比并取偶数）→ 启动流。
  - 帧回调在采集内部线程触发，不得阻塞；`Stop()` 不得从回调中调用。
  - `Stop()`：停止流、移除输出、排空回调队列；`Stats()`/`Config()` 在 Stop 后仍可查询。
  - `ScreenFrame`：格式、原生句柄、保活引用、宽高、两个 plane stride、帧序号、Host 单调时钟时间戳、display ID。
- 非 Apple 平台当前返回 `Unsupported`（Windows DXGI Desktop Duplication / Linux PipeWire xdg-desktop-portal 待实现）。

## 3. macOS 实现（ScreenCaptureKit）

- `SCShareableContent` 查找目标 `SCDisplay`，`SCContentFilter initWithDisplay:excludingWindows:@[]`。
- `SCStreamConfiguration`：`width/height` 为像素输出尺寸，`minimumFrameInterval = 1/max_fps`，`pixelFormat` 为 `420v`（NV12 video range）或 `BGRA`，`showsCursor` 对应配置，`queueDepth = 4`，`capturesAudio = NO`。
- 输出线程：私有串行 GCD 队列；`didOutputSampleBuffer` 中取 `CMSampleBufferGetImageBuffer`，retain `CVPixelBuffer` 后封装为 `ScreenFrame` 并回调。
- 流异常停止通过 `stream:didStopWithError:` 回调 `on_error` 并标记失败。
- 权限不足时 `Start` 返回 `PermissionDenied`，不主动触发系统弹窗；调用方（UI/引导流程）可显式调用 `RequestScreenCapturePermission()`。
- 启动/停止使用信号量同步 `getShareableContent` / `startCapture` / `stopCapture`，带超时；`Stop` 通过 `dispatch_sync` 排空输出队列，避免回调在返回后继续访问资源。
- 已用 `examples/slint_video_metal --capture` 验证 ScreenCaptureKit → CVPixelBuffer（NV12）→ `VideoSurface` Metal 零拷贝实时镜像显示。
- 已用 `examples/slint_video_metal --loopback` 验证真实采集帧 → `neortc::VideoFrame::FromNative` → H.264 编码 → 解码 →
  `VideoSurface`（解码后的 CPU I420 上传为 IOSurface NV12 后进入 Metal 纹理缓存）本机回环显示。

## 4. hostd 集成

- 本地调试模式（未配置 `--server-url`）：开启被控即启动默认采集（主屏、1920×1080 上限、30fps、NV12）；
  关闭被控或 hostd 停止时停止并释放采集器。
- 真实 Host 模式（配置 `--server-url`）：Controller 通过配对码加入并建立 NeoRtc 会话后启动采集；采集帧经
  `hostd::FrameScheduler`（最新帧合并、过载丢弃计数）送入 NeoRtc `VideoPublisher` 编码；Controller 断开 /
  关闭被控 / hostd 停止时停止采集。详见 `docs/architecture/remote-control.md`。
- `host.status` / `host.state_changed` 状态快照新增 `capture`：
  - `state`：`disabled` / `running` / `permission_denied` / `failed`
  - `width` / `height` / `captured_frames` / `delivered_frames` / `error`
- UI 底部状态栏展示 `capture` 状态徽章；权限不足或采集失败在 Hero 状态文案中提示。
- 测试：`src/platform/tests/screen_capture_test.cpp`（显示器枚举、非法参数、真实采集帧验证）、`src/hostd/tests/hostd_service_test.cpp`（注入 Fake 采集器验证启停生命周期）。

## 5. 待办

- 采集帧接入 hostd 帧调度/背压（最新帧合并、过载丢帧）与 NeoRtc 编码管线。
- 采集目标选择（指定显示器、单窗口、区域裁剪）与排除 host 自身窗口。
- macOS 屏幕权限引导流程（主程序 UI 展示与请求授权、TCC 归属验证）。
- Windows（DXGI Desktop Duplication）/ Linux（PipeWire + xdg-desktop-portal）实现。
- 系统音频采集（v0 暂不做音频）。
