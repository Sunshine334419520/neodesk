# ADR-0010：测试框架选用 GoogleTest + CTest

- 日期：2026-12-19
- 状态：已接受

## 背景

此前测试只是自写 `CHECK` 宏的可执行文件，由 CTest 注册运行。后续需要测试 Result 的前置条件终止行为（死亡测试）、异步 Session/线程事件顺序、抽象接口替身（Executor/SignalingTransport/VideoSink）等。对比 Catch2 与 GoogleTest 后确定采用 GoogleTest。

## 决策

- 使用 **GoogleTest**（同时启用 GoogleMock 以便后续测试替身使用）作为单元测试框架，CTest 作为运行器（`gtest_discover_tests` 注册用例）。
- 版本 pin：`063de7e9578f82b369302001269680b4b1553359`（tag `v1.18.0`），通过 FetchContent 获取，源码缓存 `third_party/fetch/googletest-src`，构建目录在各自构建树的 `_deps/googletest-build`。
- 依赖声明在 `cmake/GoogleTestDependency.cmake`：
  - 顶层通过 `cmake/Dependencies.cmake` 引入；
  - `neobase` 与 `neortc` 独立构建启用测试时自行 include 该文件（若 `GTest::gtest_main` 尚未定义）。
- 现有测试（`neobase_result_test`、`neortc_error_result_test`、`neortc_api_smoke_test`）迁移到 GoogleTest；新增测试统一用 GoogleTest 编写。
- 选择理由：内置死亡测试（用于验证 `Result` 的 abort 语义）、fixture/参数化测试与 GMock 适合后续异步/接口测试，生态与 IDE/CI 支持成熟。Catch2 语法更简洁且内置 benchmark，但缺少死亡测试与 Mock。

## 影响

- 顶层和独立测试构建首次配置时会拉取并构建 GoogleTest（缓存后复用）。
- 测试注册由单个 `add_test` 变为每个 `TEST` 一个 CTest 用例，便于 `ctest -R` 过滤。
- 测试执行文件不再自带 `main`（链接 `GTest::gtest_main`）。

## 待办 / 未决

- 是否用 GoogleTest 重写/替换 `tests/smoke/spdlog_smoke.cpp`（当前仍为简单可执行文件）。
- 复杂 WebRTC 环回测试的 fixture/超时策略在 P1 阶段细化。
