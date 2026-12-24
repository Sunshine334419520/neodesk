# NeoDesk 总体架构（v0 设计）

> 状态：已确认 · 记录于 2026-12-19
>
> 本文记录当前已达成共识的总体架构框架。具体协议设计（信令消息 schema、DataChannel 消息格式、本地 IPC RPC）暂缓，见文末待定事项。

## 1. 项目定位

NeoDesk 是**人和 Agent 共同参与的新一代桌面 / 实时协作空间**，不是单纯的远程桌面工具。

- 关键词：新一代桌面、多人参与、Agent 原生、开源免费、自托管优先。
- 核心能力方向：远程控制（屏幕采集 + 输入注入 + 剪贴板）、多人观看/语音、控制权授予与转移、Agent 作为参与者或被授权操作。
- v0 目标：1 对 1 远程控制，跨局域网与公网 P2P 可用，配对码连接，Host 端确认授权。

## 2. 技术栈

| 部分 | 选型 |
|---|---|
| 语言 | 全部 C++（客户端、RTC SDK、服务端）；`web-viewer` 为独立 TypeScript 应用 |
| UI | **Slint**，使用 C++ API；`.slint` 声明式视图 + C++ ViewModel |
| RTC | 第一方 SDK **NeoRtc**（C++ API），内部封装/裁剪 libwebrtc |
| 服务端 | `neodesk-server`，独立部署，v0 提供极简 WS 信令与配对控制面 |
| 浏览器观众端 | `web-viewer`，标准 WebRTC + WS 信令 |

相关决策记录见 [`docs/adr/`](../adr/README.md)。

## 3. 角色模型：节点 + 会话内角色

**一个安装形态，一个产品**：安装一次 NeoDesk 就既可以作为被控端，也可以作为控制端 / 观众。

- **节点（Node）**：一次安装的客户端，拥有唯一设备身份（设备 ID、密钥对、设备名），所有角色共用。
- **角色（Role）**：一次会话内的身份，由运行时决定，不在安装时固定：
  - **Host**：被控端，授予他人控制权后接受输入、采集屏幕。
  - **Controller**：控制端，观看画面并发送输入。
  - **Viewer**：观众，只看、可语音、可标注，输入事件在 Host 侧被丢弃。
  - **Agent**：协议级参与者，由“大脑”（云端 / 控制端 / 本机，负责规划对话）与“执行器”（Host 侧本地能力，负责执行）组成；可走 RTC 像真人一样参与，也可走本地执行器做结构化操作。
- 同一个节点可以**同时**承担多个角色和多个会话（边控制别人、边被控协助、边当观众）。
- 设备身份、信任关系、配对、凭证全节点共用；权限按会话独立授予，不跨会话继承。

## 4. 进程与部署拓扑

### 4.1 客户端节点：一个安装包，两个进程

```text
┌─────────────────────── NeoDesk 安装包（同一签名、同版本） ───────────────────────┐
│                                                                                │
│  ┌────────────────────────────────────┐   Unix Socket   ┌───────────────────┐  │
│  │ neodesk（主程序）                     │◄──/ Named Pipe──►│ neodesk-hostd      │  │
│  │  - Slint UI 主线程（主窗口/托盘/审批）  │   本地 IPC      │  - 无界面后台服务    │  │
│  │  - 会话管理（对外控制/观看会话）        │                │  - 入站会话协调      │  │
│  │  - client-core + neortc Runtime     │                │  - 采集/编码/推帧    │  │
│  │  - 输入采集、音频播放                 │                │  - 输入注入         │  │
│  │  - 拥有：UI 状态、设备身份、配置        │                │  - 权限闸门 + 审计   │  │
│  │                                    │                │  - 执行器 API       │  │
│  │                                    │                │  - neortc Runtime   │  │
│  └────────────────────────────────────┘                └───────────────────┘  │
│                                                                                │
└────────────────────────────────────────────────────────────────────────────────┘
```

职责划分：

| 进程 | 负责 | 不负责 |
|---|---|---|
| **neodesk（主程序）** | 所有 UI（主窗口、托盘、审批、控制状态指示、通知）；作为 Controller/Viewer 的出站会话；客户端侧输入采集、音频播放；展示 hostd 上报的状态 | 屏幕采集、输入注入、执行器 |
| **neodesk-hostd** | 常驻监听入站会话；屏幕采集/编码/推帧给 neortc；输入注入；剪贴板/文件；权限闸门；审计日志；本地执行器 API；向主程序上报状态、请求审批 | 不创建任何窗口；不渲染 UI；不做对外控制会话 |

关键约束：

- 两个进程各自持有独立的 `neortc::Runtime`：主程序跑出站会话，hostd 跑入站会话，崩溃互不影响。
- **媒体数据不经过本地 IPC**；IPC 只传控制/状态类低流量消息（状态上报、审批请求与结果、配置、会话信息）。
- `src/hostd/` 做成库，`apps/neodesk-hostd/` 只是薄可执行入口。
- 设备身份/密钥、host 配置、被控状态、审计日志由 hostd 拥有；UI 偏好设置由主程序拥有，避免双写冲突。
- 本地 IPC 安全：socket 权限 0600、同用户校验（peer credentials / named pipe ACL）、本地 token 握手、协议版本握手。
- hostd **永不弹窗**；审批/通知/指示均由主程序 UI 承担（经 IPC）。
- **hostd 是用户 GUI 会话级后台 agent**：macOS 用登录 LaunchAgent（`SMAppService.agent`，`LimitLoadToSessionType=Aqua`），Linux 用 `systemd --user`（`graphical-session.target`）；Windows 的采集/注入同样必须在用户交互会话完成（session 0 服务不能直接操作桌面）。v0 不支持登录前/锁屏解锁界面操作；未来若需 Windows system 特权能力，单独增加 `neodesk-svc` 特权服务负责生命周期/更新/提权并拉起用户会话 agent，不把采集/注入放进系统服务。
- v0 简化：**退出应用即全部关闭**（hostd 随之停止）。托盘驻留、无人值守、Windows 上 hostd 以 system 权限运行等细节列为后续待办。

### 4.2 Host 侧交互原则

- 所有权限裁决都在 Host 端 hostd 的权限闸门内完成；Server 只做签发与转发；客户端只做请求。
- 控制权租约由 Host 端独占权威，经由数据面传递，不依赖 Server 状态。

### 4.3 服务端部署（v0）

```text
                         ┌──────────────── 一台 VPS / Docker Compose ────────────────┐
  浏览器 web-viewer ────►│ 反向代理 (TLS 终结)                                        │
                         │  ├─ /api, /ws ──► neodesk-server（控制面 + 极简 WS 信令）   │
  桌面客户端 ───WSS──────►│  ├─ /          ──► web-viewer 静态资源                     │
       │                 │  └─ STUN（coturn；TURN 为可选 profile）                    │
       │                 └─────────────────────────────────────────────────────────┘
       └──── WebRTC 媒体（UDP）：v0 P2P 直连（局域网 / 公网打洞）────► 其他参与者
```

- **`neodesk-server` v0**：配对码/会话 Token 签发 + 极简 WS 信令转发 + 托管 web-viewer 静态页；状态先放内存 + 可选 SQLite；独立部署，只与客户端共享协议定义。
- **P2P 媒体**：v0 支持局域网直连与公网 P2P（STUN 协助打洞）。信令协议预留“服务端下发 ICE server 配置”的字段，v0 配 STUN；TURN 作为 compose 里的可选 profile，后续启用不需要改协议和客户端。
- **已知限制**：公网纯 P2P 在对称 NAT / 企业防火墙下会失败，v0 接受并在文档中说明；需要稳定跨 NAT 时启用 TURN。
- **v1 起**：多方与语音引入 SFU（LiveKit / mediasoup 等，具体待定）；`neodesk-server` 继续负责业务控制面与权限签发。SFU 不进入 v0。

## 5. 目录结构、模块分层与依赖

### 5.1 目标目录结构

```text
neodesk/
├── CMakeLists.txt / CMakePresets.json
├── cmake/                      # 顶层 CMake 模块与依赖声明（Dependencies.cmake）
├── docs/                       # 正式文档（本文件、ADR、协议规范）
├── ideas/                      # 想法库（非定论）
├── src/                        # 本项目所有第一方 C++ 源码
│   ├── neobase/                # 共享基础库（header-only，仅标准库；可独立 CMake 构建）
│   │   ├── include/neobase/
│   │   └── tests/
│   ├── neortc/                 # 第一方 RTC SDK，可独立 CMake 构建
│   │   ├── include/neortc/
│   │   ├── src/{engine,session,signaling,media,internal}/
│   │   ├── tests/ examples/ patches/ cmake/
│   ├── protocol/               # 线协议定义（纯数据、无 I/O）
│   ├── core/                   # 领域模型与状态机（无 I/O/线程/UI/OS）
│   ├── platform/               # 平台能力接口与实现（macos/windows/linux）
│   ├── signaling/              # Neodesk 信令实现 + neortc SignalingTransport 适配
│   ├── agent/                  # 本地执行器 API、审批与审计辅助
│   ├── ipc/                    # 主程序 ↔ hostd 本地 RPC
│   ├── client/                 # 出站会话：控制/观看
│   ├── hostd/                  # 入站会话：采集/注入/权限闸门/审计
│   └── ui/                     # Slint 视图 + ViewModel（.slint 位于 ui/slint/）
├── apps/
│   ├── neodesk/                # 主程序（Slint UI）
│   └── neodesk-hostd/          # hostd 薄入口
├── server/                     # neodesk-server（独立构建/部署）
├── web-viewer/                 # 浏览器观众端（独立 TS 应用）
├── third_party/                # 仅第三方（如 libwebrtc 预编译产物，入库忽略）
├── tools/                      # 开发/打包/协议检查脚本
└── tests/                      # 跨模块集成与端到端测试
```

### 5.2 分层

```text
表现层      ui/（Slint 视图 + ViewModel）   ipc/（本地 RPC）
              ▼
应用服务层  client/  hostd/  agent/  signaling/
              ▼
领域层      core/（领域状态机）  protocol/（线协议定义）
              ▼
基础设施层  src/neortc/（RTC SDK）  src/platform/（OS 能力）  src/neobase/（共享基础件）
              ▼
            libwebrtc / OS SDK / 独立部署的 Server
```

### 5.3 模块与依赖

| CMake target | 目录 | 依赖 | 职责 |
|---|---|---|---|
| `NeoBase::neobase` | `src/neobase/` | 标准库 | 共享基础库：通用 `Result<T, E>` 等（header-only） |
| `NeoRtc::neortc` | `src/neortc/` | neobase + libwebrtc | 通用 RTC SDK：Session/Track/DataChannel/信令抽象 |
| `Neodesk::protocol` | `src/protocol/` | neobase | 信令 JSON、DataChannel 消息、能力位/租约消息定义；纯数据 |
| `Neodesk::core` | `src/core/` | neobase, protocol | 领域模型与状态机；不碰 I/O、线程、OS、UI |
| `Neodesk::config` | `src/config/` | neobase | 设备级本地配置（信令、STUN/TURN、控制授权策略）模型、校验与原子持久化 |
| `Neodesk::platform` | `src/platform/` | neobase, OS SDK | 平台能力接口 + 三平台实现；不依赖上层 |
| `Neodesk::signaling` | `src/signaling/` | neobase, protocol, neortc | 实现 Neodesk 信令协议，适配 `neortc::SignalingTransport` |
| `Neodesk::client` | `src/client/` | neobase, protocol, core, platform, neortc, signaling | 出站会话逻辑 |
| `Neodesk::agent` | `src/agent/` | neobase, protocol, core | 本地执行器接口、审批与审计辅助 |
| `Neodesk::hostd` | `src/hostd/` | neobase, protocol, core, platform, neortc, signaling, agent | 入站会话协调、采集推帧、注入、权限闸门、审计 |
| `Neodesk::ipc` | `src/ipc/` | neobase, protocol | 主程序与 hostd 之间的本地 RPC |
| `Neodesk::ui` | `src/ui/` | neobase, core（仅类型）, Slint | `.slint` 视图 + ViewModel；命令经抽象接口由 app 组装 |
| `neodesk` | `apps/neodesk/` | ui, client, ipc, neobase | 主程序组装入口 |
| `neodesk-hostd` | `apps/neodesk-hostd/` | hostd, ipc, neobase | hostd 薄入口 |
| `neodesk-server` | `server/` | protocol（仅 schema 头文件） | 独立部署的控制面 + WS 信令 |
| `web-viewer` | `web-viewer/` | — | 独立 TS 应用，只对齐协议文档 |

依赖规则（建议用 CI 检查 `#include` 违规）：

1. 只允许向下依赖，无环：`apps → 表现层/应用服务层 → 领域层 → 基础设施层`。
2. `neobase` 仅依赖标准库，是 Neodesk 与 NeoRtc 共享的基础库；`neortc` 零依赖 Neodesk 模块（只依赖 `neobase`），可独立 `cmake -S src/neortc` 构建并运行测试。
3. `ui` 不包含 `neortc`、`platform`、`hostd` 头文件，只通过 ViewModel 抽象接口交互。
4. `core` / `protocol` 不依赖任何 I/O；时间相关行为（租约超时等）由注入的时钟/事件驱动。
5. `platform` 不依赖 `core` / `protocol`，接口参数用简单结构体/帧类型。
6. `server` 与 `web-viewer` 只共享协议定义，不链接客户端 C++ 库。

### 5.4 NeoRtc 设计要点

- 公共 C++20 API，`namespace neortc`，头文件 `neortc/*.h`，target `NeoRtc::neortc`。
- pimpl 隔离 libwebrtc：公共头文件不出现 libwebrtc 头文件与编译宏；不提供 C ABI。
- 内部封装/裁剪 libwebrtc：优先使用公开扩展点（`VideoEncoderFactory`、`VideoTrackSource`、`Logger` 等）与 GN 构建参数；源码补丁最小化并集中于 `patches/`，按上游 pin 版本 + 定时同步。
- libwebrtc 预编译产物由 CI 按平台产出，日常开发拉取预编译产物。
- 扩展点：`VideoSource`（外部推帧，支持平台原生帧/零拷贝）、`EncoderFactory` 注入、`Profile`（`conference` / `remoteDesktop` 等调优档位）、`SignalingTransport` 可插拔（v0 对接 Neodesk WS 信令，v1 可加 SFU adapter）、`Executor` 回调派发、`Logger` 日志接口。
- 线程模型：内部封装 libwebrtc 线程，回调统一经注入的 `Executor` 派发；订阅用 RAII `Subscription` 管理生命周期；`VideoSource::pushFrame` 与 `DataChannel::send` 线程安全并定义背压策略。
- 定位：通用 RTC SDK，不依赖、不绑定 Neodesk 业务；在单仓中以顶层目录维护，API 稳定或出现第二消费方时可用 `git subtree split -P neortc` 拆为独立仓库。

## 6. 关键数据流

### 6.1 通道约定

| 通道 | 传输 | 可靠性 | 承载内容 |
|---|---|---|---|
| 信令 WS | Client/Host ↔ `neodesk-server` | 可靠有序 | 配对、批准、加入房间、SDP/ICE 交换、ICE server 配置、参与者元数据 |
| 媒体轨道 | WebRTC SRTP（P2P） | 实时 | 屏幕视频、麦克风/系统音频 |
| `control` DataChannel | WebRTC SCTP | 可靠有序 | 控制租约消息、聊天、标注、剪贴板元数据 |
| `input` DataChannel | WebRTC SCTP | 无序、不可靠/有限重传 | 鼠标移动、滚轮（可合并丢弃） |
| `input-events` DataChannel | WebRTC SCTP | 可靠有序 | 按键按下/抬起、鼠标点击等离散事件 |
| `file` DataChannel | WebRTC SCTP | 可靠有序 | 文件分块传输 |
| 本地 IPC | Unix socket / named pipe | 可靠有序 | 主程序 ↔ hostd：状态、审批、指示、配置 |

### 6.2 会话建立

1. Host 用户开启「允许被控」→ hostd 本地生成配对码并立即返回；若配置了信令服务器则在后台注册/创建会话并获得 WS 地址 + ICE server 配置。
2. Controller 输入配对码 → server 查表通知 hostd → 签发双方会话 Token（内含能力位）→ 双方连接 WS 信令交换 SDP/ICE → ICE 连通（STUN 打洞）→ WebRTC P2P 建立。
3. 默认情况下知道配对码即授权控制，Controller 请求控制时 Host 立即授予，不弹出手动确认；Settings 可开启 `control.require_approval` 要求 Host UI Approve/Deny，Host 可随时 Revoke。
4. Host 发布屏幕视频；建立 `control` / `input` / `input-events` / `file` 数据通道。

### 6.3 屏幕视频流

- Host：`platform` 采集（ScreenCaptureKit 等）→ hostd 帧调度/背压（过载时编码前丢帧，采集线程永不阻塞）→ `neortc::VideoSource::pushFrame` → libwebrtc 硬件编码（`RemoteDesktop` profile / screenshare hint）→ SRTP → Client 解码 → `VideoSink` 回调 → `ui` 的 `VideoSurface` → Slint 渲染。
- 视频帧不走 Slint 属性系统，只有状态（分辨率、码率、延迟、连接状态）走 ViewModel 属性。
- 采集帧带 Host 时钟戳随帧传递，用于各段延迟统计。
- v0 单层编码即可；v1 起支持 simulcast 分层，按角色（控制端高档 / 观众低档）和窗口尺寸订阅，切换时请求关键帧。

### 6.4 输入事件流

- Client 视频区获得焦点时捕获指针/键盘事件 → 归一化坐标（Host 通过 `control` 通道下发显示器布局元数据：各屏原点、分辨率、缩放，布局变化时更新）→ 按类型走 `input` / `input-events` 通道。
- 键盘事件发送“物理键码 + 产生的文本 + 修饰键状态”，Host 按本机布局决定按键注入或合成文本。
- 事件带单调序号与 Client 时间戳；Host 丢弃乱序的过期移动事件。
- hostd 会话循环 → 权限闸门（是否为当前租约持有者、租约是否有效、能力位是否含控制）→ 坐标反算（多显示器/DPI）→ 注入线程串行注入（CGEvent / SendInput / uinput）。
- 连接断开或租约回收时释放所有按下的键与鼠标按钮，防止卡键。

### 6.5 控制权租约

- 状态机：`Idle → Pending → Granted(holder, ttl) → Idle`；Host（hostd）是唯一权威，客户端 UI 仅依据广播渲染；消息带单调 epoch 防旧消息覆盖。
- 流程：Controller 经 `control` 通道发 `lease.request` → hostd → IPC → Host UI 弹窗确认 → hostd 置 `Granted` 并广播 `lease.granted`（同时更新 Host 端指示），持有者开始发送输入；持有者周期 `lease.renew`，超时或断线由 hostd 自动回收并广播 `lease.revoked`。
- 能力与会话 Token 中的“控制能力”是入场资格；租约决定“此刻谁能实际发输入”，二者分离。
- **v0 简化**：持有有效配对码加入的 Controller 默认可直接请求并立即获得控制租约（配对码即授权；可通过 `control.require_approval` 改为 Host 手动批准），内部仍用同一状态机；多人申请、接力、转移留到 v2。
- Agent 复用同一租约机制，Host 可随时收回。

### 6.6 Agent 操作

- **路径 A（RTC 参与者）**：Agent 大脑作为参与者加入会话，订阅画面/音频，通过 `control` 通道申请租约，经 `input` / `input-events` 发输入；权限与真人一致，不改 Host。
- **路径 B（本地执行器）**：Agent 大脑经 `agent` DataChannel 或本地 socket 向 hostd 执行器发结构化请求（无障碍树、元素操作、截图、输入文本等）→ 能力检查（如 `agent.execute`）+ 风险分级 → 低风险直接执行、高风险经 IPC 由 Host UI 弹窗审批 → `platform` 无障碍接口（AXUIElement / UIA / AT-SPI）或注入执行 → 返回结构化结果 + 写审计日志。
- 结构化操作优先（元素 ID），像素截图作为兜底；审计在 hostd 无条件记录。
- v0 只预留接口与权限模型（`agent` 通道、操作者 + 能力位建模），Agent 功能实现排到后续版本。
- 后续将 Agent Executor 定位为通用远端设备能力执行器（通过 Claude Code Skill + MCP/CLI 调用，不绑定具体项目或远程开发场景），详细讨论记录见 [`agent-executor.md`](agent-executor.md)；待核心远程能力完善后再实现。

## 7. v0 范围与约束（已确认部分）

- 全项目 C++；UI 使用 Slint C++ API；`web-viewer` 为独立 TS 应用。
- 单产品、单安装包；节点 + 会话内角色模型；主程序与 hostd 双进程；hostd 不弹窗。
- v0 退出应用即全部关闭。
- 服务端：自托管 `neodesk-server`，极简 WS 信令（JSON 消息），配对码 + 会话 Token + 能力位下发。
- 媒体：v0 P2P，覆盖局域网与公网打洞（STUN）；TURN 可选、后续启用；SFU 不进入 v0。
- 浏览器 viewer 按路线图纳入 v0 方向（静态页由 server 托管，标准 WebRTC + WS 信令）。
- 输入通道拆分：`input`（无序不可靠运动事件）+ `input-events`（可靠有序离散事件）。
- 控制租约 v0 简化为批准即授予唯一控制者。

## 8. 待定事项与待办

- **具体协议设计**：信令 JSON schema、DataChannel 消息格式、本地 IPC RPC、能力位枚举、错误码 —— 暂缓，后续单独立项。
- **Slint 专项 POC**（早期验证）：视频帧呈现路径（CPU 拷贝 vs GPU 纹理导入）、输入事件采集精度（原始键码/多屏坐标）、托盘与置顶控制指示、中文输入法。
- **构建与依赖**：libwebrtc 预编译 CI 流水线、版本 pin 与升级节奏；Slint C++ 运行时所需 Rust 工具链在 CI 中的配置。
- **TURN**：coturn 部署与凭证下发细节；公网 P2P 失败的已知限制写入用户文档。
- **v1 SFU 选型**：LiveKit vs mediasoup vs 自研 mini SFU；NeoRtc Session 层适配器；E2EE 引入时机。
- **hostd 后续**：Windows 上以 system 权限运行的方案、无人值守模式、托盘驻留与退出策略细化、headless Host、macOS helper 进程的 TCC 权限归属验证。
- **平台顺序**：倾向先做 macOS 做深，待正式确认。
- **NeoRtc 通用 SDK 节奏**：公共 API 保持通用，实现按 Neodesk 需求推进（讨论中倾向，待最终确认）。
