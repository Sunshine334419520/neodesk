# ADR-0002：NeoRtc —— 第一方 C++ RTC SDK

- 日期：2026-12-19
- 状态：已接受

## 背景

项目需要一个通用的实时通信 SDK 封装 WebRTC，供 Neodesk 的 Host、Controller、Viewer、Agent 以及未来其他应用复用，避免上层直接面对 libwebrtc 的复杂度。

## 决策

- **定位**：通用 C++ RTC SDK，不绑定 Neodesk 业务；`namespace neortc`，target `NeoRtc::neortc`。
- **语言与接口**：C++20 公共 API，直接暴露 C++ 接口，不提供 C ABI。
- **实现路线**：内部封装/裁剪 **libwebrtc**；优先通过公开扩展点（`VideoEncoderFactory`、`VideoTrackSource`、日志回调等）和 GN 构建参数定制，源码补丁最小化并集中管理。
- **头文件隔离**：采用 pimpl，公共头文件不出现 libwebrtc 头文件与编译宏。
- **位置**：放在仓库顶层 `src/neortc/`，不放入 `third_party/`；拥有独立 `CMakeLists.txt`，可单独构建与测试。
- **分层**：Engine（封装 libwebrtc：Session/Track/DataChannel/Stats）之上是 Session 层（会话状态机、可插拔 `SignalingTransport`），媒体扩展点包含 `VideoSource`（外部推帧）、编码器注入、`Profile`（`conference` / `remoteDesktop` 调优档位）。
- **线程模型**：回调统一经注入的 `Executor` 派发；订阅使用 RAII `Subscription`；`VideoSource::pushFrame`、`DataChannel::send` 线程安全并定义背压。
- **依赖方向**：`neortc` 零依赖 Neodesk 模块，通过 `Executor`、`Logger` 等接口接收宿主能力。
- **构建产物**：libwebrtc 预编译产物由 CI 按平台产出并缓存，日常开发拉取预编译产物。

## 影响

- 构建需要 gn/ninja 工具链（仅修改 libwebrtc 补丁时）与预编译产物下载流程。
- v0 的 Session 层只实现面向 `neodesk-server` 极简 WS 信令的适配；v1 再评估 SFU adapter（LiveKit/mediasoup 等）。
- 单仓维护，API 稳定或出现第二消费方时可用 `git subtree split -P neortc` 拆为独立仓库。

## 待办 / 未决

- libwebrtc 版本 pin、补丁策略与升级节奏。
- 通用 SDK 的推进节奏：公共 API 保持通用、实现按 Neodesk 需求驱动（讨论中倾向，待最终确认）。
- 视频帧零拷贝路径、自定义编码器接口细节需 POC 验证。
