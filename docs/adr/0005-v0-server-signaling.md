# ADR-0005：v0 服务端与极简 WS 信令 + P2P

- 日期：2026-12-19
- 状态：已接受

## 背景

WebRTC 建连需要带外信令与 NAT 穿透能力。v0 需要支持局域网与公网 P2P 使用；服务端方案在“自研极简信令”与“直接依赖 SFU（如 LiveKit）”之间讨论后确定。

## 决策

- **v0 采用自研极简 WS 信令 + P2P 媒体**，不部署 SFU。
- **`neodesk-server`（自托管、独立部署）** v0 职责：
  - 配对码 / 会话 Token 签发（Token 内含能力位）；
  - 极简 WS 信令转发：加入/离开、SDP/ICE 交换、参与者元数据；
  - 下发 ICE server 配置；
  - 托管 `web-viewer` 静态资源。
  - 状态先放内存 + 可选 SQLite；信令消息 v0 使用 JSON。
- **STUN**：v0 需要（可用自托管 coturn 或公共 STUN），用于公网 P2P 打洞。
- **TURN**：作为 docker compose 中的可选 profile，后续启用；信令协议预留 ICE server 下发字段，使启用 TURN 不需要改协议和客户端。
- **已知限制**：对称 NAT / 企业防火墙下纯 P2P 会失败，v0 接受并记录限制。
- 部署形态：Docker Compose（反向代理 TLS、neodesk-server、web-viewer、STUN/coturn、可选 TURN）。
- 服务端为独立部署单元，只与客户端/`web-viewer` 共享协议定义，不链接客户端 C++ 库。

## 影响

- v1 多方与语音需要引入 SFU，由 NeoRtc Session 层增加对应 adapter；`neodesk-server` 继续负责控制面与权限签发。
- 协议详细 schema（配对、Token、信令消息）暂缓设计。

## 待办 / 未决

- TURN 部署与短期凭证下发细节。
- v1 SFU 选型（LiveKit / mediasoup / 自研 mini SFU）与接入方式。
- 控制面状态存储从内存/SQLite 演进到多实例的方案（后续）。
