# 架构决策记录（ADR）

这里记录 NeoDesk 已确认的架构决策，每条决策一个文件，编号递增，状态为“已接受”的决策作为实现依据。总体架构说明见 [`../architecture/overview.md`](../architecture/overview.md)。

| 编号 | 标题 | 状态 |
|---|---|---|
| [0001](0001-cpp-stack-and-slint-ui.md) | 全项目 C++ 技术栈，UI 采用 Slint | 已接受 |
| [0002](0002-neortc-sdk.md) | NeoRtc：第一方 C++ RTC SDK | 已接受 |
| [0003](0003-single-client-node-roles.md) | 单安装形态：节点 + 会话内角色 | 已接受 |
| [0004](0004-process-topology.md) | 客户端双进程拓扑：主程序 + hostd | 已接受 |
| [0005](0005-v0-server-signaling.md) | v0 服务端与极简 WS 信令 + P2P | 已接受 |
| [0006](0006-module-layering.md) | 模块分层、目录结构与依赖规则 | 已接受 |
| [0007](0007-webrtc-source-management.md) | WebRTC 源码管理：上游固定基线 + 最小补丁集 + 自动拉取构建 | 已接受 |
| [0008](0008-neobase-result.md) | 将 base 提升为顶层共享库 neobase，自实现通用 Result | 已接受 |
| [0009](0009-dependency-management.md) | 第三方依赖管理：FetchContent 精确 pin，暂不引入 Conan | 已接受 |
| [0010](0010-test-framework.md) | 测试框架选用 GoogleTest + CTest | 已接受 |
| [0011](0011-video-presentation-native-gpu.md) | 视频呈现采用各平台原生 GPU 渲染，不引入 SDL3 | 已接受 |
| [0012](0012-pairing-code-authorization.md) | 配对码作为控制授权与手动批准设置 | 已接受 |
| [0013](0013-device-identity.md) | 设备身份（Phase 1：持久化随机 device_id） | 已接受 |

## 模板

```markdown
# ADR-XXXX：标题

- 日期：
- 状态：提议 / 已接受 / 已废弃 / 被 ADR-XXXX 替代

## 背景

## 决策

## 影响

## 待办 / 未决
```
