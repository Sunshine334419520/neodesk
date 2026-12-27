# NeoRtc 设计文档（草稿，讨论中）

> 状态：草稿（部分已确认，公共 API 细节仍在讨论） · 记录于 2026-12-19
>
> 相关：`docs/adr/0002-neortc-sdk.md`、`docs/adr/0007-webrtc-source-management.md`

## 1. 定位与边界

NeoRtc 是 NeoDesk 的第一方 C++20 RTC SDK：在固定版本的上游 WebRTC 之上，
提供面向远程桌面 / 实时协作场景的稳定 C++ API、线程模型与扩展点。

**负责**：Runtime/Session 生命周期、SDP/ICE 原语、DataChannel、外部帧视频发布与解码输出、统计与日志、
可插拔信令接口、面向远程桌面的媒体调优档位。

**不负责**：屏幕采集、输入注入、权限/控制租约、业务会话模型、信令协议的具体 JSON 定义
（这些属于 Neodesk 的 `platform/`、`hostd/`、`client/`、`protocol/`、`signaling/`）。

**对外形态**：`namespace neortc`，C++20，无 C ABI；公共头文件只依赖标准库与共享基础库 `neobase`（header-only）；
pimpl 隔离 libwebrtc 头文件与宏；顶层目录 `src/neortc/`，可独立 `cmake -S neortc` 构建。

### v0 功能范围（已确认）

- P2P 会话、手动 SDP/ICE 信令原语 + 简单的 P2P 信令便捷层。
- DataChannel（可靠有序 / 最大重传等参数映射）。
- 视频发布：外部推帧（CPU 帧先行 + 平台原生帧扩展），硬件 H.264 编码优先，解码帧经 VideoSink 输出。
- 统计、日志、错误模型、线程安全生命周期。
- **v0 不做音频**（仅保留接口位置，后续版本加入）。
- **API 异步风格**：事件/回调模型（方法调用立即返回，结果经订阅事件 + `Executor` 回调）；v0 不提供协程 `Task<T>` API。
- **视频帧**：API 同时支持 CPU 帧与平台原生（GPU）帧；Windows 支持 D3D11 NV12/BGRA 纹理，macOS 支持 CVPixelBuffer/IOSurface；编解码与显示均可走原生句柄零拷贝，并提供 CPU 转换/软件编解码回退。

## 2. WebRTC 基线与构建

- 上游固定基线见 `src/neortc/webrtc.version`：当前 pin `fde5e09f6f84aa74cf6c1af473e86a576600a532`
  （`refs/branch-heads/8226`，2026-12-15）。
- 一键拉取/打补丁/构建由 `src/neortc/tools/bootstrap_webrtc.py` 在 neortc 构建时自动触发；
  不复制 WebRTC 源码进仓库，不使用本机已有 WebRTC；补丁策略见 `src/neortc/patches/README.md`。
- 当前 GN 参数（`bootstrap_webrtc.py` 中的 `gn_args()`）。重点与建议：

| 参数 | 当前值 | 说明 |
|---|---|---|
| `is_debug` | `false` | Release 构建 |
| `symbol_level` | `1` | 保留基本符号，便于排查；可后续调 0 减体积 |
| `rtc_include_tests` / `rtc_build_examples` / `rtc_build_tools` | `false` | 关闭测试/示例/工具，显著减少构建时间与体积 |
| `proprietary_codecs` | `true` | standalone 构建下开启专有编解码的前提 |
| `rtc_use_h264` | `true` | 开启 H.264（`WEBRTC_USE_H264`，OpenH264 编码 + FFmpeg H264 解码）；standalone 下由 `proprietary_codecs` 推导 |
| `ffmpeg_branding` | `"Chrome"` | **必须**：FFmpeg 需 Chrome branding 才包含 H.264 解码器，否则 `H264DecoderImpl::Configure` 失败 |
| `rtc_use_h265` | 默认随 `proprietary_codecs` 开启 | **建议显式设为 `false`**：v0 不需要 H.265，减少构建量/体积与专利复杂度 |
| `rtc_enable_sctp` / `rtc_build_dcsctp` | 默认 `true` | **必须保持开启**：DataChannel 依赖 SCTP |
| `rtc_enable_protobuf` | 默认 `true` | 当前保留；后续可评估关闭以减少构建量 |
| `rtc_build_ssl` | 默认 `true` | 使用内置 BoringSSL，保持自包含 |
| `rtc_include_builtin_audio_codecs` / `rtc_include_internal_audio_device` | 默认 `true` | v0 不做音频，但先保留默认值降低风险，首次跑通后再评估裁剪 |
| `rtc_enable_win_wgc` | `false` | NeoDesk 使用 `platform/` 自带屏幕采集；WebRTC Windows Graphics Capture 未使用，且依赖较新 SDK 的 WinRT 接口 |
| `rtc_rust` | `false` | 关闭上游 Rust 组件，避免 `libwebrtc.a` 依赖额外 rlib 输入，保持静态库自包含 |
| `use_custom_libcxx` | `false` | 使用系统 libc++（`std::__1`），与 CMake 构建的 Neodesk 目标保持同一 std ABI |
| `clang_use_unsafe_buffers_plugin` | `false` | 非 custom libc++ 时关闭 Chromium unsafe-buffers 插件，避免系统头文件触发 `-Werror` |
| `is_component_build` | 不支持 | WebRTC standalone 不支持 component build；目标 `webrtc` 为完整静态库 `libwebrtc.a` |
| Windows `is_clang` | 默认 `true` | 使用 WebRTC DEPS 提供的 Chromium clang-cl；`rtc_use_h264` 在 Windows 上不支持 MSVC |
| Windows CRT | 动态 CRT（`/MD`，由补丁 0003 配置） | 与 NeoDesk 顶层 Release 构建及 Slint MSVC 预编译运行库（MSVCP140/VCRUNTIME140）保持一致，避免同一进程链接两套 CRT |
| Windows SDK | 自动探测已安装版本 | 补丁 0001/0002 允许 `bootstrap_webrtc.py` 通过 `NEORT_WINDOWS_SDK_VERSION` 选择本机 SDK；0002 以 `NTDDI_WIN10_NI` 为基线，兼容 Windows SDK 10.0.22621 及更新版本 |

注意事项：

- 硬件 H.264 编解码由 NeoRtc 自己实现并注入 `VideoEncoderFactory` / `VideoDecoderFactory`：
  - macOS：VideoToolbox C API（`VTCompressionSession` / `VTDecompressionSession`），支持直接消费 `CVPixelBuffer` 原生帧，解码输出保留原生 CVPixelBuffer；
  - Windows：Media Foundation 硬件 MFT（`MFTEnumEx(..., MFT_ENUM_FLAG_HARDWARE, ...)`；解码原生路径允许 D3D11-aware 内置 MFT），支持共享 `ID3D11Device`（`RuntimeConfig::gpu_device`）、`IMFDXGIDeviceManager`、`MFCreateDXGISurfaceBuffer` 原生输入/输出、异步 V2 MFT 事件循环；输出按 `MF_MT_MINIMUM_DISPLAY_APERTURE` 裁剪可见区域；
  - Microsoft H.264 解码 MFT 需在媒体类型协商前通过 `ICodecAPI` 设置 `CODECAPI_AVLowLatencyMode`（该 MFT 使用 `VT_UI4`），否则会缓存约 20 帧才输出；
  - 统一由 `FallbackVideoEncoder` / `FallbackVideoDecoder` 包装：硬件初始化/配置失败时自动回退 CPU 输入/输出 MFT 或 OpenH264 / FFmpeg 软件实现。
- 控制开关位于 `RuntimeConfig::video`（`VideoCodecConfig`）：`hardware_encoder` / `hardware_decoder`，默认均为 `true`；Hostd/Controller 通过各自 Runtime 配置传入，设置界面可分别切换。
- 解码原生帧通过自定义 `kNative` WebRTC buffer 与 `FromWebRtcVideoFrame` 保留到 `VideoSink` / `VideoSurface`（Windows D3D11 VideoSurface / macOS Metal VideoSurface）；CPU 回退仍以 I420 输出。详见 `docs/architecture/zero-copy.md`。
- H.264 涉及专利/许可（OpenH264、FFmpeg）；对外分发前需评估。
- 我们自己的 C++ 代码默认开启 RTTI/异常编译；libwebrtc 默认关闭，pimpl 边界两侧不传播异常与 RTTI 使用。
- `gn` / `ninja` 使用 WebRTC DEPS 自带的 `buildtools/<platform>/gn` 与 `third_party/ninja/ninja`。

## 3. 内部结构与分层

```text
src/neortc/
├── include/neortc/          # 公共头文件（仅标准库）：types/runtime/session/video/data_channel/signaling/stats
├── src/
│   ├── engine/              # RuntimeImpl, SessionImpl, PeerConnection 观察者, VideoTrackSource,
│   │                        # RemoteVideoTrack, DataChannelImpl, Stats
│   ├── media/               # VideoFrame、帧转换、编码/解码器工厂、Profile 映射
│   ├── signaling/           # SignalingTransport 接口 + P2P 便捷会话
│   ├── internal/            # TaskQueue、Executor、日志桥接、线程桥
│   └── webrtc_include.h   # 集中包含 libwebrtc 头文件
├── tests/{unit,loopback,support}/
├── examples/
├── cmake/                   # WebRTC.cmake：触发 bootstrap 并导出产物路径
├── patches/
└── CMakeLists.txt
```

依赖方向：`engine → media/internal → libwebrtc`；`signaling` 只依赖公共类型；
公共头文件不包含内部头文件。

## 4. 线程模型

**NeoRtc 负责完整的内部线程模型与公共 API 线程契约，业务端只管自己的线程与可选的 `Executor`。**

### 4.1 线程清单（`Runtime` 拥有）

- `neortc-network`、`neortc-worker`、`neortc-signaling`：`webrtc::Thread` 创建，传给 `PeerConnectionFactoryDependencies`。
- `neortc-callback`：默认事件线程，由 `webrtc::TaskQueue` 实现；业务注入 `Executor` 时不创建默认线程。

### 4.2 线程原语与抽象

- 直接使用 libwebrtc 自带设施：`webrtc::Thread`（PostTask/BlockingCall/IsCurrent）、
  `webrtc::TaskQueue` / `TaskQueueFactory`、`webrtc::PendingTaskSafetyFlag` / `SafeTask`。
- 不引入第三方线程框架（不用 Chromium //base、Asio、Folly 等）。
- 内部薄接口 `internal::TaskQueue`（`Post`、`PostDelayed`、`IsCurrent`）包装 `webrtc::TaskQueue`；
  单元测试可替换为同步的手动队列以确定性验证事件顺序。
- 投递任务一律绑定 safety flag，对象析构/关闭后排队任务自动失效。

### 4.3 API 线程契约

- 公共方法任意线程可调用；内部通过 signaling 线程的 PostTask/BlockingCall 切线程。
- 用户回调绝不在 libwebrtc 内部线程上执行，全部经 `Executor` 派发（未注入时使用默认回调线程）。
- 每个 Session 拥有串行事件队列：同一 Session 的回调严格按序、不并发，即使注入的 Executor 是多线程线程池。
- 回调内可安全再调用 NeoRtc 的非阻塞 API；`Subscription` 取消、`Close`、析构线程安全。
- 视频：`VideoPublisher::PushFrame` 任意线程可调、过载丢帧不阻塞；
  远端解码帧在内部 sink 做“只保留最新帧 + 一个待派发任务”的合并后经 Executor 回调。
- 关闭顺序：`Session::Close()` 先撤销未派发事件 → 关闭 PeerConnection → 等待内部任务完成；
  `Runtime` 析构要求所有 Session 已关闭/销毁，内部以共享状态 + 弱引用防悬挂。

## 5. 公共 API（已定稿）

```cpp
// src/neortc/include/neortc/error.h（已定稿）
// enum class ErrorCode { InvalidArgument, InvalidState, NotSupported, Timeout, Closed, Internal };
// struct Error { ErrorCode code; std::string message; };
// template <class T> using Result = neobase::Result<T, Error>;

// src/neortc/include/neortc/types.h
namespace neortc {
enum class Profile { Conference, RemoteDesktop };

struct Executor { virtual void Post(std::function<void()> task) = 0; virtual ~Executor() = default; };
struct Logger { virtual void Log(LogLevel, std::string_view category, std::string_view message) = 0; virtual ~Logger() = default; };

struct IceServer { std::string uri, username, credential; };
struct IceConfig { std::vector<IceServer> servers; };

struct RuntimeConfig { Executor* executor = nullptr; Logger* logger = nullptr; };
class Runtime {
 public:
  static Result<std::unique_ptr<Runtime>> Create(RuntimeConfig);
  Result<std::unique_ptr<Session>> CreateSession(SessionConfig);
};
}
```

```cpp
// signaling.h（低层原语，任何信令协议可驱动）
enum class SessionState { Created, Connecting, Connected, Disconnected, Failed, Closed };
enum class SdpType { Offer, Answer };
struct SdpDescription { SdpType type; std::string sdp; };
struct IceCandidate { std::string mid; int mline_index; std::string candidate; };

class Session {
 public:
  // 发起方（Host）：createOffer + setLocalDescription 合并；
  // 完成后触发 OnLocalDescription(Offer)，随后 ICE 候选经 OnLocalIceCandidate 陆续到达
  Result<void> StartOffer();

  // 应答方（Controller/Viewer）：先设置远端 offer，再 StartAnswer()
  Result<void> SetRemoteDescription(const SdpDescription& desc);
  Result<void> StartAnswer();  // createAnswer + setLocalDescription，完成后触发 OnLocalDescription(Answer)

  // 双方：远端 ICE 候选；早于远端描述到达的候选由 Session 内部缓存，待设置后应用
  Result<void> AddRemoteIceCandidate(const IceCandidate& candidate);

  Subscription OnLocalDescription(std::function<void(const SdpDescription&)>);
  Subscription OnLocalIceCandidate(std::function<void(const IceCandidate&)>);
  Subscription OnStateChanged(std::function<void(SessionState)>);
  Subscription OnError(std::function<void(const Error&)>);

  // 便捷层：自动完成 offer/answer + trickle ICE 交换（仅用于对称 1:1 信令中继）
  Result<void> Connect(SignalingTransport& transport, SignalingRole role);

  // 视频
  Result<std::unique_ptr<VideoPublisher>> PublishVideo(VideoPublishOptions);
  Subscription OnRemoteVideoTrack(std::function<void(RemoteVideoTrack&)>);

  // 数据通道
  Result<DataChannel*> CreateDataChannel(std::string_view label, DataChannelOptions);
  Subscription OnDataChannel(std::function<void(DataChannel&)>);

  Result<Stats> GetStats();
  void Close();
};
```

#### 信令流程语义（已确认）

- **v0 连接角色**：Host = offerer，Controller/Viewer = answerer；角色是 Session 级的，不是节点级的。
  Host 发布视频且创建所有 DataChannel（`control` / `input` / `input-events` / `file`），因此必须在初始 offer 中包含这些 m-line；v0 无 renegotiation，固定 offerer 避免 glare。
- **状态机**：`Created → Connecting → Connected ⇄ Disconnected`；`Failed` 为终态（v0 不做自动 ICE restart）；`Close()` 进入 `Closed`。
- **不自动生成 answer**：`SetRemoteDescription` 之后由调用方显式 `StartAnswer()`；便捷层 `Connect()` 内部按顺序调用。
- **异步失败**：既可通过 `OnError` 事件通知，也体现在状态上（严重失败转 `Failed`）；同步调用上的错误直接以 `Result` 返回。
- **早到的远端 ICE candidate** 由 Session 内部缓存，待 `SetRemoteDescription` 完成后再应用。
- `Close()` 后不再触发回调，未派发事件取消。

```cpp
// signaling.h（便捷层）
struct SignalMessage {
  enum class Kind { Offer, Answer, IceCandidate };
  Kind kind;
  std::string sdp;          // Offer / Answer
  IceCandidate candidate;   // IceCandidate
};

class SignalingTransport {
 public:
  using ReceiveCallback = std::function<void(SignalMessage)>;
  virtual ~SignalingTransport() = default;
  virtual void Start(ReceiveCallback on_message) = 0;   // 启动接收对端消息
  virtual void Send(SignalMessage message) = 0;         // 尽力发送，不负责可靠传输
};

enum class SignalingRole { Offerer, Answerer };

// Connect(transport, role) 流程：
// Offerer: StartOffer → Send(Offer) → Send(IceCandidate)... → 收到 Answer → SetRemoteDescription
// Answerer: 收到 Offer → SetRemoteDescription → StartAnswer → Send(Answer) → Send(IceCandidate)...
// 双方收到远端 IceCandidate → AddRemoteIceCandidate；连接成功后 OnStateChanged(Connected)
```

`SignalingTransport` 按 Session 提供，只传 SDP/ICE，不负责配对、鉴权、JSON 解析或重连
（这些由 Neodesk `signaling/` 适配层完成：WS JSON ⇄ `SignalMessage`）。
未来 SFU 适配器不经过 `Connect()`，直接驱动 Session 低层原语。

```cpp
// video.h
enum class PixelFormat { I420, NV12, RGBA, BGRA };      // CPU 帧
enum class MemoryType { Cpu, Native };                 // 原生帧句柄由平台适配器提供
enum class Codec { H264, VP8, VP9, AV1 };

class VideoFrame { /* 引用计数、不可变；CPU 平面 或 平台原生句柄（CVPixelBuffer/IOSurface/D3D11/DMA-BUF） */ };

class VideoSink { public: virtual void OnFrame(const VideoFrame& frame) = 0; };

struct VideoPublishOptions { Codec codec = Codec::H264; bool screen_content = true; };

class VideoPublisher {
 public:
  enum class PushResult { Accepted, Dropped, Closed };
  virtual PushResult PushFrame(VideoFrame frame) = 0;
  virtual void RequestKeyFrame() = 0;
};

class RemoteVideoTrack {
 public:
  virtual void Subscribe(VideoSink& sink) = 0;
  virtual void Unsubscribe() = 0;
  virtual void RequestKeyFrame() = 0;
};
```

```cpp
// data_channel.h（已定稿）
enum class DataChannelState { Connecting, Open, Closing, Closed };

struct DataChannelOptions {
  bool ordered = true;
  std::optional<int> max_retransmits;
  std::optional<int> max_packet_life_time;
};

class DataChannel {
 public:
  virtual ~DataChannel() = default;

  virtual std::string label() const = 0;
  virtual DataChannelState state() const = 0;

  // 线程安全：校验状态/大小后把数据拷贝进发送缓冲区即返回（不等待送达）
  virtual Result<void> Send(std::span<const uint8_t> data) = 0;

  virtual uint64_t buffered_amount() const = 0;
  virtual void SetBufferedAmountLowThreshold(uint64_t bytes) = 0;

  virtual Subscription OnOpen(std::function<void()>) = 0;
  virtual Subscription OnMessage(std::function<void(std::span<const uint8_t>)>) = 0;
  virtual Subscription OnClose(std::function<void()>) = 0;
  virtual Subscription OnBufferedAmountLow(std::function<void()>) = 0;

  virtual void Close() = 0;
};
```

#### DataChannel 语义（已确认）

- **所有权**：所有 DataChannel 由 `Session` 持有；`CreateDataChannel` 返回 `Result<DataChannel*>`，
  远端通道通过 `OnDataChannel(std::function<void(DataChannel&)>)` 给出引用；句柄地址在 Session 生命周期内稳定，
  非 owning，不得在 Session 销毁后访问。不使用 `shared_ptr`。
- **创建时机**：v0 由 Host 在 `StartOffer()` 之前创建全部通道（`control` / `input` / `input-events` / `file`），
  Controller/Viewer 通过 `OnDataChannel` 获取；`Connected` 之后调用 `CreateDataChannel` 返回 `InvalidState`（v0 无 renegotiation）。
  `label` 同一 Session 内唯一，重复创建返回 `InvalidArgument`。
- **事件顺序**：所有回调经 Session 串行事件队列 + `Executor` 派发；`OnOpen` 一定先于任何 `OnMessage`；
  `OnClose` 最多触发一次，之后不再有消息回调，`Send` 返回 `Closed`/`InvalidState`；支持多个订阅者。
- **消息内存**：`OnMessage` 的 `std::span<const uint8_t>` 只在回调期间有效（不拷贝），需要保留请自行复制；二进制载荷。
- **发送与背压**：`Send` 线程安全、任意线程可调，只保证被发送缓冲接受、不等待网络送达；
  非 Open 或超过单条消息上限返回错误。`buffered_amount()` 反映待发送字节数；
  `SetBufferedAmountLowThreshold` + `OnBufferedAmountLow`（从高于阈值回落到阈值以下时触发）供文件传输做窗口流控；
  v0 的 `control`/`input` 通道不依赖该回调。
- **单条消息大小**：受 SCTP 协商上限约束（通常约 256 KiB），不自动分片；大文件/长消息由上层协议分块，超限返 `InvalidArgument`。
- **可靠性映射**：默认 `ordered=true` 且未设重传参数 → 可靠有序；无序不可靠（如输入移动事件）：
  `ordered=false` + `max_retransmits=0`（或较小的 `max_packet_life_time`）；
  同时设置 `max_retransmits` 和 `max_packet_life_time` 非法，返回 `InvalidArgument`；
  v0 不暴露 `protocol` / `id` / `negotiated`。
- `DataChannel::Close()` 可单独关闭通道（`Closing → Closed`，触发 `OnClose`）；`Session::Close()` 关闭全部通道。

```cpp
// subscription.h（默认定稿）
class Subscription {   // RAII：析构/Reset 即取消订阅；不可拷贝，可移动；线程安全
 public:
  Subscription() noexcept;
  Subscription(Subscription&&) noexcept;
  Subscription& operator=(Subscription&&) noexcept;
  Subscription(const Subscription&) = delete;
  Subscription& operator=(const Subscription&) = delete;
  ~Subscription();
  void Reset() noexcept;
  bool Active() const noexcept;
};
```

```cpp
// stats.h（默认定稿）
struct VideoSenderStats { /* 码率/帧率/编码耗时/关键帧数/丢包等，实现阶段按需细化 */ };
struct VideoReceiverStats { /* 码率/帧率/解码耗时/丢包/抖动等 */ };
struct Stats {
  SessionState state;
  std::optional<VideoSenderStats> video_sender;
  std::optional<VideoReceiverStats> video_receiver;
};
// 异步获取：结果经 Session 事件队列 + Executor 回调；不阻塞调用线程
void Session::GetStats(std::function<void(Result<Stats>)> callback);
```

```cpp
// profile / video publish（默认定稿）
enum class Profile { Conference, RemoteDesktop };

struct VideoPublishOptions {
  Codec codec = Codec::H264;
  bool screen_content = true;
  std::optional<int> max_bitrate_kbps;   // 可选覆盖
  std::optional<int> max_framerate;      // 可选覆盖
};
// Profile 在 SessionConfig 中设置（默认 Conference；Neodesk 用 RemoteDesktop），内部映射为
// 内容提示、降级偏好（保帧率/保分辨率）、码率与帧率上限、编解码偏好等；VideoPublishOptions 可逐项覆盖。
```

#### VideoFrame 模型（默认定稿）

- `VideoFrame` 是值类型（引用计数句柄，拷贝廉价）的**不可变帧**；内部指向 CPU 平面缓冲或平台原生句柄。
- CPU 帧格式：`I420`、`NV12`、`RGBA`、`BGRA`；通过静态工厂创建（`FromI420` / `FromNV12` 等），
  提供 `width()/height()/format()/memory_type()/timestamp()`、`plane(i)`、`stride(i)`。
- 原生帧（`MemoryType::Native`）由平台适配器通过内部工厂创建：macOS `CVPixelBuffer`/`IOSurface`、
  Windows D3D11 纹理、Linux DMA-BUF/EGLImage/VAAPI；公共头文件不出现平台类型，平台句柄以不透明方式封装。
- 提供 `Result<VideoFrame> ToCpuI420() const` 兜底转换（原生帧转 CPU）；CPU → 原生不做反向转换。
- `VideoSink::OnFrame(const VideoFrame&)` 经 Executor 派发、最新帧合并（见线程模型）。

音频：v0 无实现，保留 `audio.h` 接口占位设计（AudioSource/AudioSink、PCM 帧）待后续版本。

## 6. 数据路径

- 推帧：`VideoPublisher::PushFrame`（采集线程）→ 封装为 `webrtc::VideoFrame`
  （CPU 帧转换在调用线程完成；原生帧直接包装平台句柄）→ `VideoTrackSource` → libwebrtc 编码器
  （`RemoteDesktop` profile / content hint）→ SRTP。
- 收帧：libwebrtc 解码器 → 内部 `VideoSinkInterface` → 最新帧合并 → Executor 回调 → `VideoSink::OnFrame`。
- 编码器/解码器由 `media/video_codec_factories.cpp` 创建：H.264 在 `hardware_*` 开启时优先使用平台硬件编解码（macOS VideoToolbox / Windows Media Foundation），否则或失败时回退 OpenH264 / FFmpeg；VP8/VP9 仍走 libvpx 适配器。
- 背压：采集侧过载丢帧（返回 `Dropped`）；解码侧最新帧合并，队列有界。

## 7. 错误、日志、统计

- 错误（已定稿，`src/neortc/include/neortc/error.h`）：
  - `enum class ErrorCode { InvalidArgument, InvalidState, NotSupported, Timeout, Closed, Internal }`，保持少而稳定，仅在调用方需要分支时新增；
  - `struct Error { ErrorCode code; std::string message; }`，支持相等比较；
  - `template <class T> using Result = neobase::Result<T, Error>;`
  - 内部将 `webrtc::RTCError` 翻译为 `neortc::Error`（细节进 `message`/日志），绝不向外暴露 libwebrtc 错误类型；
  - 回调不抛异常；跨 libwebrtc 边界不传播异常；同步返回与异步错误事件共用同一 `Error` 语义。
- 日志：`Logger` 接口；桥接 libwebrtc 日志输出（避免默认 stderr 刷屏）。
- 统计：`Session::GetStats(callback)` 异步获取（回调经 Executor 派发，不阻塞调用线程），
  覆盖连接状态、RTP 收发码率/帧率/丢包/抖动、编码器/解码器信息，供 Neodesk 状态与排障使用；
  v0 字段保持精简，实现阶段按需细化。

## 8. 测试与里程碑

- 测试：单元测试（内部 TaskQueue 手动队列、帧类型/转换、SDP 消息断言）+ loopback 双 Session 测试
  （本机 ICE、DataChannel 回显、视频合成帧端到端）+ 与 Chrome 的互操作测试（后期）。
- 当前实现：
  - `neortc_internal`（TaskQueue/EventDispatcher/Signal/Validation/SignalingConnector/VideoFrame CPU + native 包装）
    不依赖 libwebrtc，始终可构建；`NEORT_C_BUILD_WEBRTC_LIB=OFF` 时跳过 WebRTC 拉取与 `neortc` 链接库。
  - 真实引擎（`src/neortc/src/engine/`，链接 `libwebrtc.a`）：
    `RuntimeImpl`（独立 WebRTC network/signaling 线程 + PeerConnectionFactory，OpenH264 编码/VP8/VP9 + H264 FFmpeg 解码）、
    `SessionImpl`/`SessionCore`（Unified Plan PeerConnection、Offer/Answer、trickle ICE 排队、状态机、事件 Executor 串行派发）、
    `DataChannelImpl`（状态/收发/保序回调）、`NeoVideoTrackSource` + `VideoPublisherImpl`（原生帧以 kNative
    WebRTC buffer 包装，软件编码时按需转 I420）、`RemoteVideoTrackImpl`（解码帧优先保留 native，CPU I420 零拷贝包装为 NeoRtc VideoFrame）、`GetStats`。
  - `VideoFrame::FromNative` 支持将平台 D3D11 纹理（NV12/BGRA，含 subresource）与 `CVPixelBuffer`（NV12/BGRA）封装为 NeoRtc 原生帧（`ToCpuI420` / `CopyToCpuNv12` 可按需回退，支持 crop/subresource）。
  - `platform::NativeVideoFrame` 支持 `D3D11Texture` / `CvPixelBuffer` 原生渲染与 `CpuI420` 回退；`D3D11VideoSurface` 对 padded 纹理按可见区缩放 UV，Metal `VideoSurface` 将 CPU I420 上传到 IOSurface-backed NV12 `CVPixelBuffer` 后走 `CVMetalTextureCache` 路径。
- 已通过测试：内部队列/事件派发/信令连接器/状态机/校验/视频帧（含 D3D11/CVPixelBuffer 转换与 cropped 纹理数组读回）单元测试；`src/signaling` 的
  protocol + `EnvelopeSignalingTransport` + `SignalingConnector` 环回集成测试；`src/client` 原生帧/CPU I420 →
  `platform::NativeVideoFrame`/`VideoSurface` 适配测试；`neortc_engine_loopback_test` 真实 libwebrtc 双 Session
  环回（同进程、本地 ICE、DataChannel 回显、合成 I420 → H264 编码 → 解码 → VideoSink、Stats）；
  Windows `neortc_native_codec_win_test` 验证共享 D3D11 device 下原生 NV12 纹理 → 硬件编码 → 硬件解码 → native D3D11 帧 → VideoSink。
  macOS `neortc_native_codec_mac_test` 验证原生 CVPixelBuffer → VideoToolbox 编码 → WebRTC → VideoToolbox 硬件解码 → native CVPixelBuffer → VideoSink（IOSurface-backed、Metal-compatible、`CVMetalTextureCache` 纹理创建成功，CPU 回退转换保留图像）；
  `examples/slint_video_metal --loopback` 验证了真实 ScreenCaptureKit 采集 → NeoRtc H264 → 解码 → Metal `VideoSurface` 本机显示。
- 里程碑：
  - **P0 骨架**：设计文档 + 公共头文件 + CMake + WebRTC 自动拉取构建产物（已完成；artifact `mac-arm64/libwebrtc.a`）。
  - **P1 引擎环回**：Runtime/Session/手动 SDP+ICE/DataChannel/Executor/线程桥；
    同进程两个 Session 建连、DataChannel 回显测试通过。
  - **P2 视频链路**：CPU 帧 VideoFrame/VideoPublisher/RemoteVideoTrack/H264 编解码/Stats/Profile；
    合成帧环回验证；补 macOS 原生零拷贝（CVPixelBuffer/IOSurface）与 VideoToolbox 编码器工厂。
  - **P3 打磨**：示例、TSAN/生命周期测试、文档、预编译缓存与 CI。

## 9. 设计状态与默认定稿

公共 API 设计已全部定稿（无待用户确认项）：
`neobase::Result<T, E>`（ADR-0008）、`neortc::Error`（`error.h`）、`Runtime`/`Executor`/`Logger`、
`Session` 状态机与信令流程、`SignalingTransport` 便捷层、`DataChannel` 所有权/语义、
`Subscription`（非模板 RAII 类）、`VideoFrame` CPU/原生模型、`Profile` 与 `VideoPublishOptions`、
异步 `GetStats`。实现阶段可按实测调整内部参数与统计字段，但公共接口保持稳定。
