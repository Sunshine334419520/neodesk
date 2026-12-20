# ADR-0001：全项目 C++ 技术栈，UI 采用 Slint

- 日期：2026-12-19
- 状态：已接受

## 背景

讨论跨平台界面方案后，确定界面框架使用 Slint。项目需要一个统一的语言栈，降低跨组件协作成本，并且 UI 需要与 C++ 业务逻辑直接交互。

## 决策

- 整个项目使用 **C++** 实现，包括桌面客户端、NeoRtc、hostd、服务端。
- 界面采用 **Slint**，通过其 C++ API 集成；`.slint` 文件使用 `slint_target_sources` 编译期生成 C++ 类型。
- `web-viewer`（浏览器观众端）是独立的 TypeScript 应用，不属于 C++ 工程。
- 不为 NeoRtc 设计 C ABI，直接提供 C++ API。

## 影响

- Slint 核心运行时由 Rust 实现，C++ 项目构建时会引入 Rust 组件，CI 需同时准备 C++ 工具链与 Rust 工具链。
- libwebrtc 本身就是 C++，NeoRtc 可直接使用其内部类型并通过 pimpl 隔离头文件。
- 服务端也使用 C++（独立部署、只与客户端共享协议定义）。

## 待办 / 未决

- Slint 构建工具链（CMake 集成、Rust 组件获取方式）在项目初始化时验证。
