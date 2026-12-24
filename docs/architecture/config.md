# 本地配置（设备级网络基础设施）

> 状态：v0 已实现配置模型、持久化与 Settings → Network & ICE 界面 · 记录于 2026-12-23
>
> 实现位置：`src/config/`（模型与读写）、`src/ui/`（设置界面）、`src/hostd/` 与 `src/client/`（运行时消费）。

## 1. 职责边界

配置分两层：

- **设备级配置**（本文）：信令服务器、STUN/TURN 等网络基础设施与控制授权策略，属于这台设备，保存一次可反复使用。
- **设备身份**（独立文件，由 hostd 内 `src/hostd/identity.*` 实现并拥有）：稳定的 `device_id` 与 `device_name`，见第 5 节。
- **会话级数据**：配对码、session token、控制租约等，属于每次连接，不持久化。

配对区只展示/输入配对码；网络配置集中在 Settings → **NETWORK & ICE**。

## 2. 配置文件

默认路径（可用 `NEODESK_CONFIG_PATH` 环境变量覆盖，`apps/neodesk` 与 `apps/neodesk-hostd` 也支持 `--config PATH`）：

| 平台 | 路径 |
|---|---|
| macOS | `~/Library/Application Support/NeoDesk/config.json` |
| Windows | `%APPDATA%\NeoDesk\config.json` |
| Linux | `$XDG_CONFIG_HOME/neodesk/config.json`（默认 `~/.config/neodesk/config.json`） |

JSON 结构（`schema_version` 当前为 `1`）：

```json
{
  "schema_version": 1,
  "network": {
    "mode": "auto",
    "lan_discovery": true,
    "signaling_url": "ws://192.168.3.7:8080",
    "stun_servers": ["stun:stun.example.com:3478"],
    "turn_servers": [
      {
        "url": "turn:turn.example.com:3478",
        "username": "alice",
        "credential": "secret"
      }
    ]
  },
  "control": {
    "require_approval": false
  }
}
```

字段规则：

- `mode`：`auto` / `lan_only` / `relay`（解析时兼容 `lan`）；`relay` 模式必须配置 `signaling_url`。
- `lan_discovery`：预留的局域网发现开关（v0 尚未实现 LAN 直连发现，字段先持久化）。
- `signaling_url`：`ws://` 或 `wss://`，可为空（当前 v0 真实远程会话仍需信令服务器）。
- `stun_servers`：`stun:` / `stuns:` URL 列表。
- `turn_servers`：`turn:` / `turns:` URL + 可选 username/credential 列表。
- `control.require_approval`：是否需要 Host 手动批准控制请求（默认 `false`）。默认情况下知道/输入配对码即视为授权，Controller 请求控制权时 Host 立即授予（仍可随时撤销）；设为 `true` 后请求进入 `pending`，需在 Host UI 点击 Approve。
- 读取时做空白规范化、去除空项；未知字段忽略；非法内容返回错误，缺失文件返回默认配置。
- 写入采用临时文件 + rename 原子替换；POSIX 下文件权限限制为 `0600`。TURN credential 目前存于本地配置文件，后续可迁移到系统凭据管理器。

## 3. 运行时行为

- `neodesk`（Controller UI）启动时读取配置；`--server-url` 作为调试/自动化覆盖只影响本次运行，不自动写盘；在 Settings 保存后才写入配置文件。
- Controller 创建 `neortc::SessionConfig` 时把 `config::BuildIceServers(network)` 填入 `ice.servers`（STUN 映射为空凭证条目，TURN 带 username/credential）。
- `neodesk-hostd` 启动时读取同一配置文件：`--server-url` 非空时覆盖信令地址，否则使用 `network.signaling_url`；STUN/TURN 同样传入 Host 侧 NeoRtc Session；`control.require_approval` 传入 Host 会话。未配置信令时 Host 仍正常开启并在本地生成配对码，后台信令注册保持 `disabled`/跳过（配对码与 UI RPC 不依赖信令可达）；Controller 加入会话仍必须通过信令服务器。
- UI 保存网络配置后调用 IPC `host.set_network_config` 让运行中的 hostd 立即应用：若 Host 正在托管，会重建会话/采集以使用新的信令与 ICE 配置；控制授权策略通过 `host.set_control_approval` 立即应用到当前会话。即使 hostd 离线，配置也已落盘，下次启动生效。
- 配对码与 token 不写入配置文件。

## 4. 已知限制

- LAN 直连（mDNS/广播发现、Host 本地信令）尚未实现；`mode` / `lan_discovery` 仅持久化。没有信令时 Host 仍可开启并生成配对码，但 Controller 暂时没有传输路径加入；当前跨设备真实会话仍需已配置且可达的信令服务器。
- 设置界面当前编辑一个 TURN 服务器；配置文件格式支持多个 `turn_servers`。
- `wss://` URL 可通过配置校验，但当前网络栈尚未实现 TLS 终结（见远程控制文档限制）。

## 5. 设备身份（Phase 1）

设备身份不放在 `config.json` 中，由 hostd 独立持有；UI 通过 IPC 状态读取 `host_id`/`host_name` 展示。

- 默认路径（可用 `NEODESK_IDENTITY_PATH` 环境变量或 `neodesk-hostd --identity PATH` 覆盖）：
  - macOS: `~/Library/Application Support/NeoDesk/identity.json`
  - Windows: `%APPDATA%\NeoDesk\identity.json`
  - Linux: `$XDG_CONFIG_HOME/neodesk/identity.json`（默认 `~/.config/neodesk/identity.json`）
- JSON 结构：
  ```json
  {
    "schema_version": 1,
    "device_id": "nd1-XXXX-XXXX-XXXX-XXXX-XXXX-XXXX",
    "device_name": "My MacBook"
  }
  ```
- `device_id`：首次启动由平台 CSPRNG 生成 15 字节（120 bit）随机值，编码为 `nd1-` + 24 位 Crockford Base32（6 组 4 位），与硬件信息无关，持久保存。首次创建的 `device_name` 默认取机器名。
- 身份文件缺失时 hostd 自动创建；文件存在但格式非法时报错而不是静默覆盖。原子写入，POSIX 文件权限 `0600`。
- `--host-id` / `--host-name` 仅作为运行时调试覆盖，不写回身份文件。
- 这是 Phase 1（稳定设备标识）。基于公钥/签名的可验证设备身份（Phase 2）暂未实现；身份文件格式预留 `schema_version` 以便后续扩展。
