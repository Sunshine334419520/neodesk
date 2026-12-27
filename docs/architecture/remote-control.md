# v0 远程控制链路（桌面双端，无浏览器）

> 状态：macOS 垂直切片已实现并验证；Windows 采集/输入/GPU 表面/WebRTC 编解码代码已接入并通过编译/非交互桌面测试，交互桌面验证待进行 · 记录于 2026-12-20
>
> 本文记录 P0 桌面远程控制链路（不含 web-viewer）的模块职责、数据流与验证方式。

## 1. 进程与模块

```text
neodesk (Slint UI + Controller)
   │  IPC (host control)                 │ WSS/WS signaling + HTTP pairing
   ▼                                     ▼
neodesk-hostd (Host) ─── WebRTC P2P ─── neodesk-server (v0 HTTP + WS relay)
   │
   ├─ platform/ScreenCaptureKit (采集)
   ├─ hostd/FrameScheduler (最新帧合并/背压) → NeoRtc H264 编码
   ├─ hostd/HostSession (配对、信令、NeoRtc 会话、租约、输入闸门)
   └─ platform/InputInjector (CGEventPost)
```

新增/完善的模块：

- `src/net/`（`Neodesk::net`）：最小 POSIX TCP、HTTP/1.1 客户端/服务端解析、RFC6455 WebSocket 客户端/服务端（握手、掩码、分片、ping/pong/close、1 MiB 帧上限）。
- `src/protocol/`：新增 `session.join / session.joined / session.peer_joined / session.peer_left` payload 编解码。
- `src/signaling/`：
  - `ControlPlaneClient`：`POST /api/v1/sessions`、`POST /api/v1/sessions/join`
  - `WebSocketSignalingChannel`：WS 升级 + `session.join` 同步握手，会话信令收发（缓冲早到消息直到 `Start()`）、在线状态回调；实现 `TextChannel`
- `server/neodesk-server/`：`SessionRegistry`（6 位配对码、Host 未连接时 10 分钟 TTL、CSPRNG token、单 Host + 多 Controller、Host 连接期间会话保持有效、Host 断开结束会话）、`SignalingServer`（HTTP 控制面 + `/ws` 中继 + 在线状态广播，支持多 Controller 同时在线）。
- `src/config/`：设备级本地配置（信令服务器 URL、STUN/TURN 列表、预留的连接模式/局域网发现开关）的模型、校验、JSON 持久化（原子写入、POSIX `0600`）与 ICE server 映射；详见 [`config.md`](config.md)
- `src/platform/input.h` + `macos/input_mac.mm`：
  - `InputInjector`：规范化坐标映射到主屏、`CGEventPost` 鼠标移动/按键/滚轮/键盘 + USB HID ↔ macOS 虚拟键码映射、按下状态跟踪与 `ReleaseAll`；权限检查 `CGPreflightPostEventAccess` / `CGRequestPostEventAccess`
  - `InputCapture`：`NSEvent` local monitor 捕获 Controller 会话窗口鼠标/键盘/滚轮/修饰键，输出 HID usage 与窗口归一化坐标；支持 `SetTargetWindow` 限定只捕获会话窗口事件；仅在控制权授予时启用
- `src/hostd/`：
  - `FrameScheduler`：采集回调无阻塞提交 → 工作线程取最新帧推给 `VideoPublisher`，统计 submitted/pushed/replaced/dropped
  - `HostSession`：Host 流程——启用时本地 CSPRNG 生成 6 位配对码并立即返回（不依赖信令）；若配置了信令服务器，则在后台线程用 Host 生成的配对码注册会话并连接 WS（失败只置 `signaling_state=error`，保留配对码与本地状态）；未配置信令时 `signaling_state=disabled`，配对码仍正常展示，待后续 LAN 直连提供传输路径。每个 Controller 加入后独立创建 NeoRtc Runtime/Session、`control`(可靠) / `input`(无序不可靠) / `input-events`(可靠) DataChannel、发布 H.264 视频（共享采集帧 fanout 到各参与者的 FrameScheduler/VideoPublisher）；通过 `PeerTextChannel` 按 `Envelope.from` 解复用各 Controller 信令。`SessionDomain` 维护多参与者与单一控制租约（同一时间仅一人持有控制权，其他人只读观看）；配对码在 Host 开启被控期间持续有效，允许后续参与者继续用同一码加入；最后一个参与者离开时停止采集但保留会话与配对码
  - `HostdService`：默认使用真实 `HostSession`（信令 URL 可为空）；旧的本地调试假会话仅在显式 `Options::debug_local_mode = true`（测试）时启用；`host.set_enabled` 不再同步等待信令，立即返回本地配对码；IPC 状态合并 `HostSession::Snapshot()`（含 `signaling_state`、`require_control_approval`）；新增 `host.set_network_config` 与 `host.set_control_approval`
- `src/client/ControllerSession`：配对码加入 HTTP → 创建 NeoRtc Session → WS 加入 → Answerer 信令 → 接收远端视频到 `VideoSink` → 处理 DataChannel → 控制请求/释放/10s 续租 → 发送二进制输入事件。
- **远端鼠标光标与相对鼠标模式**：
  - Windows Host 采集关闭视频内嵌光标（`capture_cursor=false`），DXGI DDA 的独立指针形状（COLOR/MASKED_COLOR/MONOCHROME 光栅化为 BGRA8 straight-alpha + hotspot + shape id）和位置/可见性通过 `control.cursor.mode`（`separate`）+ `control.cursor.shape`（形状缓存）+ `control.cursor.state`（位置/可见性）走可靠 `control` DataChannel 发送；macOS Host 仍使用视频内嵌光标并发送 `embedded` 模式
  - Controller UI 在会话窗口整体隐藏本地鼠标指针（Slint 全窗口 TouchArea `MouseCursor.none`，浮动控件保留可用），按视频实际内容矩形（处理 `Contain/Cover/Fill` 缩放与黑边）将远端光标位图/hotspot 叠加渲染到视频上；视频内嵌模式只隐藏本地指针
  - 输入坐标映射改为基于 `ComputeVideoContentRect` 的窗口→视频内容矩形归一化，排除黑边与浮动工具栏区域，修复缩放/黑边下的点击偏移
  - 相对鼠标/游戏模式：浮动栏 `Relative` 开关（控制授予时可用）隐藏并锁定本地指针（macOS `CGAssociateMouseAndMouseCursorPosition(false)` + NSEvent delta；Windows 裁剪到窗口并居中读取相对位移），发送 `MouseMoveRelative/ButtonRelative/WheelRelative`，Host 分别用平台相对注入；`Ctrl+Alt+Shift+M`、失去控制权、窗口失焦/关闭自动退出并恢复本地指针
- `src/ui/`：Slint 界面分为主窗口、会话窗口与设置窗口：
  - 主窗口保持极简：左半区始终展示当前配对码（Host 开启被控期间不变，支持多人加入），右半区只保留 Pairing Code 输入与 Connect（信令地址不再放在主界面）；窗口底部状态栏显示连接/参与人数/待审批请求（Approve/Deny）/当前控制者（Revoke）状态，不再占用配对码区域。开启/关闭被控与权限入口统一放在设置窗口
  - 点击 Connect 后创建独立会话窗口：整个内容区铺满远端视频（Metal `VideoSurface`，无固定顶/底栏）；连接中显示居中状态卡片。浮动控件默认折叠为左上角圆形悬浮按钮（sliders 图标），可拖动，点击展开为玻璃质感工具栏，再次点击按钮折叠；展开后展示 host、实时 FPS、分辨率、控制状态、分辨率档位循环按钮（Auto 默认/1080p/720p/480p）、Request/Release control 与 Disconnect。分辨率档位通过 `control.video.config` 下发 Host 重启采集并广播。会话窗口使用 Slint `min-width/min-height` 作为可调整约束并由 C++ 设置初始尺寸（避免 Slint 将根窗口固定为初始宽高导致窗口无法缩放/全屏拉伸）；原生 macOS 标题栏绿色全屏按钮可用（`NSWindowCollectionBehaviorFullScreenPrimary`），Metal 视频视图每帧同步到 Slint 视图 bounds，使窗口缩放与全屏时视频渲染区域跟随调整。控制授予时本地窗口级输入捕获只转发该会话窗口事件（展开的浮动控件区域除外）
  - 设置窗口（主窗口 Header `Settings`，内容区可滚动）集中放置 Hosting 开关、Network & ICE（信令服务器、STUN/TURN 配置，保存到本地 `config.json` 并通过 IPC 应用到 hostd）、系统权限授权、视频编解码加速开关（Hardware encoding / Hardware decoding，硬件不可用时自动回退软件，作用于新连接）与调试诊断信息（session、capture、frames、input、lease、error），主界面不展示调试细节
  - macOS 原生窗口统一将标题栏配置为不透明深色（即使 Slint 画布透明用于视频合成）
- `apps/neodesk-hostd` 新增 `--server-url` / `--host-id` / `--host-name` / `--config` / `--identity`；启动时加载或创建独立身份文件（`src/hostd/identity.*`，120-bit CSPRNG `device_id`，格式 `nd1-XXXX-...`，默认设备名取机器名），默认用持久 `device_id`/`device_name` 作为 Host 身份注册到信令；`--host-id`/`--host-name` 仅作调试覆盖；`apps/neodesk` 新增 `--server-url` / `--config`（以及测试用 `--auto-pair`、`--open-settings`）。两端启动时读取各自默认配置文件，`--server-url` 作为临时调试覆盖；STUN/TURN 配置传入 Host/Controller 的 NeoRtc Session ICE 配置。

## 2. 控制面与信令流程

1. Host 开启被控 → `ControlPlaneClient::CreateSession` 获取 `session_id / pairing_code / host_token`
2. Host 以 `host_token` 连接 `/ws` 并发送 `session.join`（role=host）
3. Controller 输入配对码 → `JoinSession` 获取 `participant_id / token / host_id` → 连接 `/ws` 并 `session.join`（role=controller）
4. Server 发送 `session.joined`（含已有 peers）并相互广播 `session.peer_joined`
5. Host 收到 Controller 加入后创建 NeoRtc Session（DataChannels + H264 视频发布）并通过 `EnvelopeSignalingTransport` 发起 Offer；Controller 创建 Answerer Session，经 WS 中继完成 Offer/Answer/ICE，建立 DTLS/SRTP P2P
6. Host 采集帧（`CVPixelBuffer NV12`）→ `VideoFrame::FromNative` → `FrameScheduler` → `VideoPublisher`（kNative buffer，软件编码按需转 I420）→ H.264 RTP
7. Controller 解码 → `RemoteVideoTrack` → `VideoSurfaceSink` → Metal `VideoSurface` 显示

## 3. 控制租约与输入流程

1. Controller 在 `control` DataChannel 发送 `control.lease.request`
2. Host 校验参与者后用 `SessionDomain::RequestControl` 进入 `pending`，状态广播到 `neodesk` UI
3. 用户点击 Approve/Deny → IPC `host.session.approve/deny` → Host 回复 `control.lease.grant` / `deny`
   - v0 默认：Host 配置 `control.require_approval=false`（默认）时，收到 `control.lease.request` 立即批准并广播 `control.lease.grant`（配对码即授权）；仅当 `require_approval=true` 时才停留在 `pending` 等待 Host UI Approve/Deny。
4. 授予后 Controller 的 `InputCapture` 启用：鼠标/键盘事件编码为 `protocol::InputEvent` 二进制帧，经 `input`（移动/滚轮，不可靠）或 `input-events`（按键，可靠）DataChannel 发送
5. Host 每条输入事件先通过 `SessionDomain::CanSendInput(controller, now)` 权威闸门，再调用 `InputInjector`；租约过期/撤销/释放/Controller 断开时调用 `ReleaseAll` 并广播 `control.lease.revoke`
6. Controller 每 10 秒发送 `control.lease.renew` 续租（TTL 30 秒）

## 4. 验证

- `neodesk_server_signaling_test`：配对 HTTP API、同一配对码多参与者加入、WS 加入/在线状态、Offer/Answer 中继、鉴权失败
- `neodesk_hostd_real_session_test`：真实 Server + HostdService + ControllerSession + Fake 采集/注入器端到端——配对、双 Controller 同时使用同一码连接并同时收到视频、控制租约仲裁/默认自动授予与手动审批切换/输入注入/释放、参与者逐个离开后会话与配对码保持有效、最后一人离开停止采集、新 Controller 可继续用同一码加入
- `neodesk_hostd_frame_scheduler_test`：最新帧合并与 dropped 统计
- `neodesk_platform_input_test`：HID 映射与注入/捕获参数校验
- 手动全栈冒烟：`neodesk-server` + `neodesk-hostd --server-url` + `neodesk --server-url --auto-pair CODE`，Controller UI 实际显示远端画面并收到真实帧（见截图验证）

## 5. 当前限制与后续

- macOS 有真实屏幕采集、输入注入、本地输入捕获与 Metal 表面；Windows 已接入 DXGI Desktop Duplication（GPU VideoProcessor 缩放/NV12 转换）、SendInput/HWND 子类化输入注入与捕获、D3D11 flip-model GPU 表面，但交互桌面下的真实采集/输入/视频合成仍需在 Windows 桌面会话验证（SSH session 0 无交互桌面会跳过真实采集测试）；Linux 仍为 `Unsupported`。Windows WebRTC 引擎（clang-cl + Ninja）仍按 `bootstrap_webrtc.py` 构建，首次构建很慢
- 信令与控制面仅 `ws://`/`http://`，WSS/TLS 与鉴权加固（限速、token 轮换等）待后续；公网 P2P 依赖 STUN；STUN/TURN 配置已接入 UI 与持久化并传入 NeoRtc，但当前设置界面只编辑一个 TURN 条目（配置文件支持多条）；LAN 直连发现尚未实现，无信令时配对码可生成但 Controller 暂无法加入，跨设备真实会话仍需信令服务器；配对码生成已迁到 Host 本地，但 join 校验仍由 Server 查表（Host 作为信任根 + 无服务器 LAN 直连为后续方向）
- v0 单会话单 Host + 多 Controller（同时仅一人持有控制租约，其余只读）；不支持服务端持久化、多会话、浏览器 `web-viewer`
- Controller 输入捕获为应用窗口级 `NSEvent` local monitor（不需要额外全局 Input Monitoring 权限），不是全系统全局抓取；相对鼠标模式下使用 `CGAssociateMouseAndMouseCursorPosition(false)` 读取相对位移，窗口失焦自动恢复
- Windows 光标通道目前将 DDA 指针形状按像素光栅化并近似处理 MASKED_COLOR/MONOCHROME 反色（黑色），默认系统光标/常见应用光标为 COLOR；多显示器下 `display_width/height` 使用采集目标显示器尺寸
- 权限自动请求：Host 开启被控时自动请求 Screen Recording 与 Accessibility，并在控制请求/批准时再次请求缺失权限；HostSession 定时轮询权限状态，授权后自动更新 `input_state`、推送 `permissions` 状态并启动/恢复采集。Controller 在点击 Request control 以及控制被授予时自动请求输入监听/Input Monitoring 权限（`CGRequestListenEventAccess`）。设置界面始终展示三项权限状态与手动申请按钮。Metal 视频子视图通过 `hitTest` 返回 nil，避免拦截 Slint UI 和输入捕获窗口的鼠标事件
- 尚未实现剪贴板/文件传输、音频、Agent 执行器与审计落盘（Agent 后续规划见 [`agent-executor.md`](agent-executor.md)）
- H.264 编解码支持硬件/软件选择：macOS 使用 VideoToolbox（`VTCompressionSession` / `VTDecompressionSession`），Windows 使用 Media Foundation 硬件 MFT；硬件不可用或初始化失败时自动回退到 OpenH264 软件编码 / FFmpeg 软件解码。设置界面可分别设置 Host 硬件编码和 Controller 硬件解码；两者独立，软件编码的 H.264 码流可被对端硬件解码（已有跨组合测试）
- 零拷贝视频链路（Phase 1/2/3）：
  - Windows Host：采集输出池化 D3D11 NV12 纹理（`prefer_native_gpu_frames` + `VideoFrame::FromNative`），共享同一 `ID3D11Device`（`RuntimeConfig::gpu_device`）给 D3D11-aware Media Foundation 硬件编码器，经 `MFCreateDXGISurfaceBuffer` 原生表面输入（支持异步 V2 MFT 的 NeedInput/HaveOutput 事件驱动），失败时回退 CPU NV12 输入 MFT 或 OpenH264 软件编码；CPU 回退通过 staging 读回保留。
  - Windows Controller：D3D11-aware Media Foundation 解码器输出原生 NV12 纹理（按 display aperture 裁剪 macroblock padding），经 native `VideoFrame` → `FromWebRtcVideoFrame` 保留 → `D3D11VideoSurface` SRV 直接采样显示；解码器必须在类型协商前设置 `CODECAPI_AVLowLatencyMode`（`VT_UI4`）以避免 Microsoft H.264 解码 MFT 缓存约 20 帧；硬件/原生路径不可用时回退 CPU I420/软件解码。
  - macOS：VideoToolbox 编码消费原生 CVPixelBuffer；解码输出原生 CVPixelBuffer 直通 `MetalVideoSurface`（已实现，已在 macOS 上通过原生 CVPixelBuffer 环回与 `CVMetalTextureCache` 纹理创建测试验证）；CPU I420 回退保留。
  - 详见 `docs/architecture/zero-copy.md`。
