# ADR-0009：第三方依赖管理 —— FetchContent 精确 pin，暂不引入 Conan

- 日期：2026-12-19
- 状态：已接受

## 背景

项目需要引入日志库 spdlog 等通用第三方依赖。评估了 Conan 2、vcpkg、CMake FetchContent / CPM、git submodule 等方案；项目同时包含特殊构建系统的 WebRTC（gn/ninja + 补丁）与后续的 Slint（Rust 运行时 + C++ API）。需要一套轻量、可复现、跨平台且不破坏 NeoRtc 独立性的依赖管理方式。

## 决策

- **暂不引入 Conan / vcpkg**。当前阶段使用 CMake 内置的 **FetchContent** 统一管理常规第三方依赖，集中声明在顶层 `cmake/Dependencies.cmake`。
- 依赖来源缓存在仓库 `third_party/fetch/`（已加入 `.gitignore`），跨构建目录复用；设置 `FETCHCONTENT_UPDATES_DISCONNECTED=ON` 避免每次配置联网检查；可用 `FETCHCONTENT_SOURCE_DIR_<NAME>` 指向本地源码。
- 每个依赖必须 pin 到精确 commit hash（或带校验和的发布产物）；升级依赖通过修改 pin 并提交评审。
- **WebRTC 不走这套机制**，继续使用 `src/neortc/tools/bootstrap_webrtc.py`（见 ADR-0007）。
- 第三方库头文件不得出现在 `neobase` / `neortc` 的公共头文件中；spdlog 属于 Neodesk 侧依赖，后续通过日志接口（如 `Logger`）封装使用。
- 触发重新评估包管理器的条件：出现多个重型二进制依赖（Boost、FFmpeg、OpenSSL 等）、需要跨平台/交叉编译二进制缓存、或需要私有包/制品库时，优先评估 vcpkg manifest 模式或 Conan 2，并统一管理常规第三方依赖。

## 当前接入

- 顶层 `CMakeLists.txt`：引入 `cmake/Dependencies.cmake`，加入 `neobase`、`neortc`（可用 `NEODESK_BUILD_NEORTC=OFF` 关闭，避免未准备好时触发 WebRTC 拉取构建）和 `tests`。
- **spdlog**：pin `79524ddd08a4ec981b7fea76afd08ee05f83755d`（tag `v1.17.0`）；关闭示例/测试/benchmark/共享库构建，使用编译静态库 + 内置 fmt（`spdlog::spdlog`）。
- 冒烟测试：`tests/smoke/spdlog_smoke.cpp`（CTest 名 `spdlog_smoke`）。
- **GoogleTest**（测试框架，见 ADR-0010）：pin `063de7e9578f82b369302001269680b4b1553359`（tag `v1.18.0`），声明在 `cmake/GoogleTestDependency.cmake`，由 `cmake/Dependencies.cmake` 引入，独立测试构建时也可直接 include。
- **Slint 1.19.1**（C++ UI）：使用官方预编译 C++ 二进制包（`cmake/SlintDependency.cmake`，按平台固定 URL + SHA256；macOS arm64 / Linux x86_64 / Linux arm64；Windows 走 `-DNEODESK_SLINT_DIR=`），避免本机构建 Rust 运行时；解压后缓存复用。
- **nlohmann/json v3.12.0**：使用官方 release 的 `include.zip`（309 KB，SHA256 固定），创建 `nlohmann_json::nlohmann_json` 接口目标（不克隆大仓库）。
- **CLI11 v2.7.2**：使用官方 release 的 `CLI11-2.7.2-Source.tar.gz`（314 KB，SHA256 固定），创建 `CLI11::CLI11` 接口目标。
- **缓存复用**：`cmake/DependencyUtils.cmake` 的 `neodesk_try_use_cached_git_source` 在 `third_party/fetch/` 源码已处于 pin commit 时设置 `FETCHCONTENT_SOURCE_DIR_*` 跳过下载；Slint 解压目录存在时直接复用。Git 依赖使用浅克隆 tag（`GIT_SHALLOW TRUE`）。

## 影响

- 新人构建需要 CMake 3.20+ 与网络（首次拉取依赖）；无需安装 Conan/vcpkg。
- 构建目录建议独立于源码；注意本机 PATH 中 depot_tools 的 ninja 包装器可能干扰 CMake 的 Ninja 探测，可显式指定 ninja。
- `third_party/` 下同时会有 `webrtc/`（WebRTC 源码与产物）与 `fetch/`（FetchContent 源码缓存），均为第三方产物，不入库。

## 待办 / 未决

- 是否引入 CPM.cmake 作为 FetchContent 的薄封装（当前未引入）。
- 后续重型依赖出现时，对 vcpkg / Conan 2 的正式选型。
- spdlog 与 NeoRtc/Neodesk `Logger` 接口的封装对接（日志接口设计待讨论）。
