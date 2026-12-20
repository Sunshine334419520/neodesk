# neodesk-server (v0)

NeoDesk v0 极简控制面 + WebSocket 信令中继服务器（C++20，无第三方网络库依赖）。

## 构建与运行

在仓库根目录构建：

```bash
cmake -S . -B build/top -G Ninja -DNEODESK_BUILD_NEORTC=ON
cmake --build build/top --target neodesk-server
./build/top/server/neodesk-server/neodesk-server --host 0.0.0.0 --port 8080
```

参数：

- `--host ADDR`：监听地址，默认 `0.0.0.0`
- `--port PORT`：HTTP + WebSocket 端口，默认 `8080`（HTTP 控制面与 `/ws` WebSocket 升级共用端口）
- `--session-ttl-sec SECONDS`：配对会话有效期，默认 `600` 秒

## HTTP API

- `GET /health`
- `POST /api/v1/sessions` — Host 创建会话（返回 `session_id`、6 位 `pairing_code`、`host_token`）
- `POST /api/v1/sessions/join` — Participant 使用配对码加入；同一配对码可被多个参与者复用（返回 `session_id`、`participant_id`、`token`、`host_id`、`host_name`）

详见 `docs/protocol/v0.md` 第 4.3 节。

## WebSocket 信令

- 连接 `ws://HOST:PORT/ws`
- 首条消息必须为 `session.join`（`Envelope.session` / `Envelope.from` + payload `{token, role, capabilities}`）
- 服务器校验通过后返回 `session.joined`，并通知已连接对端 `session.peer_joined`
- 仅转发 `signal.offer` / `signal.answer` / `signal.ice`，服务器强制覆盖 `from` 并校验 `session`；断开时广播 `session.peer_left`
- v0 每个会话为 1 个 Host + 多个 Controller（控制租约同一时间仅授予一人）；配对码在 Host 在线期间有效，Host 断开后会话结束；v0 仅支持明文 `ws://`（WSS/TLS 需后续接入或在反向代理层终结）

## 内存状态

全部状态在进程内存中（会话注册表 + 活动连接表），重启后清空；适合 v0 局域网/单机与公网演示部署。
