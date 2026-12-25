# 屏幕采集（Screen Capture）

> 状态：macOS（ScreenCaptureKit）与 Windows（DXGI Desktop Duplication）已实现 · 记录于 2026-12-20
>
> 接口：`src/platform/screen_capture.h`；实现：`src/platform/macos/screen_capture_screencapturekit.mm`、`src/platform/windows/screen_capture_dxgi.cpp`。

## 1. 定位与分层

- `platform` 提供与业务无关的屏幕采集抽象与各平台原生实现；不依赖 NeoRtc、协议或 UI。
- `hostd` 负责采集生命周期（被控开启时启动、被控关闭或 hostd 停止时停止），当前回调丢弃帧，后续接入 hostd 帧调度/背压与 NeoRtc 编码管线。
- 输出保留平台原生 `CVPixelBuffer`（IOSurface-backed），避免 CPU 拷贝；`ScreenFrame::buffer_ref` 以引用计数维持句柄生命周期。

## 2. 公共接口（`platform/screen_capture.h`）

- `ListDisplays()`：枚举活动显示器（`DisplayInfo`：平台 ID、逻辑位置/尺寸、原生像素宽高、scale、是否主屏）。
  - macOS 使用 CoreGraphics；像素尺寸取自 `CGDisplayModeGetPixelWidth/Height`（兼容“看起来像”缩放模式）。
- 权限辅助：`HasScreenCapturePermission()` / `RequestScreenCapturePermission()`（macOS TCC Screen Recording）。
- `ScreenCaptureConfig`：目标显示器（空 = 主屏）、最大宽高（默认 1920×1080，0 表示不限）、最大帧率（默认 30）、是否采集光标、像素格式（NV12 默认 / BGRA8）、`prefer_native_gpu_frames`（Windows 优先交付池化 D3D11 NV12 原生纹理，不可用时自动回退 CPU 帧）。
- `ScreenCapturer`：
  - `Start(config, on_frame, on_error, on_cursor)`：同步启动；校验配置 → 检查权限 → 解析显示器与输出尺寸（保持宽高比并取偶数）→ 启动流。`on_cursor` 可选，用于独立光标通道（`ScreenCursor`：可见性、位图左上角/显示器像素尺寸、shape id、宽高/hotspot、形状变化时携带 BGRA8 straight-alpha 位图）。
  - 帧回调在采集内部线程触发，不得阻塞；`Stop()` 不得从回调中调用。
  - `Stop()`：停止流、移除输出、排空回调队列；`Stats()`/`Config()` 在 Stop 后仍可查询。
  - `ScreenFrame`：格式、原生句柄、保活引用、宽高、两个 plane stride、帧序号、Host 单调时钟时间戳、display ID。
- Windows 使用 DXGI Desktop Duplication（优先 `IDXGIOutput5::DuplicateOutput1`，回退 `DuplicateOutput`）；Linux 暂返回 `Unsupported`（PipeWire xdg-desktop-portal 待实现）。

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
  关闭被控 / hostd 停止时停止采集。Windows Host 启用 `prefer_native_gpu_frames` 并关闭视频内嵌光标后，
  `ScreenFrame` 以 `NativeFrameKind::D3D11Texture` 交付池化 NV12 纹理，`HostSession` 直接走
  `neortc::VideoFrame::FromNative("d3d11_texture")` 零拷贝路径；硬件路径不可用时自动回退 CPU 帧/回读转换。
  详见 `docs/architecture/remote-control.md` 与 `docs/architecture/zero-copy.md`。
- `host.status` / `host.state_changed` 状态快照新增 `capture`：
  - `state`：`disabled` / `running` / `permission_denied` / `failed`
  - `width` / `height` / `captured_frames` / `delivered_frames` / `error`
- UI 底部状态栏展示 `capture` 状态徽章；权限不足或采集失败在 Hero 状态文案中提示。
- 测试：`src/platform/tests/screen_capture_test.cpp`（显示器枚举、非法参数、真实采集帧验证）、`src/hostd/tests/hostd_service_test.cpp`（注入 Fake 采集器验证启停生命周期）。

## 5. Windows 实现（DXGI Desktop Duplication）

- 设备与输出：按目标显示器所在 adapter 创建 D3D11 device；优先 `IDXGIOutput5::DuplicateOutput1`（请求 `B8G8R8A8_UNORM` / `R10G10B10A2_UNORM`），不可用时回退 `DuplicateOutput`。
- GPU 转换与原生帧：通过 `ID3D11VideoProcessor` 在 GPU/视频引擎上完成 BGRA/R10 → NV12 的缩放与色彩空间转换（BT.709 limited）。
  - 原生路径（`prefer_native_gpu_frames=true`、NV12、`capture_cursor=false` 且 VideoProcessor 可用）：VideoProcessor 直接输出到 **池化 D3D11 NV12 纹理**（`D3D11_BIND_RENDER_TARGET`，部分驱动支持再加 `SHADER_RESOURCE`），`ScreenFrame` 以 `NativeFrameKind::D3D11Texture` 交付，`buffer_ref` 持有纹理租约（最后一个引用释放后纹理归池复用）；无 staging 回读、无 CPU 拷贝。
  - CPU 回退：原生不可用/失败、`prefer_native_gpu_frames=false` 或 `capture_cursor=true` 时，保持原有 staging 回读到 CPU/BGRA/NV12 路径（VideoProcessor 不可用或格式不支持时回退 CPU 双线性缩放 + NV12 转换）。
- 鼠标光标：DDA 返回的独立指针形状既可合成到 NV12 帧（`capture_cursor=true`），也可通过 `on_cursor` 独立上报（`capture_cursor=false`，Host 使用该路径走 `control.cursor.*` 协议）；支持 COLOR / MASKED_COLOR / MONOCHROME 光栅化，形状变化才携带位图，位置/可见性变化仅发状态；关闭 `capture_cursor` 且只有指针变化的帧直接跳过、不触发编码。
- 旋转：按 `DXGI_OUTPUT_DESC.Rotation` 处理 90/180/270 度旋转；输出尺寸按旋转后的桌面尺寸计算。
- 错误恢复：`DXGI_ERROR_ACCESS_LOST` 时释放并重新创建 duplication，更新旋转状态；无法恢复时回调错误并停止。
- 测试：`neodesk_platform_screen_capture_test` 在有交互桌面的 Windows 上验证采集；SSH/session 0 环境无桌面时跳过真实采集测试，仍验证参数校验、显示器枚举失败路径和权限查询。

## 6. 待办

- 采集目标选择（指定显示器、单窗口、区域裁剪）与排除 host 自身窗口。
- macOS 屏幕权限引导流程（主程序 UI 展示与请求授权、TCC 归属验证）。
- macOS 光标也改为独立指针通道（当前为视频内嵌 `embedded` 模式，Controller 隐藏本地指针）；Windows 光标位置更新按采集帧节奏检查，后续可改为即时 pointer-only 通知。
- Linux（PipeWire + xdg-desktop-portal）实现。
- 系统音频采集（v0 暂不做音频）。
