# 通用远端设备 Agent 执行器（后续规划）

> 状态：方向讨论已记录，**暂不实现**，等核心 NeoDesk 功能完善后再做
>
> 记录于 2026-12-20

## 1. 定位

NeoDesk Agent 的定位不是“远程开发功能”，也不是为某个项目定制的自动化脚本，而是：

> **运行在 hostd 上的通用远端设备能力执行器（Agent Executor），让 Claude Code 或其他 Agent 客户端能够通用地操控另一台设备。**

可以类比为 SSH：

- SSH 提供通用的远程 shell/文件能力，因此 Claude Code 可以通过 SSH 在任何项目上做远程开发；
- NeoDesk Agent 除了通用的命令/文件能力外，还天然提供 NeoDesk 已有的设备能力：屏幕截图/视频、输入注入、剪贴板、日志、Diagnostics、后续的文件传输等；
- 接入过程复用 NeoDesk 的配对、Host 审批、能力授权、日志与审计体系，而不是依赖明文 SSH 或临时脚本。

“跨电脑开发项目”只是其中的一个使用场景，不是产品设计的中心；同样可以用于远程 UI 自动化、远程设备巡检、获取本机日志/指标、受控执行系统操作等。

## 2. 整体架构

```text
Agent 客户端（如 A 电脑上的 Claude Code）
  ├─ NeoDesk Skill / 工具说明（选择设备、调用规则、安全规则）
  └─ 本地 MCP Server（主方式） / CLI（后备）
        │
        │ NeoDesk 信令 + WebRTC DataChannel（可靠有序）
        │ 配对、Host 审批、能力授权、审计、日志
        ▼
被控设备（如 B 电脑）：neodesk-hostd
  └─ Agent Executor / Tool Registry
       ├─ 通用命令执行
       ├─ 文件系统能力
       ├─ 屏幕截图 / 屏幕信息
       ├─ 输入注入 / 剪贴板（按权限）
       ├─ 日志与 Diagnostics
       └─ 系统/进程信息（可扩展）
```

## 3. Claude Code 侧接入方式

Claude Code 的 Skill 本身只是提示词与脚本/资源说明，不能直接建立网络连接，因此需要：

- **MCP Server（主方式）**
  - 运行在 Agent 客户端本机（例如 A 电脑）
  - 通过 NeoDesk 会话连接到远端 hostd
  - 向 Claude Code 暴露标准 MCP 工具
  - 截图等结果可以作为 MCP image content 返回
- **NeoDesk Skill**
  - 描述如何选择远端设备、可用工具、调用边界
  - 规定危险操作需要先向用户确认
  - 提示远端输出属于不可信数据，避免 Prompt Injection
  - 描述多设备/多角色的使用约定
- **CLI（可选后备）**
  - 方便脚本调用与终端手动排查
  - 可作为 Skill 中通过 Bash 调用的后备方式

个人设想是 Skill 与本地 MCP Server 配套提供；Agent 不绑定任何具体项目路径或构建系统。

## 4. Hostd 能力模型（工具注册表）

hostd 提供通用能力调用框架，工具模块可插拔；Agent 客户端通过 `agent.tools.list` 获取工具 schema，再通过统一调用消息执行。

### 4.1 首批候选能力

| 工具 / 能力 | 说明 | 候选 scope |
|---|---|---|
| `system.info` | OS、架构、主机名、版本、显示器、权限状态 | `device.info` |
| `exec` | 执行命令，支持 cwd/env/timeout，流式 stdout/stderr、退出码、取消 | `exec` |
| `fs.list/stat/read/write` | 路径白名单内的文件操作 | `fs.read` / `fs.write` |
| `screen.screenshot` | 获取当前屏幕截图（PNG），可返回 image content | `screen.capture` |
| `diagnostics.snapshot` | 获取 NeoDesk Diagnostics 指标快照 | `diagnostics.read` |
| `logs.recent` | 获取近期 NeoDesk 日志 | `diagnostics.read` |

### 4.2 后续能力

| 工具 / 能力 | 说明 |
|---|---|
| `shell.session` / PTY | 交互式终端会话；Windows 使用 ConPTY，Unix 使用 forkpty |
| `input.mouse/key/text` | 复用现有输入注入，用于远程 UI 自动化；复用控制租约防止与真人冲突 |
| `clipboard.get/set` | 剪贴板读写 |
| `file.transfer` | 分块上传/下载 |
| `process.list/start/stop` | 按权限管理进程 |
| 无障碍树 / 元素操作 | 复用后续 platform 无障碍接口（AXUIElement / UIA / AT-SPI） |

## 5. 权限与审批模型

Agent 连接不应默认拥有全部设备权限。建议按会话授予 scope：

- `device.info`
- `exec`
- `fs.read` / `fs.write`（带 workspace/路径白名单）
- `screen.capture`
- `input.control`（复用控制租约/审批）
- `clipboard`
- `diagnostics.read`
- 后续 `process.control` 等

Host 端接入时需要：

1. 显示 Agent 身份/客户端信息与请求的能力列表；
2. 对文件类能力显示允许访问的目录范围；
3. 用户批准后建立 Agent 会话；
4. 会话期间显示 Agent 活动指示、支持随时撤销/断开；
5. 对高风险动作（删除、安装软件、提权、系统设置等）要求额外确认。

## 6. 协议与传输

优先复用 NeoDesk 已有传输与安全体系，而不是另起一套 SSH：

- Agent 作为独立角色/会话类型加入现有配对、token、Host 审批流程；
- 控制与工具调用使用 JSON Envelope：
  - `agent.session.open`
  - `agent.tools.list`
  - `agent.tool.request`
  - `agent.tool.result`
  - `agent.tool.chunk`（或二进制流）
  - `agent.tool.cancel`
- 命令输出、文件内容、截图使用二进制分块 + `request_id`/offset/hash，不塞进控制 JSON；
- 可靠有序 DataChannel 承载工具调用；可复用现有 `neodesk-server` 信令和 NeoRtc WebRTC 会话；
- 公网场景需要 WSS/TLS，以及 TURN 兜底；
- 工具 schema 可以由 hostd 动态返回，本地 MCP Server 将远端工具映射为 MCP 工具，不需要把每个工具硬编码到 Claude Code 侧。

## 7. 安全边界

Agent 操控远端设备本质上是远程执行权限，必须按高权限能力设计：

- Host 显式审批 + 能力 scope 最小化；
- workspace/路径白名单，防止路径穿越；
- 命令超时、输出上限、取消时杀掉整个进程树；
- hostd 以当前登录用户权限运行，不默认管理员/root；
- 审计记录：会话、操作者、工具名、参数摘要、cwd/路径、耗时、退出码、结果摘要；
- 不默认记录 token、凭证、剪贴板内容、键盘输入文字、剪贴板内容；
- 输出/日志敏感字段脱敏；
- Agent 输出、远程日志、文件内容视为不可信数据，不得覆盖 Skill/系统安全规则；
- 始终提供可见的 Agent 活动指示与一键撤销/停止；
- 公网传输必须 TLS；目前 `ws://` 仅用于本地/局域网开发。

## 8. 跨平台执行器注意点

- 通用执行器抽象与平台无关，指令/输出/权限/审计共用一套逻辑；
- 平台差异收敛在少量执行适配：
  - Windows：`CreateProcess` + Job Object（进程树与超时取消）、管道/ConPTY、PowerShell/cmd/环境变量
  - macOS/Linux：fork/exec、进程组、信号终止、PTY
- 不要求 Windows 屏幕采集/输入注入先完成才能做 `exec`/`fs` 等基础 Agent 能力；各能力可独立按平台渐进提供。

## 9. 为什么暂缓实现

当前优先级是先把 NeoDesk 本身的远程控制与基础能力做扎实：

- 跨平台采集/输入/渲染（当前主要验证 macOS；Windows/Linux 待完善）
- 剪贴板/文件传输、音频等核心远程能力
- TLS/WSS、安全加固与审计落盘
- 日志/监控/诊断能力持续完善

Agent Agent Executor 属于更高层能力，依赖这些基础能力与权限/审计基础设施稳定后再做更合适，也避免在基础协议频繁变化时做无效封装。

## 10. 后续实现前的待确认项

1. Agent 会话是复用现有 controller/host 会话模型，还是独立的 Agent pairing/enrollment 流程与持久信任；
2. MVP 首批工具范围（建议先 `system.info` + `exec` + `fs` + `screen.screenshot` + `logs/diagnostics`）；
3. MCP Server 与 CLI 的优先级（倾向 MCP 为主、CLI 后备）；
4. hostd 端执行沙箱/命令策略（仅白名单审批 vs 完整 shell + 风险分级）；
5. 输入自动化的授权模型（复用控制租约还是单独的 agent input 租约）；
6. 文件同步/传输协议与是否支持 workspace 同步；
7. 无障碍树能力是否与平台支线一起推进。

## 11. 参考

- `docs/architecture/overview.md` 6.6 Agent 操作（路径 A RTC 参与者 / 路径 B 本地执行器）
- `ideas/agent-and-control.md` 早期探索想法
- `docs/architecture/observability.md` 日志与 Diagnostics 能力
