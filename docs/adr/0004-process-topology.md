# ADR-0004：客户端双进程拓扑：主程序 + hostd

- 日期：2026-12-19
- 状态：已接受

## 背景

单安装形态需同时承担被控与控制职能。被控侧需要常驻、采集/注入能力与权限隔离；控制侧以 UI 为主。需要确定进程拆分方式。

## 决策

- 一个安装包、两个进程：
  - **`neodesk`（主程序）**：Slint UI（主窗口/托盘/审批/控制指示/通知）、出站会话（Controller/Viewer）、客户端侧输入采集与音频播放、自己的 `neortc::Runtime`、UI 偏好设置。
  - **`neodesk-hostd`（后台服务）**：无界面；入站会话协调、采集/编码/推帧、输入注入、权限闸门、审计、本地执行器 API、自己的 `neortc::Runtime`、设备身份/密钥与 host 配置。
- hostd 做成库（`src/hostd/`），`apps/neodesk-hostd/` 仅为薄可执行入口。
- 两进程经本地 IPC 通信（Unix socket / named pipe，0600、peer 凭据校验、本地 token 握手、版本握手）；**媒体与输入事件不经过 IPC**，只有状态、审批、配置等低流量消息。
- **hostd 永不弹窗**；审批/通知/指示由主程序 UI 承担。主程序不在时新入站连接的处理策略后续细化。
- **v0 简化**：退出应用即全部关闭（hostd 随之停止）。托盘驻留、无人值守等后续再议。
- 所有权：设备身份/密钥、host 配置、被控状态、审计日志归 hostd；UI 偏好归主程序，避免双写冲突。

### hostd 的运行身份与生命周期（按平台）

- **hostd 是“用户 GUI 会话内的后台 agent”，不是系统级守护进程**。屏幕采集、输入注入与无障碍依赖当前登录用户的图形会话与 TCC 授权；root/system 级别进程无法天然操作交互桌面，也未登录时没有可被控的桌面。
- **macOS**：随用户登录启动的 LaunchAgent（推荐 macOS 13+ 的 `SMAppService.agent`；或 `~/Library/LaunchAgents` 的 plist，设置 `RunAtLoad`、`KeepAlive`、`LimitLoadToSessionType=Aqua`）。`neodesk-hostd` 放在 `NeoDesk.app` 内的 Helpers/ 下，与主程序同 Team ID、同签名、Hardened Runtime + 公证；TCC 权限（Screen Recording、Accessibility、Input Monitoring）由 helper 自身发起请求与持有，主程序通过 IPC 查询状态并引导用户授权（helper 进程的 TCC 归属需实测确认）。IPC socket 在用户私有目录，0600 + token。
- **Windows**：session 0 隔离导致 system 进程无法采集/注入交互桌面。若将来需要开机早启动/无人值守/提权，采用 “特权系统服务（生命周期/更新/提权）+ 用户会话 agent（采集/注入）” 形态；系统服务通过 `WTSGetActiveConsoleSessionId` + `CreateProcessAsUser` 等拉起会话 agent。v0 先只做用户会话 hostd。
- **Linux**：`systemd --user` 用户服务（绑定 `graphical-session.target`），采集通过 PipeWire/xdg-desktop-portal（与用户会话授权绑定）。
- **v0 明确不支持登录前/锁屏解锁界面的远程操作**：macOS 的 loginwindow 与 Windows 的 Winlogon/Secure Desktop 属于受保护会话，普通签名应用不应尝试绕过；锁屏/休眠时 hostd 检测并上报不可操作状态。后续若要做，作为独立的系统级课题评估。

## 影响

- 两进程各持独立 `neortc::Runtime`，崩溃互不影响。
- 未来可扩展无界面 Host（仅 hostd）模式。

## 待办 / 未决

- 未来 Windows 特权系统服务（`neodesk-svc`）+ 用户会话 agent 的拉起/控制通道；v0 不做 system 服务。
- 托盘驻留与“关闭窗口 / 退出应用”的精细化策略、无人值守模式与预设凭据。
- 主程序未运行时 hostd 拒绝入站连接的策略落地。
- macOS helper 进程（app bundle 内、同 team 签名）的 TCC 屏幕录制/辅助功能/输入监控权限归属验证，以及 `SMAppService.agent` 的注册/卸载流程。
- 锁屏/休眠状态检测与上报；登录前/锁屏解锁界面远程操作为独立课题，v0 不支持。
