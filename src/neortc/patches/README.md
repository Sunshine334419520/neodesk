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

当前补丁数：0（v0 零补丁起步）。
