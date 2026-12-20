# ADR-0007：WebRTC 源码管理 —— 上游固定基线 + 最小补丁集 + 自动拉取构建

- 日期：2026-12-19
- 状态：已接受

## 背景

NeoRtc 构建在 WebRTC 之上。整份复制 WebRTC 源码进仓库自维护成本极高（checkout 约 21 GiB、依赖繁多、上游更新频繁）；直接依赖现成构建或本机源码则不可复现、不可控。需要一种既有控制力、又不背全套维护包袱的方式。

## 决策

采用“**上游固定基线 + 最小补丁集 + 自有自动构建**”：

- **不复制整份 WebRTC 源码进仓库**；也不使用开发者本机已有的 WebRTC checkout。
- 上游版本固定在 `src/neortc/webrtc.version`（当前：`fde5e09f6f84aa74cf6c1af473e86a576600a532`，`refs/branch-heads/8226`，2026-12-15；更新时间 2026-12-19）。
- **一键拉取与构建是 neortc 编译的一部分**：`src/neortc/tools/bootstrap_webrtc.py` 由
  `src/neortc/cmake/WebRTC.cmake` 的构建步骤自动触发，负责：
  1. 在缓存目录下（默认 `third_party/webrtc/`，已加入 `.gitignore`，可用 `NEORT_C_WEBRTC_DIR` 覆盖）克隆私有 depot_tools；
  2. 按 pinned commit 执行 `gclient sync --no-history`；
  3. 重置源码树并按文件名顺序应用 `src/neortc/patches/*.patch`；
  4. 使用 `gn` + `ninja` 构建完整静态库 `webrtc`，导出到
     `<cache>/artifacts/<platform>/libwebrtc.a`，写 stamp 供 CMake 命中缓存。
- **补丁策略**（见 `src/neortc/patches/README.md`）：公开扩展点（`VideoEncoderFactory`、
  `FieldTrials`、RTP 参数、GN 参数等）优先；补丁必须对应可测量的需求、尽量小、不破坏与浏览器的互操作性；v0 从零补丁起步。
- 升级 WebRTC 即更新 `webrtc.version`，自动触发重新同步、打补丁、编译与回归测试。
- 支持多平台缓存目录布局（`mac-arm64` 等）；当前验证平台为 macOS arm64。

## 影响

- 首次构建需网络下载 WebRTC 源码与依赖并编译，耗时较长；之后命中缓存。
- 仓库需保留 `src/neortc/patches/` 与补丁 rebase 流程；补丁规模失控时再评估升级为独立 fork 仓库。
- 依赖环境：`git`、`python3`、Xcode Command Line Tools（macOS）；构建脚本当前以 POSIX 平台为先，Windows 适配列为待办。

## 待办 / 未决

- 补丁 rebase 与 WebRTC 升级节奏的 CI 流程。
- Windows / Linux 构建脚本与平台 GN 参数适配。
- CI 预编译产物分发（缓存/制品库）以降低开发者首次构建成本。
- 针对 macOS VideoToolbox 硬件 H.264 可用性与编解码配置的验证。
