# ADR-0011：视频呈现采用各平台原生 GPU 渲染，不引入 SDL3

- 日期：2026-12-19
- 状态：已接受

## 背景

Slint 负责 Neodesk 的桌面 UI；视频不由 Slint 负责渲染。评估过 SDL3（CrossDesk 旧 `main` 分支用 ImGui+SDL3，新 `dev` 分支改用 Slint + 原生渲染器），确定最终需要各平台原生 GPU 路径与 Slint 窗口合成，而不是再叠一层窗口/渲染框架。

## 决策

- **Slint 只渲染 UI**；视频由 `platform/` 层的原生 GPU 视频表面渲染，并与 Slint 窗口合成。
- **不引入 SDL3**。SDL3 只在视频渲染的替代评估中出现；不进入当前依赖集。
- NeoRtc 解码输出保留平台原生帧（macOS `CVPixelBuffer`/IOSurface、Windows NV12 `ID3D11Texture2D`、Linux DMA-BUF/VAAPI），平台层做零拷贝 GPU 导入。
- 各平台原生 GPU 后端（目标形态）：
  - **macOS**：Metal（`CAMetalLayer` + Slint 窗口原生视图；`CVPixelBuffer` → `CVMetalTextureCache` → Metal 纹理；MSL NV12 shader）。
  - **Windows**：D3D11 硬件解码/视频处理（NV12 → RGB/缩放）；与 Slint OpenGL 通过 `WGL_NV_DX_interop2` 共享纹理做 underlay（CrossDesk 同路线），必要时再评估独立 D3D11 swapchain/子窗口。
  - **Linux**：OpenGL/EGL（winit/Slint 渲染 notifier underlay）+ DMA-BUF 导入为优先落地路径；Vulkan 作为后续原生路径评估。
- **CPU 回退路径**：原生 GPU 路径不可用时，用 CPU `VideoFrame` 上传（Slint 像素缓冲或纹理上传）保证功能可用，适合早期联调与异常兜底。
- **Slint 集成**：Windows/Linux 通过 `set_rendering_notifier`（OpenGL 后端）在 `BeforeRendering` 中绘制 underlay；macOS 通过窗口原生视图挂载 layer；需要评估/维护外部帧重绘节奏相关补丁（CrossDesk 的 `request_redraw_now` 思路），并固定 Slint 版本。
- **帧生命周期**：解码回调线程 → 最新帧槽（有界、丢旧帧）→ 渲染线程；平台渲染器持有的原生帧引用直到上屏，避免阻塞解码。

## 影响

- 视频需要在视频矩形、DPI 缩放、圆角裁剪、z-order、输入坐标映射上与 Slint 布局对齐。
- 需要三平台原生 GPU 代码（Metal、D3D11/GL interop、OpenGL/EGL 等），归入 `platform/`；依赖系统框架，不增加第三方渲染库。
- 可能需要维护少量 Slint 补丁或推动上游；升级 Slint 时需回归视频重绘/首帧/输入行为。
- CrossDesk（LGPLv3）仅作架构参考，不复制代码。

## 待办 / 未决

- macOS Metal 视频表面 POC（与 Slint 窗口视图、NeoRtc 原生帧对接、零拷贝与延迟验证）。
- Windows D3D11↔OpenGL interop 与 Linux EGL/DMA-BUF 导入可行性验证。
- Slint 版本固定与补丁策略（尽量用公开 API；确需补丁则维护最小补丁集）。
- 叠层方案：远端光标、标注、控制指示放在 GPU 视频 pass 还是 Slint 覆盖层。
