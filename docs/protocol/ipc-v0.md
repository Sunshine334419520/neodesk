# NeoDesk 本地 IPC 协议 v0（主程序 ↔ hostd）

> 状态：v0 已实现基础层与握手 · 记录于 2026-12-19
>
> 实现位置：`src/ipc/`（C++，纯本机通信）；网络协议见 [`v0.md`](v0.md)。

## 1. 范围

- **用途**：同一台机器上 `neodesk` 主程序（UI）与 `neodesk-hostd`（被控端后台服务）之间的本地控制/状态通信：host 状态、会话事件、权限审批请求/结果、配置、控制指示。
- **不承载**：音视频媒体、屏幕帧、文件内容（走 WebRTC/native surface）；Agent 执行器的本地接口另设独立端点与权限/审计。
- **不引入第三方 IPC 库**：直接使用系统本地 IPC（macOS/Linux Unix domain socket，Windows Named Pipe）。

## 2. 传输与安全

| 项 | 规则 |
|---|---|
| 传输 | POSIX：`AF_UNIX` + `SOCK_STREAM`；Windows：Named Pipe（同一接口，字节流 + overlapped I/O） |
| 路径 | 用户私有运行目录（Linux `$XDG_RUNTIME_DIR/neodesk/hostd.sock`，macOS 用户目录下短路径）；**绝不监听 TCP** |
| 权限 | socket 文件 `0600`、目录 `0700`；Windows Named Pipe 使用同用户 ACL 且拒绝远程客户端 |
| 对端校验 | 接受连接时校验同 UID（macOS `getpeereid`、Linux `SO_PEERCRED`）；非同一用户直接关闭 |
| Token | hostd 生成随机 token（CSPRNG，建议 32 字节 hex），写入仅当前用户可读的文件（0600，原子写入）；UI 连接时在 `ipc.hello` 中携带 |
| 版本 | `ipc.hello` 带 `protocol_version`；不匹配返回 `ipc.hello_ack`（`accepted=false, error_code=unsupported_version`）并关闭 |
| 超时 | 握手阶段设置读写超时（默认 5s），成功后恢复阻塞；测试覆盖超时 |
| 限制 | 单帧 payload 上限 1 MiB；握手必须是第一帧；未知/畸形帧拒绝 |

## 3. 帧格式

本机 socket 字节流上的分帧：

```text
+------------------+---------------------------+
| length (u32 LE)  | payload (length bytes)    |
+------------------+---------------------------+
```

- `length` 为 payload 字节数，小端；`length <= 1,048,576`（1 MiB）。
- payload 是 UTF-8 JSON：`protocol::Envelope`（与网络协议同一套信封：`v/type/id/session/from/to/seq/payload`），因此复用 `protocol` 的编解码与校验。
- 流式解码支持：一次读取多个帧、一帧跨多次读取；超长长度直接报错并断开。
- 空 payload 帧在帧层合法（JSON 解析会在上层拒绝）。

## 4. 握手流程

```text
Client (UI)                                Server (hostd)
   |---- ipc.hello {protocol_version, client, pid, token} ---->|
   |<--- ipc.hello_ack {accepted:true, server, protocol_version}-|
   |<--- ipc.hello_ack {accepted:false, error_code, message} ---|  (失败后断开)
```

### `ipc.hello` payload

```json
{
  "protocol_version": 1,
  "client": "neodesk-ui",
  "pid": 12345,
  "token": "hex-token"
}
```

### `ipc.hello_ack` payload

```json
{
  "protocol_version": 1,
  "server": "hostd",
  "accepted": true,
  "error_code": "",
  "error_message": ""
}
```

拒绝时：`accepted=false`，`error_code` 为 `auth_failed` / `unsupported_version`，`error_message` 为可读诊断。

握手规则：

- Token 使用常量时间比较；不匹配返回 `auth_failed`，连接关闭。
- 协议版本不匹配返回 `unsupported_version`，连接关闭。
- 第一帧不是 `ipc.hello` 或 payload 非法：返回 `InvalidMessage` 并关闭。
- 握手成功后读写超时重置为 0（阻塞）。

## 5. 消息目录

信封 `type` 与 payload：

| `type` | 方向 | payload |
|---|---|---|
| `ipc.hello` | UI → hostd | 见第 4 节 |
| `ipc.hello_ack` | hostd → UI | 见第 4 节 |
| `ipc.request` | UI → hostd | `{ "method": "host.status", "params": { ... } }`；`Envelope.id` 为请求关联 ID（必填） |
| `ipc.response` | hostd → UI | `{ "ok": true, "result": {...}, "error_code": "", "error_message": "" }` 或 `{ "ok": false, "error_code": "invalid_state", "error_message": "..." }`；`Envelope.id` 对应请求 |
| `ipc.event` | hostd → UI | `{ "event": "host.session_state", "params": { ... } }` |

### 已实现方法/事件（v0 骨架）

请求方法（`src/hostd/hostd_service.cpp`）：

| 方法 | 参数 | 返回 | 说明 |
|---|---|---|---|
| `host.status` | `{}` | 状态快照 | 查询当前 host 状态 |
| `host.set_enabled` | `{ "enabled": bool }` | 状态快照 | 开启/关闭被控；开启时立即本地生成配对码并返回，信令注册在后台进行，不阻塞 RPC；关闭时清理当前会话与租约 |
| `host.debug_incoming_request` | `{ "requester"?: string }`（默认 `controller-1`） | 状态快照 | **调试用**：模拟入站会话并进入 `pending`；需先开启被控且当前无 pending/granted 会话 |
| `host.session.approve` | `{}` | 状态快照 | 批准待处理控制请求，租约进入 `granted` |
| `host.session.deny` | `{}` | 状态快照 | 拒绝待处理请求并清理会话 |
| `host.session.revoke` | `{}` | 状态快照 | 撤销已授予的控制权，会话保留、租约回到 `idle` |
| `host.request_permission` | `{ "kind": "screen_capture" \| "input" }` | 状态快照 | 触发系统权限请求（macOS Screen Recording / Accessibility），并在可用时刷新采集/注入状态 |
| `host.set_video_preferences` | `{ "hardware_encoder": bool }` | 状态快照 | 设置 Host 新连接是否优先使用硬件 H.264 编码（不可用时自动回退软件）；当前连接保持原设置 |
| `host.set_network_config` | `{ "mode"?, "lan_discovery"?, "signaling_url", "stun_servers", "turn_servers" }`（同配置文件 `network` 对象） | 状态快照 | 校验并应用设备级网络配置；Host 正在托管时会用新信令/ICE 配置重建会话（持久化由 UI 写入本地配置文件） |
| `host.set_control_approval` | `{ "require_approval": bool }` | 状态快照 | 设置控制请求是否需要 Host 手动 Approve；默认 `false`（知道配对码即可控制，Host 仍可 Revoke）；立即作用于当前 Host 会话（持久化由 UI 写入 `config.control.require_approval`） |
| `host.diagnostics.set_enabled` / `host.diagnostics.snapshot` | 见实现 | 诊断快照 | 开关/获取详细诊断指标 |

状态快照（`host.status`/各方法的 `result` 以及事件参数）：

```json
{
  "enabled": true,
  "session_id": "session-1",
  "pending_requester": "",
  "lease_state": "granted",
  "lease_requester": "",
  "lease_holder": "controller-1",
  "lease_epoch": 2,
  "can_send_input": true,
  "pairing_code": "ABC123",
  "session_state": "connected",
  "signaling_state": "connected",
  "host_id": "nd1-XXXX-XXXX-XXXX-XXXX-XXXX-XXXX",
  "host_name": "My MacBook",
  "require_control_approval": false,
  "controller_id": "controller-123",
  "input_state": "ready",
  "error": "",
  "video": {
    "hardware_encoder": true
  },
  "capture": {
    "state": "running",
    "width": 1662,
    "height": 1080,
    "captured_frames": 120,
    "delivered_frames": 120,
    "pushed_frames": 118,
    "replaced_frames": 2,
    "dropped_frames": 0,
    "error": ""
  }
}
```

- `lease_state`：`idle` / `pending` / `granted`；`can_send_input` 由 `core::SessionDomain::CanSendInput` 权威裁决。
- 无会话时 `session_id`、`pending_requester` 为空字符串，租约字段为 `idle`/空。
- `capture.state`：`disabled` / `running` / `permission_denied` / `failed`。本地调试模式下开启被控即启动采集；真实 Host 模式（`neodesk-hostd --server-url ws://...`）在 Controller 加入并建立 WebRTC 会话后启动采集，经 `FrameScheduler` 最新帧合并送入 NeoRtc 视频编码；关闭被控、Controller 断开或 hostd 停止时停止。
- `pairing_code` / `session_state`：Host 的配对码与会话状态（`idle` / `pairing` / `connecting` / `connected` / `disconnected` / `error`）；配对码在开启被控时由 Host 本地 CSPRNG 生成，独立于信令是否配置或可达；`controller_id` 为当前 Controller participant ID；`input_state` 为 `disabled` / `ready` / `permission_denied` / `unavailable`；`error` 为最近错误信息。
- `signaling_state`：`disabled`（未配置信令）/ `connecting` / `connected` / `error` / `disconnected`。信令注册与 WebSocket 建连在后台线程执行，失败只更新 `signaling_state`/`error`，不清除配对码、不阻塞 `host.set_enabled`。
- `require_control_approval`：当前是否要求手动批准控制请求；默认 `false`。`lease_state` 在默认模式下直接从 `idle` 进入 `granted`，不会出现 `pending`。
- 正常 Host 模式下 `host.debug_incoming_request` 返回 `invalid_state`；`host.debug_incoming_request` 假会话流程仅在 `HostdService::Options::debug_local_mode = true`（测试/开发显式开关）时启用，与是否配置信令无关。

事件（hostd → UI）：

- `host.state_changed`：参数为完整状态快照；连接建立时 hostd 主动推送一次，之后每次状态变更（开关被控、入站请求、批准、拒绝、撤销）广播。
- 预留后续事件：`host.session_state`、`host.control_activity`、`host.approval_requested`、`host.error`。
- `video.hardware_encoder`：设置界面 “Hardware encoding” 开关；Controller 侧 “Hardware decoding” 是 `neodesk` 本地会话选项（作用于新连接）。
- 设备级网络配置由 UI 写入本地 `config.json`（见 `docs/architecture/config.md`），并通过 `host.set_network_config` 推送给 hostd 立即生效；hostd 启动时也会自行读取配置文件，`--server-url` 可临时覆盖信令地址。
- 预留后续方法：`host.config.get`、`host.config.set`、`host.shutdown`。
- 所有 payload 遵循“未知字段忽略、缺失必填字段报错”的校验规则（与 `protocol` 一致）。

### 端点路径与 Token 文件（已实现）

`src/ipc/endpoint_paths.h/.cpp`：

- 默认运行目录：macOS `$TMPDIR/neodesk-<uid>`，Linux `$XDG_RUNTIME_DIR/neodesk`（无则 `/tmp/neodesk-<uid>`），Windows `%LOCALAPPDATA%\NeoDesk\run`；可用 `NEODESK_IPC_DIR` 覆盖（测试/开发）。
- 目录权限 `0700`；默认文件为 `hostd.sock` 与 `hostd.token`。Windows 上 `hostd.sock` 路径会映射为同用户 ACL 的 Named Pipe（`\\.\pipe\neodesk-...`，`PIPE_REJECT_REMOTE_CLIENTS`，服务端校验客户端进程用户 SID），目录与 token 文件使用受保护 DACL（仅当前用户与 SYSTEM）。
- Token 为 32 字节 CSPRNG 小写 hex（64 字符，Windows 使用 `BCryptGenRandom`）；token 文件原子写入且权限 `0600`，读取时拒绝符号链接、非当前用户文件及组/其他用户可读写文件。

## 6. 线程与生命周期

- UI 与 hostd 各自在专用线程进行阻塞式 socket 读写；`Channel::Send` 线程安全（写互斥），`Receive` 单读者。
- `Channel::Close`/`LocalConnection::Shutdown` 可唤醒阻塞中的收发；对端退出时 `Receive` 返回 `ConnectionClosed`。
- 握手成功的连接上，后续读写默认阻塞（无超时）；具体 RPC 客户端可自行通过 `SetTimeouts` 为请求设置超时。
- 连接断开后 UI 应重新连接并重新握手；hostd 重启后 token 文件与会话状态以 hostd 为准。

## 6.1 RPC 封装（已实现）

`src/ipc/rpc.h/.cpp`、`client.h/.cpp`、`server.h/.cpp`：

- `RpcPeer`：单连接双向 JSON-RPC
  - `RegisterMethod` 处理 `ipc.request` 并自动回 `ipc.response`（未知方法返回 `method_not_found`，处理器失败返回错误码字符串+消息）；
  - `Call`（阻塞 + 超时）/ `CallAsync`（回调恰好一次：响应/超时/断开），请求 ID 自动生成并关联响应；
  - `RegisterEventHandler` 分发 `ipc.event`，支持 `"*"` 通配；
  - 超时线程管理 pending 截止时间；断开时所有 pending 以 `ConnectionClosed` 完成；
  - 可选注入 `Executor` 派发回调/处理器，未注入时在 IPC 线程执行。
- `IpcClient`：连接 + 握手 + 自动重连（指数退避 `initial_delay → max_delay × multiplier`），重连成功后重新注册方法和事件处理器；`Call`/`CallAsync`/`SendEvent` 在未连接时立即返回/回调 `ConnectionClosed`；`OnConnected`/`OnDisconnected` 通知。
- `IpcServer`：监听 + 接受循环、每连接握手与 `RpcPeer`、全局方法/事件注册、`BroadcastEvent`、`SetClientConnectedHandler`（可对客户端发起 `Call`，用于审批等 Host→UI 请求）。
- 测试：`rpc_client_test.cpp` 覆盖请求/响应、远端错误、未知方法、超时、服务端→客户端调用、事件广播、服务端重启后客户端自动重连；`src/hostd/tests/hostd_service_test.cpp` 覆盖 enable → 入站请求 → approve → revoke → deny → disable 全链路；`apps/neodesk-hostd` 与 `apps/neodesk` 提供可执行骨架（UI 侧 `src/ui/host_ui.*` + `src/ui/slint/main_window.slint`）。

## 7. 生产环境评估与待补项

当前实现（`src/ipc`）已具备生产级基础：原生本地 socket、文件权限、同用户校验、Token 握手、常量时间比较、版本校验、帧上限、流式分帧、握手超时与可配置读写超时、非死锁关闭、错误分类、RPC 请求/响应/事件/超时、双向调用、自动重连与退避、单元测试。要支撑长期生产运行，仍需补齐：

1. **Windows 平台验证**：Named Pipe 已实现并通过单元测试，仍需在 Windows CI 和真实 hostd/UI 长时间运行下验证并发重连、超时与取消。
2. **连接/状态细节**：IpcServer 多客户端上限、单客户端慢读/背压与发送队列、Stop 时阻塞在握手中的连接线程等待（受握手超时约束）、客户端在途请求断开后的业务幂等/重试、避免重复审批。
3. **健壮性/资源限制**：最大连接数、慢客户端背压与发送队列、JSON 嵌套深度/大小限制、目录与 token 文件的防符号链接/权限检查。
4. **可观测性**：结构化日志（连接/握手失败原因、请求耗时）、审计（审批/控制操作由 hostd 记录）、指标。
5. **安全强化**：CSPRNG token 生成与原子落盘、token 轮换/权限文件校验、Agent 执行器独立端点权限、可疑连接限速。
6. **测试**：并发/压力/慢读写测试、Windows 平台 CI。

结论：**架构与基础实现适合生产；RPC 封装/超时/重连与 Windows Named Pipe 已完成，补齐资源背压、可观测性与安全运维细节后即可生产使用。**
