# 零拷贝视频链路架构

> 状态：Phase 1/2/3 已实现；Windows 与 macOS 路径均已通过真实硬件编解码环回验证
> （macOS 原生解码→CVMetalTextureCache 纹理创建与 CPU 回退转换已由自动化测试覆盖；
> 真实窗口上屏效果待在交互桌面目视确认） · 记录于 2026-12-26
>
> 目标：媒体稳态路径上消除 CPU 整帧拷贝、GPU↔CPU 回读/上传和重复格式转换；
> GPU 句柄/引用在采集、编码、解码、显示之间直接传递，必要的转换集中在 GPU
> 上只做一次；任何一段硬件能力不可用时自动回退到 CPU 路径。

## 1. 基本原则

1. **零拷贝是所有权与格式契约问题，不是单一 API 问题。**
   - 原生缓冲通过“句柄 + 持有者（ownership）”传递：`platform::ScreenFrame`
     的 `native_handle`/`buffer_ref`、`neortc::NativeVideoBuffer` 的
     `type`/`handle`/`ownership`、`webrtc::VideoFrameBuffer` 的自定义
     `kNative` 缓冲、`platform::NativeVideoFrame`。
   - 只有持有者释放（`shared_ptr` 引用计数归零 / COM Release / CFRelease）
     时缓冲才能回收或复用。
2. **一次格式/色彩转换。**
   - 桌面 BGRA/R10 → 编码器 NV12：在 GPU `VideoProcessorBlt` 完成（BT.709
     limited，缩放/旋转一并处理）。
   - 解码器输出 NV12 全程保持 NV12；显示端用 shader 把 NV12 转 RGB 上屏。
   - 不再出现 NV12 → I420 → NV12 的往返转换。
3. **每段硬件路径必须有 CPU 回退。**
   - 硬件编码器不存在/初始化失败、MFT 不接受 DXGI 表面、硬件解码器失败、
     D3D11 共享纹理/设备不匹配、VideoProcessor 不支持当前格式等，都要能够
     自动回退到 CPU 流程，且不丢失帧/不崩溃。
   - 原生帧提供 `ToCpuI420()`（公共回退）与内部 `CopyToCpuNv12()`（MF CPU
     输入快速回退），由 `NativeVideoFrameBuffer` 在 Windows 上通过 D3D11
     staging 读回实现。
4. **同步规则显式化。**
   - 同 device/context：依赖命令队列顺序；跨线程/跨 device 使用
     fence / keyed mutex / 共享 NT handle。
   - 纹理池：纹理只有在所有 `VideoFrame` 持有者释放后才能归还复用；
     异步编码器/MFT 持有引用期间不得复用（必要时依赖 fence）。
   - DDA 帧必须在 `ReleaseFrame` 前把内容写入私有池纹理（GPU
     `VideoProcessorBlt`），不把系统桌面纹理直接交给异步消费者。

## 2. 总体架构图

```text
┌──────────────────────────────────────────────────────────────────────────────┐
│                         共享抽象（neortc / platform）                         │
│                                                                              │
│  neortc::VideoFrame ── holds shared_ptr<VideoFrameBuffer>                   │
│    ├─ CPU: I420 / NV12 / BGRA planes                                         │
│    └─ Native: handle_type + handle + ownership(shared_ptr) + dims/format/ts │
│                                                                              │
│  VideoFrameBuffer (internal):                                                │
│    ├─ ToCpuI420()        ← 公共回退（NativeVideoFrameBuffer 各平台实现）      │
│    └─ CopyToCpuNv12()    ← 内部快速回退（D3D11 texture → CPU NV12）           │
│                                                                              │
│  WebRTC bridge (frame_converter):                                            │
│    ToWebRtcVideoFrame()   → NativeWebRtcFrameBuffer(kNative)                 │
│    FromWebRtcVideoFrame() → 优先保留 NativeWebRtcFrameBuffer，不再强制 I420  │
│    GetNeoRtcNativeSource()→ 供硬件编解码器取回原始原生句柄                   │
└──────────────────────────────────────────────────────────────────────────────┘

┌──────────────────────────────── Windows Host（hostd）────────────────────────┐
│                                                                              │
│  IDXGIOutputDuplication::AcquireNextFrame                                    │
│        │  desktopTexture (D3D11, borrowed; ReleaseFrame 前有效)              │
│        ▼                                                                     │
│  [GPU] VideoProcessorBlt ── BGRA/R10 → NV12, scale, rotate, BT.709           │
│        │                                                                     │
│        ▼                                                                     │
│  TexturePool (NV12: RENDER_TARGET | SHADER_RESOURCE)                         │
│    lease = pool.Acquire(w,h)  → buffer_ref 持有 lease，析构时归池            │
│        │  ScreenFrame{ NativeFrameKind::D3D11Texture,                       │
│        │               native_handle=ID3D11Texture2D*,                      │
│        │               buffer_ref=lease (shared_ptr<const void>),           │
│        │               data=nullptr, format=NV12 }                          │
│        ▼                                                                     │
│  HostSession::HandleCapturedFrame → VideoFrame::FromNative("d3d11_texture")  │
│        ▼                                                                     │
│  FrameScheduler（latest-frame 合并；shared_ptr 扇出给 N 个 peer）             │
│        ▼                                                                     │
│  VideoPublisher → ToWebRtcVideoFrame → NativeWebRtcFrameBuffer (kNative)     │
│        ▼                                                                     │
│  MediaFoundationEncoder (hardware MFT)                                       │
│    ├─ 原生路径（已实现）: D3D11-aware MFT + DXGI device manager，             │
│    │    MFCreateDXGISurfaceBuffer 直接输入纹理（无 CPU 拷贝）；支持异步 V2     │
│    │    MFT（NeedInput/HaveOutput 事件）与同步 MFT                            │
│    └─ CPU 回退: CopyToCpuNv12(staging Readback) 直接写入 IMFMediaBuffer      │
│        （每条路径初始化/配置/处理失败自动 fallback 到 CPU MFT 或软件编码）     │
│                                                                              │
│  光标：Windows 使用独立 cursor 通道（control.cursor.*），视频帧保持干净；     │
│        不再在 CPU 上合成光标；capture_cursor=true 时走 CPU 路径回退。         │
└──────────────────────────────────────────────────────────────────────────────┘

┌──────────────────────────── Windows Controller（neodesk）────────────────────┐
│                                                                              │
│  WebRTC receive → decoder                                                     │
│    ├─ 原生路径（已实现）: D3D11-aware MF 解码器（共享 D3D11 device）→         │
│    │    ID3D11Texture2D (NV12, 可能 macroblock padded) → 按 display aperture  │
│    │    裁剪可见区域 → native VideoFrame（ownership 持有 ComPtr/IMFSample）   │
│    │    → 自定义 kNative WebRTC VideoFrameBuffer                             │
│    │    → FromWebRtcVideoFrame 保留 native                                   │
│    └─ CPU 回退: 软件/硬件解码 → I420 → FromWebRtcVideoFrame 包装              │
│        ▼                                                                     │
│  RemoteVideoTrack → dispatcher → VideoSurfaceSink::ToNativeVideoFrame         │
│        ▼                                                                     │
│  D3D11VideoSurface:                                                          │
│    ├─ Native D3D11Texture (NV12/BGRA): 两个 SRV (R8/R8G8)，shader 直接采样、 │
│    │    按可见区/纹理尺寸缩放 UV（裁剪 padding）、做 YUV→RGB 后画到           │
│    │    flip-model swapchain（零 CPU 拷贝）；同 device 直接引用；             │
│    │    跨 device 共享 NT handle + keyed mutex/fence 尚未实现（回退/丢弃）    │
│    └─ CPU I420 回退: 复制到 CpuFrameBuffer → 动态 R8 纹理上传 → shader        │
│                                                                              │
│  光标：独立协议由 UI（Slint）叠加绘制，不在视频帧内；本地指针隐藏。           │
└──────────────────────────────────────────────────────────────────────────────┘

┌────────────────────────────── macOS Host（hostd）────────────────────────────┐
│  ScreenCaptureKit → CVPixelBuffer (IOSurface-backed NV12, showsCursor)       │
│    → ScreenFrame{buffer_ref=retain(CVPixelBuffer), native_kind=CvPixelBuffer}│
│    → FromNative → FrameScheduler → ToWebRtcVideoFrame (kNative)              │
│    → VideoToolboxEncoder: VTCompressionSessionEncodeFrame(CVPixelBuffer)     │
│    （原生路径；尺寸不匹配/非原生时 CreatePixelBufferForFrame + 转换回退）     │
└──────────────────────────────────────────────────────────────────────────────┘

┌───────────────────────────── macOS Controller（neodesk）─────────────────────┐
│  VideoToolbox decode → CVImageBuffer (CVPixelBuffer, IOSurface NV12)         │
│    ├─ 原生路径（已实现并验证）: retain CVPixelBuffer →                      │
│    │    native VideoFrame → FromWebRtcVideoFrame 保留 native →               │
│    │    NativeFrameKind::CvPixelBuffer → MetalVideoSurface:                  │
│    │    CVMetalTextureCacheCreateTextureFromImage → MTLTexture 直接采样 →     │
│    │    CAMetalLayer（零 CPU 拷贝；解码 attrs 开启 MetalCompatibility）      │
│    └─ CPU 回退: NV12→I420 → CPU I420 上传为 CVPixelBuffer → Metal 路径       │
└──────────────────────────────────────────────────────────────────────────────┘
```

## 3. 当前代码与目标差距（拷贝点清单）

### Windows Host

| 步骤 | 位置 | 现状 |
|---|---|---|
| DDA 桌面纹理 → VideoProcessor NV12 | `screen_capture_dxgi.cpp` `GpuNv12Converter` | 已实现 GPU 转换到池化 NV12 纹理（一次 GPU 转换） |
| GPU→CPU 回读 + 逐行 memcpy 到 vector | 同上 | 原生路径已删除；仅 CPU 回退/`capture_cursor=true` 保留 staging 读回 |
| CPU 光标合成 + `last_clean_nv12` 整帧副本 | 同上 | Windows 默认走独立 cursor 协议；仅 CPU 回退/`capture_cursor=true` 存在 |
| `VideoFrame::FromNV12` `CopyPlane` | `video_frame.cpp` | 原生路径使用 `FromNative` 零拷贝；CPU 回退才复制 |
| `CopyNv12FromFrame` → `IMFMediaBuffer` | `hardware_video_codec_win.cpp` | 硬件 MFT 原生路径用 `MFCreateDXGISurfaceBuffer` 直接输入 D3D11 纹理；CPU 回退读回 NV12 到 `IMFMediaBuffer` |
| `VideoToolboxEncoder` | `hardware_video_codec_mac.mm` | 已消费原生 `CVPixelBuffer`；CPU 回退保持 |

### Windows Controller

| 步骤 | 位置 | 现状 |
|---|---|---|
| MF 硬件解码输出 NV12 sample | `hardware_video_codec_win.cpp` | D3D11-aware MFT 原生输出 `ID3D11Texture2D`（NV12 纹理数组），按 display aperture 裁剪后包装 native；CPU 回退保留 `NV12ToI420` |
| `FromWebRtcVideoFrame` | `frame_converter.cpp` | 优先保留 native source，CPU I420 零拷贝包装 |
| `VideoSurfaceSink::ToNativeVideoFrame` | `video_presenter.cpp` | 映射 `D3D11Texture`/`CvPixelBuffer` native（含 subresource） |
| `D3D11VideoSurface` | `video_surface_d3d11.cpp` | 同 device 原生 D3D11Texture NV12/BGRA SRV 直接采样显示，支持裁剪 UV 缩放与纹理数组 slice；CPU I420 回退保留 |
| `MetalVideoSurface` | `video_surface_metal.mm` | 已有 CVPixelBuffer `CVMetalTextureCache` 零拷贝分支；VideoToolbox 解码器已直接输出原生 CVPixelBuffer（`neortc_native_codec_mac_test` 验证 IOSurface/Metal 兼容与纹理创建） |

## 4. 回退策略矩阵

| 条件 | 行为 |
|---|---|
| DXGI 采集不支持/失败/无交互桌面 | 保持现有 CPU/错误路径；不启用 native |
| VideoProcessor 不可用、格式不支持、NV12 池纹理创建失败 | `gpu_failed=true`，回退 CPU 采集（staging 读回 + 缩放/转换） |
| `prefer_native_gpu_frames=false` 或 `capture_cursor=true` | 不启用 native 帧，走现有 CPU 帧路径 |
| 硬件编码器不存在/初始化失败/MFT 非 D3D11-aware | `FallbackVideoEncoder` 回退 OpenH264 / MF CPU 输入；native 帧通过 `CopyToCpuNv12` 或 `ToCpuI420` 转 CPU |
| 原生帧类型未知或无 CPU 转换能力 | `ToCpuI420` 返回 `NotSupported`，编码器回退/丢弃并记录 |
| 硬件解码器不存在/失败 | 回退 FFmpeg 软件解码（I420）→ 现有 CPU 显示上传 |
| Surface 与解码纹理不同 device 且未共享 | 丢弃当前帧或回退 CPU 路径（后续实现共享 NT handle + keyed mutex/fence） |
| device removed / resize / rotation 变化 | 重建捕获/纹理池/解码器/表面资源，放弃在途缓存 |

## 5. 实施阶段

- **Phase 1（已实现并完成 Windows 构建/测试验证）**
  - 本文件与架构图；
  - neortc 共享层：Windows `NativeVideoFrameBuffer::ToCpuI420` 与内部
    `CopyToCpuNv12` D3D11 staging 回退；`FromWebRtcVideoFrame` 保留 native；
    `ToWebRtcVideoFrame` 支持 rtp_timestamp/color_space；
  - Windows DXGI 采集：NV12 池化 D3D11 纹理直接由 VideoProcessor 输出，
    `ScreenFrame` 交付 `NativeFrameKind::D3D11Texture`，无 native 条件时完整
    CPU 回退；
  - Windows `MediaFoundationEncoder` CPU 回退直接读回 native NV12 到
    `IMFMediaBuffer`（`supports_native_handle=true` 避免 WebRTC 提前转 I420）；
  - HostSession 启用 Windows native 采集选项；
  - 单测：native frame 保留、Windows D3D11 读回回退、采集 native 路径。
- **Phase 2（已实现；Windows / macOS 已验证）**
  - Windows Controller：D3D11-aware MF 解码器（共享 D3D11 device，经
    `RuntimeConfig::gpu_device` 传入）输出原生 NV12 纹理；`FromWebRtcVideoFrame`
    保留 native，`video_presenter` 传递 subresource，`D3D11VideoSurface` 原生 SRV
    采样显示；共享 device 复用失败时回退 CPU/软件解码；
  - macOS Controller：`VideoToolboxDecoder::OnDecoded` retain `CVPixelBuffer`
    形成 native frame 直通 `MetalVideoSurface`（NV12/BGRA，解码 attrs 开启
    `kCVPixelBufferMetalCompatibilityKey`），失败/无 Metal 时回退 CPU I420。
- **Phase 3（已实现；Windows 已验证）**
  - Windows Host 硬件 MFT 原生 DXGI 纹理输入（D3D11-aware MFT +
    `IMFDXGIDeviceManager` + `MFCreateDXGISurfaceBuffer`），支持异步 V2 MFT
    的 `METransformNeedInput`/`METransformHaveOutput` 事件驱动；MFT 完成
    `STREAM_CHANGE` 重协商后等待下一次 `HaveOutput` 再取输出；
  - 设备共享抽象：`RuntimeConfig::gpu_device`（`NativeDevice`）由 Host 采集器 /
    Controller `VideoSurface` 提供，同一 `ID3D11Device` 贯穿采集、编码、解码与显示；
    编码/解码失败逐级回退（原生 MFT → CPU 输入/输出 MFT → 软件编解码）；
  - 关键兼容性修复：
    - Windows 录制/解码 macroblock padding：通过输出 media type 的
      `MF_MT_MINIMUM_DISPLAY_APERTURE` 计算可见区域（如 320×180 / 320×192），
      native frame 使用可见宽高，Surface shader 按 `visible/texture` 缩放 UV，
      CPU 读回按纹理实际高度定位 UV 平面并支持纹理数组 subresource；
    - Microsoft H.264 解码器 MFT 默认缓存约 20 帧才输出（即使 Baseline 无
      B 帧）；必须在 `SetInputType`/`SetOutputType` 之前通过 `ICodecAPI` 设置
      `CODECAPI_AVLowLatencyMode`，且该 MFT 要求 `VT_UI4` 而非 `VT_BOOL`；设置
      后输出延迟降为 0 帧。`SetCodecApiBool` 已兼容两种 VARIANT 类型。
- **后续优化（未实现）**
  - 跨 device 共享纹理（shared NT handle + keyed mutex/fence）；
  - 纹理池/fence 细粒度回收、性能度量与诊断指标（copy/readback 计数）。

## 6. 验收标准与验证结果

- Windows Host 稳态路径（硬件编码可用）：DDA → GPU VideoProcessor → 池化
  NV12 纹理 → 编码器，无 CPU 逐帧拷贝/回读；已由 `neortc_native_codec_win_test`
  在真实 Intel QSV 异步编码 MFT + Microsoft D3D11 解码 MFT 上验证原生帧环回；
- Windows Host CPU 回退：只发生一次 staging 读回，无额外中转 vector 拷贝；
  `neortc_engine_loopback_test` 的软件/CPU 组合测试覆盖；`video_frame_test`
  验证 cropped NV12 纹理数组读回与 subresource/UV 平面定位；
- 所有测试（loopback、hostd real session、platform capture/surface）通过；
- macOS Host 保持 Camera→VideoToolbox 零拷贝；macOS Controller 解码→Metal
  显示无 CPU 中转已实现，并在 macOS 上通过构建与自动化测试验证：
  `neortc_native_codec_mac_test` 走通原生 CVPixelBuffer → VideoToolbox 编码 →
  WebRTC → VideoToolbox 硬件解码 → 原生 CVPixelBuffer → VideoSink 环回，确认
  解码帧为 `cvpixelbuffer` 原生 NV12、IOSurface-backed、Metal-compatible
  （`CVMetalTextureCacheCreateTextureFromImage` 生成 Y/UV 纹理成功）、持有期间
  跨帧不被回收，且 `ToCpuI420` 回退保留图像内容；`neortc_engine_loopback_test`
  的硬件解码用例接受原生帧并验证 CPU 回退；`neodesk_platform_video_surface_test`
  验证 Metal 表面对原生 CVPixelBuffer 的提交、retain 与统计；真实窗口上屏
  效果待在交互桌面目视确认；
- `docs/architecture/remote-control.md`、`screen-capture.md`、`neortc.md`
  与本文件状态保持同步。
