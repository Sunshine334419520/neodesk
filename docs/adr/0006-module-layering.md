# ADR-0006：模块分层、目录结构与依赖规则

- 日期：2026-12-19
- 状态：已接受

## 背景

项目初始为空仓，需要确定目录结构与代码分层，确保 UI、业务、协议、RTC、平台能力、服务端之间的边界清晰，便于独立测试与未来拆分。

## 决策

### 目录结构

```text
neodesk/
├── CMakeLists.txt / CMakePresets.json
├── docs/                       # 正式文档
├── ideas/                      # 想法库（非定论）
├── src/                        # 所有第一方 C++ 源码
│   ├── neobase/                # 共享基础库（header-only，仅标准库；可独立 CMake 构建）
│   ├── neortc/                 # 第一方 RTC SDK，可独立 CMake 构建
│   ├── protocol/               # 线协议定义（纯数据、无 I/O）
│   ├── core/                   # 领域模型与状态机（无 I/O/线程/UI/OS）
│   ├── platform/               # 平台能力接口与实现（macos/windows/linux）
│   ├── signaling/              # Neodesk 信令实现 + neortc 适配
│   ├── agent/                  # 本地执行器 API、审批与审计辅助
│   ├── ipc/                    # 主程序 ↔ hostd 本地 RPC
│   ├── client/                 # 出站会话
│   ├── hostd/                  # 入站会话
│   └── ui/                     # Slint 视图 + ViewModel
├── apps/
│   ├── neodesk/                # 主程序
│   └── neodesk-hostd/          # hostd 薄入口
├── server/                     # neodesk-server
├── web-viewer/                 # 浏览器观众端（TS）
├── third_party/                # 仅第三方依赖产物
├── tools/
└── tests/
```

### 分层

- 表现层：`ui/`、`ipc/`
- 应用服务层：`client/`、`hostd/`、`agent/`、`signaling/`
- 领域层：`core/`、`protocol/`
- 基础设施层：`src/neobase/`、`src/neortc/`、`src/platform/`

### 依赖规则

1. 只允许向下依赖，无环。
2. `neobase` 仅依赖标准库，是 Neodesk 与 NeoRtc 共享的基础库；`neortc` 零依赖 Neodesk 模块（只依赖 `neobase`），可独立 `cmake -S src/neortc` 构建并测试。
3. `ui` 不包含 `neortc`、`platform`、`hostd` 头文件，只通过 ViewModel 抽象接口交互。
4. `core` / `protocol` 不依赖 I/O；时间相关行为通过注入的时钟/事件驱动。
5. `platform` 不依赖 `core` / `protocol`。
6. `server` 与 `web-viewer` 只共享协议定义，不链接客户端 C++ 库。
7. `apps/` 只做组装与入口，不放业务逻辑。

### CMake target 约定

`NeoBase::neobase`、`NeoRtc::neortc`、`Neodesk::protocol`、`Neodesk::core`、`Neodesk::platform`、`Neodesk::signaling`、`Neodesk::client`、`Neodesk::agent`、`Neodesk::hostd`、`Neodesk::ipc`、`Neodesk::ui`，可执行目标 `neodesk`、`neodesk-hostd`、`neodesk-server`。

## 影响

- 建议在 CI 中加入 `#include` 依赖检查，防止跨层包含违规。
- `signaling/` 独立成库，保持 `protocol/` 纯净无 I/O。

## 待办 / 未决

- 协议设计暂缓（信令 schema、DataChannel 消息、本地 IPC RPC、能力位枚举、错误码）。
- 各目录初始骨架与 CMake 配置待项目初始化时搭建。
