# NeoRtc

NeoRtc 是 NeoDesk 的第一方 C++20 RTC SDK：在固定版本的上游 WebRTC 之上，
提供面向远程桌面/实时协作场景的稳定 C++ API、线程模型与扩展点。

## 构建

NeoRtc 构建会自动准备 WebRTC（无需预先安装 WebRTC，也不使用本机其他 WebRTC 源码）：

```bash
cmake -S src/neortc -B build/neortc
cmake --build build/neortc
```

首次构建会执行 `src/neortc/tools/bootstrap_webrtc.py`：

1. 在缓存目录（默认 `third_party/webrtc/`，可用 `NEORT_C_WEBRTC_DIR` 或
   `-DNEORT_C_WEBRTC_DIR=...` 覆盖）克隆私有 depot_tools；
2. 按 `src/neortc/webrtc.version` 固定的上游 commit 拉取 WebRTC 源码（`gclient sync --no-history`）；
3. 应用 `src/neortc/patches/*.patch`（按文件名顺序）；
4. 用 `gn` + `ninja` 构建 `webrtc` 完整静态库，导出产物到
   `<cache>/artifacts/<platform>/libwebrtc.a`，并写入
   `<cache>/.neortc/webrtc.stamp` 供 CMake 缓存判断。

依赖：`git`、`python3`、网络访问 `webrtc.googlesource.com` /
`chromium.googlesource.com`；macOS 需要 Xcode Command Line Tools。首次下载和编译
WebRTC 耗时较长，之后命中缓存直接跳过。修改 `webrtc.version` 或 `patches/` 会自动触发重新准备。

## 源码管理策略

- 不把 WebRTC 整份源码复制进本仓库；上游源码按 `webrtc.version` 固定，补丁在 `patches/` 中维护。
- 当前 pin：`fde5e09f6f84aa74cf6c1af473e86a576600a532`（`refs/branch-heads/8226`，2026-12-15）。
- 补丁策略见 `patches/README.md`；v0 从零补丁起步，优先使用公开扩展点。
- 授权：WebRTC 为 BSD-3-Clause；第三方组件许可随源码分发，注意 H.264/OpenH264 与相关专利问题。
