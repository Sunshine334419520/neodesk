# ADR-0008：将 base 提升为顶层共享库 neobase，自实现通用 Result

- 日期：2026-12-19
- 状态：已接受

## 背景

NeoRtc 需要在公共 API 中返回错误结果，同时保持可独立构建、零依赖 Neodesk 应用模块。原规划中的 `src/base/` 属于 Neodesk 应用侧基础模块，直接让 NeoRtc 依赖它会破坏边界与层次。另一方面，业务层也需要同一套 Result 习惯。

另外讨论了使用 C++23 `std::expected` 或第三方 `tl::expected` 的选项：
- 项目确定停留在 **C++20**，不使用 C++23；
- 不希望在公共头文件中引入第三方类型（`tl::expected`），以保持边界干净。

## 决策

- 将原 `src/base` 提升为顶层共享基础库 **`src/neobase/`**（header-only，仅依赖标准库，C++20，CMake target `NeoBase::neobase`）。
  - Neodesk 各模块与 NeoRtc 都可以依赖 `neobase`；`neortc` 仍然零依赖 Neodesk 模块。
  - `neobase` 不依赖 Slint、WebRTC、OS API 或任何上层模块。
- 自实现通用 **`neobase::Result<T, E>`**（`include/neobase/result.h`），含 `Result<void, E>` 特化：
  - 错误类型 `E` 由使用方指定（NeoRtc 使用 `neortc::Error`，Neodesk 使用业务错误类型），跨层时显式转换。
  - 支持隐式构造 `Result` 于值/错误；`has_value()`、`operator bool`、`value()`/`operator*`/`operator->`、`error()`、`value_or()`；
  - 支持 move-only 的 `T`/`E`；
  - 不抛异常；错误状态下调用 `value()` 等属于前置条件违背，debug 断言、release `std::abort()`；
  - 内部基于 `std::variant<T, E>`（`Result<void, E>` 使用 `std::variant<std::monostate, E>`）；
  - 暂不实现 monadic 操作（`map`/`and_then`/`or_else`），出现实际需求后再补。
- 暂定义 `neortc::Error`/`neortc::Result` 别名的方式：`template <class T> using Result = neobase::Result<T, neortc::Error>;`（公共头文件引用 `<src/neobase/result.h>`）。
- 测试：`src/neobase/tests/result_test.cpp`（覆盖值/错误访问、隐式转换、move-only 值/错误、`void` 特化、`operator->` 等），通过 CTest 运行。

## 影响

- 目录结构：新增顶层 `src/neobase/`，移除规划中的 `src/base/`；原计划放在 `src/base` 的日志/Executor/配置路径等通用件，后续按需评估是否上移至 `neobase`。
- NeoRtc 的 `cmake -S neortc` 独立构建会自动引入 `../neobase`；将来拆分 NeoRtc 仓库时 `neobase` 作为一个极小的共享子模块/依赖跟随。
- 公共 API 不含 C++23 或第三方头文件依赖，C++20 编译器即可。

## 待办 / 未决

- `neortc::Error` 与 `ErrorCode` 的具体枚举/结构，以及跨层错误转换约定。
- `neobase` 后续是否纳入通用 `Executor` / `Logger` / 日志等基础设施接口。
