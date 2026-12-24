# ADR-0012：配对码作为控制授权与手动批准设置

- 日期：2026-12-23
- 状态：已接受

## 背景

v0 早期 Host 收到控制请求后需要用户在 Host UI 手动 Approve。实际使用中，配对码本身就是 Host 生成并只展示给可信对象的入场凭证；已经知道配对码还要每次手动确认是冗余的。另外，是否要求手动确认属于使用偏好，应可配置。

## 决策

1. **配对码即授权**：Controller 通过信令服务器用有效配对码加入会话后，请求控制权时 Host 默认立即批准并广播 `control.lease.grant`，不进入 `pending`、无需 Host UI 确认。Host 仍可随时 `Revoke`。
2. **手动批准作为设备设置**：配置文件 `control.require_approval`（默认 `false`）控制是否回到 `pending + Approve/Deny` 流程；Settings 提供 `Require approval` 开关，切换后立即持久化并通过 IPC `host.set_control_approval` 应用到当前 Host 会话。
3. **信令服务器仍是会话入口**：Controller 必须通过信令服务器按配对码加入会话；不引入局域网自动发现/无信令直连路径。
4. **配对码生成在 Host 本地**：用于维持「信令不可达不影响本地配对码与 RPC」的既有约束；Host 通过 `POST /api/v1/sessions` 把配对码登记到信令服务器作为会话查表索引。配对码冲突/重试策略与生成方归属可另行讨论。

## 影响

- 默认连接流程更顺畅：输入配对码 → 建立会话 → 请求控制 → 立即获得控制权。
- 需要确认的场景可开启 Settings 中的开关，保留原有 Approve/Deny UI 与状态机。
- `host.set_control_approval` 立即生效；hostd 启动时从 `config.json` 读取该设置。

## 待办 / 未决

- 配对码由 Host 还是信令服务器生成的最终规则，以及 Host 注册收到 `409 conflict` 时自动换码重试。
- 持久化设备身份与更强认证机制。
