# NeoRtc WebRTC patches

`bootstrap_webrtc.py` 会在同步到 `neortc/webrtc.version` 固定的上游 commit 后、编译之前，
按文件名排序依次应用本目录下的 `*.patch`（通过 `git apply`）。

规则：

- 文件名用 `NNNN-short-description.patch`，例如 `0001-screen-content-dirty-region.patch`。
- 每个补丁必须对应一个可测量的 NeoRtc 需求，且公开扩展点（`VideoEncoderFactory`、
  `FieldTrials`、RTP 参数、GN 参数等）无法满足。
- 补丁尽量小，不默认改变协议行为，不破坏与标准浏览器（Chrome）的互操作性。
- 补丁生成方式：在 `third_party/webrtc/src` 中固定 commit 后修改、`git diff > <repo>/src/neortc/patches/NNNN-xxx.patch`。
- 每次升级 `webrtc.version` 时重新 rebase 并跑完整测试。

当前补丁（均为 Windows 构建工具链兼容性，不改变 WebRTC 运行时行为）：

- `0001-win-sdk-version-env.patch`：允许通过 `NEORT_WINDOWS_SDK_VERSION` 选择已安装的 Windows SDK（`bootstrap_webrtc.py` 自动探测最高已安装版本），避免开发机 SDK 版本与固定 WebRTC 期望不一致。
- `0002-win-ntddi-version.patch`：`NTDDI_VERSION` 使用 `NTDDI_WIN10_NI` 作为基线，兼容 Windows SDK 10.0.22621 及更新版本（10.0.22621 只定义到 `NTDDI_WIN10_NI`；26100/28000 也仍定义该宏）。
- `0003-win-dynamic-crt.patch`：Windows 桌面目标使用动态 CRT（`/MD`），与 NeoDesk App 和 Slint 预编译运行库的 MSVCP140/VCRUNTIME140 保持一致，避免同一进程链接两套 CRT。
