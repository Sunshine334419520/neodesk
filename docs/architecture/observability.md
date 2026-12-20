# 可观测性设计：日志与监控

> 状态：已确认方向；公共模块、日志接入、Host/Controller 诊断指标、Slint Diagnostics 窗口与逐帧端到端延迟已实现；服务端 `/metrics` 与趋势图为后续阶段
>
> 本文约定 NeoDesk 的业务指标字段、采集/埋点分层、按需采集策略、跨平台边界、日志方案与展示入口。
> 目标不是做多客户端集中监控大盘，而是让**当前端、当前角色、当前会话**能回答“体验如何、瓶颈在哪、发生了什么”。

## 1. 设计原则

1. **本地端优先、角色感知**：同一个程序根据当前角色（Host / Controller）展示对应的业务指标。
2. **跨平台公共实现**：日志、指标、直方图、逐帧延迟、采样历史和 Slint Diagnostics 界面都在公共层实现；平台层只上报原始事实（时间戳、GPU 完成通知、权限/错误码）。
3. **两层采集**：
   - **Always-on**：低成本状态和计数器，始终维护，不轮询 `GetStats`，不做逐帧计时和历史缓冲。
   - **Diagnostics（按需）**：只有打开 Diagnostics 界面/开关才开始采集；从打开时刻起记录，关闭即停止并释放逐帧表/历史缓冲。
4. **零敏感信息**：日志默认脱敏/不记录 token、密码、剪贴板内容、键盘字符和原始画面。
5. **NeoRtc 边界不破**：`neortc` 只暴露 `Logger`、`Stats` 和帧时间戳能力，不依赖 `observability`/spdlog/nlohmann。

## 2. 分层结构

```text
src/observability/（平台无关公共层）
  logging.*        统一日志：级别、分类、格式化、滚动文件、环形缓冲、脱敏
  metrics.*        Counter / Gauge / Histogram / 按需采样门控 / JSON 快照
  diagnostics.*    记录会话开始时间、开关状态、导出诊断包
  neortc_bridge.*  将 neortc::Logger / neortc::Stats 桥接到公共日志与指标

src/hostd/          Host 业务埋点（采集、调度、编码/发送 stats、租约、输入注入）
src/client/         Controller 业务埋点（网络/解码 stats、渲染、输入发送）
src/ui/             Slint Diagnostics 界面、输入采集时间戳与渲染指标聚合
src/neortc/         公共 RTC 引擎层：扩展 Stats 字段、帧捕获时间戳、解码时间戳

src/platform/       仅提供跨平台数据源接口：
  ScreenFrame.timestamp / ScreenCaptureStats
  CapturedInputEvent.timestamp_us
  VideoSurfaceStats / SetPresentationCallback
  InputInjector / InputCapture / 权限查询
```

平台实现不写指标、日志或 UI 代码；macOS / Windows / Linux 只实现上述少量接口。

## 3. 采集模式

### 3.1 Always-on（始终维护）

保存状态量、原子/轻量计数器与重要事件日志。开启 Diagnostics 前即可在状态快照中读取。

- 会话/参与者/权限/控制状态
- 采集、调度、渲染、输入的累计计数
- 租约状态及请求/批准/拒绝/撤销/过期次数
- 最近错误和错误计数
- 重要事件日志：配对、加入/离开、权限变化、租约变更、断连、采集/编码/渲染失败、注入失败、配置切换

### 3.2 Diagnostics（按需开启）

由 UI 的 Diagnostics 界面触发：

- Host：通过本地 IPC `host.diagnostics.set_enabled { enabled }` 通知 hostd
- Controller：UI 进程内直接开关
- 打开时清空旧性能样本，记录 `recording_started_at_ms`，从当前时刻开始采集
- 关闭时：停止逐帧计时/直方图采样，停止周期性 `neortc::GetStats` 轮询，释放历史缓冲
- 重新打开：重新开始，不保留上一次的历史

详细采集内容：

- 每帧阶段时间戳与延迟
- 延迟直方图（last / avg / p50 / p95 / p99）
- 1Hz~4Hz 采样历史（供 Slint 界面展示趋势）
- `neortc::GetStats` 扩展字段（RTT、丢包、抖动、码率、NACK/PLI 等）
- 输入捕获→发送、接收→注入耗时
- Debug 级别日志和最近日志缓冲

热路径在关闭状态只做一次原子标志判断，不分配内存、不计时。

## 4. 指标字段

统一命名：`域.字段`；延迟类统一以 `_ms` 表示并聚合为 `last/avg/p50/p95/p99/count`。

### 4.1 Host（被控端）

**Always-on**

| 字段 | 说明 |
|---|---|
| `session.state` / `session.participants` | 会话状态、参与人数 |
| `permissions.screen_capture` / `permissions.input_injection` | 权限状态 |
| `capture.state / width / height / captured_frames / delivered_frames / dropped_frames` | 采集状态与计数 |
| `scheduler.submitted / pushed / replaced / dropped` | 帧调度计数 |
| `encode.frames_submitted / frames_encoded / frames_dropped / key_frames` | 编码计数 |
| `input.events_received / events_injected / rejected_no_lease / injection_failures` | 输入计数 |
| `lease.requests / grants / denies / revokes / expired` | 租约计数 |
| `errors.last` / `errors.count` | 最近错误与累计错误数 |

**Diagnostics**

| 字段 | 说明 |
|---|---|
| `capture.fps` / `capture.frame_interval_ms` | 实际采集帧率/帧间隔 |
| `capture.callback_latency_ms` | 采集产生到 HostSession 回调 |
| `scheduler.queue_depth` / `scheduler.latency_ms` | 调度队列深度、submit→push |
| `encode.fps` / `encode.bitrate_kbps` / `encode.duration_ms` | 编码帧率、码率、耗时 |
| `webrtc.rtt_ms` / `webrtc.jitter_ms` / `webrtc.packet_loss_percent` | 网络质量 |
| `webrtc.send_bitrate_kbps` / `webrtc.available_send_bitrate_kbps` | 发送码率/可用带宽 |
| `webrtc.nack_count` / `webrtc.pli_count` | 重传/关键帧请求 |
| `input.events_per_sec` / `input.inject_latency_ms` | 输入速率、接收→注入完成 |
| `lease.pending_ms` / `lease.hold_ms` | 审批等待、控制持有时间 |
| `peers[]` | 多人时按参与者的独立指标 |

### 4.2 Controller（控制端）

**Always-on**

| 字段 | 说明 |
|---|---|
| `session.state` / `control.state` / `control.ready` | 会话/控制状态 |
| `permissions.input_capture` | 输入捕获权限 |
| `video.width` / `video.height` / `video_mode` | 视频分辨率/档位 |
| `render.submitted_frames / rendered_frames / dropped_frames / skipped_invisible_frames / drawable_timeout_frames` | 渲染计数 |
| `input.events_captured / events_sent / send_failures` | 输入计数 |
| `errors.last` / `errors.count` | 错误 |

**Diagnostics**

| 字段 | 说明 |
|---|---|
| `video.received_fps / decoded_fps / rendered_fps` | 接收/解码/渲染 FPS |
| `video.receive_bitrate_kbps` / `video.resolution` | 接收码率与分辨率 |
| `network.rtt_ms / jitter_ms / packet_loss_percent` | 网络质量 |
| `network.frames_decoded / frames_dropped / packets_lost` | 解码与丢包 |
| `decode.latency_ms` | 接收→解码完成 |
| `render.latency_ms` / `render.drawable_wait_ms` | 提交→GPU 完成、drawable 等待 |
| `latency.capture_to_receive_ms` | Host 捕获→Controller 收到首包（含 Host 调度/编码/网络） |
| `latency.receive_to_decode_ms` | 首包到达→开始解码（jitter buffer/组帧等待） |
| `latency.decode_ms` | 解码开始→解码完成 |
| `latency.decode_to_submit_ms` | 解码完成→提交给 VideoSurface |
| `latency.render_ms` | 提交给 VideoSurface→GPU present 完成 |
| `latency.end_to_end_ms` | Host 捕获→Controller GPU 渲染完成总延迟 |
| `latency.capture_to_submit_ms` | Host 侧采集→进入调度/提交 |
| `input.capture_to_send_ms` / `send_to_host_ms` / `host_inject_ms` / `end_to_end_ms` | 输入回传各阶段 |

## 5. 埋点位置

| 阶段/指标 | 埋点位置 |
|---|---|
| 采集帧时间戳 | `src/platform/macos/screen_capture_screencapturekit.mm` 帧输出（`ScreenFrame.timestamp`，平台单调时钟微秒） |
| 采集回调、输入到调度 | `src/hostd/host_session.cpp::HandleCapturedFrame`、`StartCapture` |
| 调度队列/等待/覆盖 | `src/hostd/frame_scheduler.cpp::Submit`、`WorkerLoop` |
| 编码推帧入口 | `src/neortc/src/engine/video_track_source.cpp::VideoPublisherImpl::PushFrame`、`NeoVideoTrackSource::PushFrame` |
| 编码耗时/编码器统计 | `src/neortc/src/engine/session_core.cpp` 与编码回调封装 |
| RTC 网络/视频 stats | `src/neortc/src/engine/session_core.cpp::HandleStatsReport` 扩展字段 |
| 租约状态/时长 | `src/hostd/host_session.cpp::HandleControlMessage`、`Approve/Deny/Revoke`、`CheckLeaseExpiry` |
| Host 输入接收/校验/注入 | `src/hostd/host_session.cpp::HandleInputMessage` + `platform/input.h` 注入调用包裹 |
| Controller 输入捕获时间戳 | `src/platform/input.h::CapturedInputEvent.timestamp_us`，macOS 填 `NSEvent.timestamp` |
| Controller 输入发送耗时 | `src/ui/host_ui.cpp::HandleCapturedInput`、`src/client/controller_session.cpp::SendInput` |
| 解码输出 | `src/neortc/src/engine/remote_video_track_impl.cpp::OnFrame` |
| 渲染提交 | `src/client/video_presenter.cpp::VideoSurfaceSink::OnFrame` |
| GPU 实际 present | `src/platform/video_surface.h::SetPresentationCallback`；macOS 在 Metal command buffer completed handler 触发 |
| 时钟同步/捕获时间戳传递 | `neortc` 公共引擎层（RTP 绝对捕获时间/JSEP 扩展）与控制通道 ping/pong |

## 6. 逐帧延迟与时钟

公共层使用 `FrameTiming` 模型表示阶段耗时，不在热路径用字符串/JSON 传递：

```text
Host:       capture -> scheduler_submit -> scheduler_push -> encode_start -> encode_end -> send
Controller: receive -> decode_done -> render_submit -> presented
Total:      capture -> presented (end_to_end_ms)
```

- 已启用 WebRTC `AbsoluteCaptureTime` RTP header extension：Host 的 `VideoFrame` 携带采集时间（映射到 WebRTC 单调时钟并设置 NTP capture time），Controller 在解码帧的 `packet_infos` / `processing_time` 中读取绝对捕获时间、首包接收时间与解码开始/完成时间，并转换到本机单调时钟。
- 跨机器当前依赖系统 UTC 时钟同步；后续可增加控制通道 ping/pong 校正两端时钟偏移。
- 各阶段 p95 是各自独立统计，不能直接相加得到总 p95；总延迟单独以 `latency.end_to_end_ms` 统计。
- 逐帧记录仅在 Diagnostics 开启时维护并记录；关闭后立即停止。

## 7. 日志系统

### 7.1 统一 API

```cpp
namespace neodesk::observability {
void InitializeLogging(const LoggingOptions&);
void ShutdownLogging();
void Log(LogLevel level, std::string_view component, std::string_view event,
         std::string_view message, nlohmann::json fields = {});
std::vector<std::string> RecentLogs(std::size_t limit);
}
```

- 公共接口不暴露 spdlog 头文件；spdlog 只在 `src/observability/logging.cpp` 内部使用。
- 每条日志字段：`ts`、`level`、`process`、`component`、`event`、`message`、以及业务 `fields`。
- 自动脱敏字段名包含 `token`、`password`、`secret`、`authorization`、`credential` 的值。
- 重要事件始终记录；Debug/Trace 默认关闭，Diagnostics 可临时调整级别并查看最近日志。

### 7.2 输出

- 默认文件格式为与 spdlog 一致的人类可读文本：`[时间] [级别] [组件] 事件: 消息 {字段}`，文件后缀 `.log`
- 可选 JSON Lines 输出（`LoggingOptions::json_file = true`，文件后缀 `.jsonl`），适合服务端/Docker/CI 采集
- 本地滚动文件：默认 20MB × 5 份
  - macOS：`~/Library/Logs/NeoDesk/`
  - Linux：`$XDG_STATE_HOME/neodesk/logs` 或 `~/.local/state/neodesk/logs`
  - Windows：`%LOCALAPPDATA%\NeoDesk\Logs\`
- 应用内日志环形缓冲（最近 N 条）与 Diagnostics 查看/复制/导出
- `neortc::Logger` 适配器把 libwebrtc/RTC 日志接入同一系统；libwebrtc 默认 WARN+，避免刷屏

### 7.3 隐私

- 不记录 pairing/host/participant token、剪贴板内容、键盘文字、原始画面
- 输入日志只记录事件类型、数量、结果和耗时
- 日志导出由用户主动触发，不自动上传云端

## 8. 展示入口

- **Slint Diagnostics 窗口**：跨平台公共界面，从 Settings 或控制端悬浮工具栏打开。
  - Host 模式：Session / Capture / Scheduler / Encode / Network / Input / Lease
  - Controller 模式：Session / Network / Video / Render / Frame latency / Input
  - 顶部显示 `Recording since HH:MM:SS` 和记录时长
  - 每项指标显示当前值、平均/p95/p99，关键指标配小型趋势图
- 会话悬浮栏保留轻量 `FPS / 分辨率`，不触发详细采集。
- 关闭 Diagnostics 窗口立即关闭本端详细采集；常驻计数和重要日志不受影响。

## 9. 实施阶段

1. 公共 `src/observability`：日志封装（JSONL/滚动/脱敏/环形缓冲）、MetricsRegistry（计数器/仪表/直方图/开关）、测试
2. 平台接口：`CapturedInputEvent.timestamp_us`、`VideoSurface::SetPresentationCallback`（macOS 先实现）
3. Hostd：常驻计数 + `host.diagnostics.set_enabled/snapshot` IPC + 租约/输入/采集/调度埋点
4. Controller：本地指标 + 渲染/输入埋点 + 会话诊断快照
5. Slint Diagnostics 窗口 + 入口（Settings / 悬浮栏）
6. NeoRtc：扩展 `Stats`、捕获时间戳传播、按需 `GetStats` 轮询
7. 日志接入 apps / hostd / server 关键事件
8. 后续：完整逐帧跨端 latency、历史曲线、诊断包导出、服务端 `/metrics`

## 10. 当前跨平台边界

平台层需要提供的跨平台接口（其余均为公共实现）：

- `ScreenFrame.timestamp` 与 `ScreenCaptureStats`（已有）
- `CapturedInputEvent.timestamp_us`（新增，可选填 OS 事件时间；缺失时用公共回调时间）
- `VideoSurface::SetPresentationCallback`（新增，GPU present 完成通知）
- `InputInjector` / `InputCapture` 结果与错误码（已有）
- 日志目录/进程信息的路径 helper（极小）

## 11. 首批实现落点

- `src/observability/logging.*`：spdlog 封装、JSONL 滚动文件、控制台文本、环形日志缓冲、敏感字段脱敏、平台日志目录
- `src/observability/metrics.*`：Counter / Gauge / Histogram / 按需 detailed 门控 / JSON 快照
- `src/platform/input.h`：`CapturedInputEvent.timestamp_us`（macOS 填 `NSEvent.timestamp`）
- `src/platform/video_surface.h` + `src/platform/macos/video_surface_metal.mm`：`NativeVideoFrame` 携带 capture/receive/decode 时间，`PresentedFrameInfo` 在 Metal command buffer completed 时回传完整阶段时间；`SetPresentationCallback` 用同一接口跨平台接入
- `src/neortc/src/engine/frame_converter.cpp` + `session_core.cpp`：启用 AbsoluteCaptureTime RTP 扩展，`VideoFrameTiming` 传递捕获/接收/解码时间
- `src/neortc/include/neortc/stats.h` + `session_core.cpp`：扩展发送/接收 stats（RTT、丢包、抖动、码率、NACK/PLI、解码耗时、分辨率等）
- `src/hostd/host_session.cpp`：常驻计数、租约/输入/采集/调度指标与日志、按需 `GetStats` 采样、`SetDiagnosticsEnabled` / `DiagnosticsSnapshot`
- `src/hostd/hostd_service.cpp`：新增 IPC `host.diagnostics.set_enabled` / `host.diagnostics.snapshot`
- `src/client/controller_session.cpp`：会话/控制/输入/接收网络指标与日志、按需 `GetStats` 采样、诊断快照
- `src/ui/host_ui.cpp` + `src/ui/slint/main_window.slint`：Slint Diagnostics 窗口、渲染/输入指标、从 Settings（Host）和悬浮栏（Controller）打开，打开即开始记录、关闭即停止
- `apps/neodesk` / `apps/neodesk-hostd` / `server/neodesk-server`：初始化统一日志
- 测试：`src/observability/tests/observability_test.cpp`，以及 Host/Controller 诊断 IPC 集成断言

## 12. 日志记录内容与线上排查

### 12.1 各组件应记录的内容

- **进程/UI**：启动与退出、版本/平台、IPC 连接/断开与重连、Controller 连接请求与失败、会话窗口打开/关闭、Diagnostics 打开/关闭、权限请求、首帧渲染
- **Hostd**：配对会话创建、信令连接错误/断开、Controller 加入/离开、RTC 对等连接状态、DataChannel 打开、视频发布参数、采集开始/停止/失败、权限请求/状态变化、控制租约请求/批准/拒绝/释放/撤销/过期/持有者断开、输入注入失败、分辨率模式变化
- **Controller**：配对加入、HTTP/WS 错误与断开、RTC 连接/断开/失败、远端视频轨道到达、DataChannel 发现/打开、控制请求/释放/租约授予/拒绝/撤销、输入发送失败（Debug）、分辨率请求/同步、Diagnostics 开关
- **NeoRtc 引擎**：RTC 状态迁移、DataChannel 创建/收到、远端视频轨道、ICE 收集完成与非法候选（通过 `neortc::Logger` 适配到统一日志）
- **Server**：会话创建、配对加入成功/拒绝、WebSocket 鉴权成功/失败/重复加入、连接断开、Host 离开导致会话结束

默认不记录：每帧/高频输入细节、token/凭证、配对码、键盘字符内容、剪贴板内容、原始画面。

### 12.2 线上排查流程

1. **定位问题端与时间点**：用户反馈出现问题的大致时间、角色（Host/Controller）、页面/操作；日志使用统一 `ts/process/component/event/fields`，服务端与客户端通过 `session_id`、`participant_id` 关联。
2. **拉取本地日志**：macOS `~/Library/Logs/NeoDesk/{neodesk,hostd,neodesk-server}.log`；Linux/Windows 对应平台日志目录；滚动文件保留最近 20MB × 5。
3. **结合 Diagnostics 页面**：让用户打开 Diagnostics 窗口复现一次，观察 `Latency` / `Breakdown`（端到端、capture→recv、recv→decode、decode、decode→submit、render）和网络指标；记录只在窗口打开期间产生。
4. **关联各进程**：按 `session_id` 对齐 neodesk / hostd / server 日志；按 `participant_id` 区分布局多人问题。
5. **后续增强**：Diagnostics 窗口提供一键 `Export Diagnostics`（打包最近日志、指标快照、版本/权限/会话状态，脱敏后由用户手动发送）；可选错误上报/崩溃日志收集保持用户主动触发。
