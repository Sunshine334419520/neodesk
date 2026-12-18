# 项目定位：新时代 Desk

> 状态：探索中（非定论） · 记录于 2026-12-18

## 核心定位

NeoDesk 不是"1 对 1 的远程桌面工具"，而是**人和 Agent 共同参与的新一代桌面 / 实时协作空间**——一个"新时代 Desk"。

关键词：新一代桌面、多人参与、Agent 原生、开源免费、自托管。

## 为什么选远程控制而不是会议软件

讨论中对比过两个方向：

- **会议软件**：开源方案已经成熟（Jitsi、LiveKit、BigBlueButton、Element Call），个人项目增量空间小；公网 SFU/TURN 带宽成本高，免费提供负担重；AI 会议助手（转写、总结、翻译）赛道拥挤，差异化弱。
- **远程控制方向**：
  - 免费对用户有真实价值（TeamViewer、AnyDesk 商业授权不便宜；RustDesk 等开源方案存在，但"Agent 参与操控"几乎空白）。
  - 技术学习面广：屏幕采集（ScreenCaptureKit / DXGI / PipeWire）、硬件编码（VideoToolbox / NVENC / VAAPI）、WebRTC 与 DataChannel、ICE/STUN/TURN、输入注入（CGEvent / SendInput / uinput）、剪贴板与文件传输、权限与安全模型、计算机操作类 Agent。
  - Agent 结合更自然：Agent 作为"参与者"进入会话，能看、能听、被授权后能操作、能解释、能交接。

结论倾向：选远程控制方向，但按"新时代 Desk"来定义产品，而不是做成又一个远程桌面克隆。

## 一多对 / SFU 怎么覆盖

远程协助天然有多方场景：

- 远程会诊 / 多人围观：一个人共享屏幕并授权控制，其他人在旁边看、在语音里讨论（技术支持、教学、结对调试）。
- 协同操作 / 接管：主控者随时把控制权交给另一个人或 Agent。

架构上的自然演进：1 对 1 可以 WebRTC P2P；3 人以上用 SFU 转发（LiveKit、mediasoup 等现成开源方案）。音频、摄像头本来就是媒体轨道，以后加"语音会议"几乎不用动架构。不打算从零写 SFU，先理解和使用现成方案，后期可写一个 mini SFU 当学习项目。

## 名字

最终选的是 **neodesk**。命名时明确过：项目特点是"新时代 Desk"，不是"接力"。

讨论过的候选（仅记录）：
- DeskOS —— 桌面之上的"操作系统层"，人、观众、Agent 共用桌面
- EraDesk —— Era + Desk，直译新时代桌面
- NeoDesk —— 最终选择
- AgentDesk / OurDesk / CoDesk / Deskora

需要注意：`[X]Desk` 在英文里容易被联想成 helpdesk / frontdesk 类客服系统，前缀要带"新一代、智能、共享"的含义。
