#include "platform/windows/win_util.h"

#include <d3d11.h>
#include <d3dcompiler.h>
#include <dxgi1_2.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <iterator>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "platform/video_surface.h"

namespace neodesk::platform {
namespace {

using Microsoft::WRL::ComPtr;

constexpr wchar_t kVideoWindowClass[] = L"NeoDeskVideoSurfaceHost";

const char kShaderSource[] = R"HLSL(
cbuffer FrameParams : register(b0)
{
    float4 dest_rect;
    float4 color;
    float4 color2;
    float4 pad;
};

Texture2D<float4> texY : register(t0);
Texture2D<float4> texU : register(t1);
Texture2D<float4> texV : register(t2);
SamplerState samp : register(s0);

struct VSOut
{
    float4 pos : SV_POSITION;
    float2 uv : TEXCOORD0;
};

VSOut VSMain(uint vid : SV_VertexID)
{
    float px = (vid == 1 || vid == 3 || vid == 4) ? 1.0 : 0.0;
    float py = (vid == 2 || vid == 4 || vid == 5) ? 1.0 : 0.0;
    VSOut vs_out;
    vs_out.pos = float4(lerp(dest_rect.x, dest_rect.z, px),
                        lerp(dest_rect.y, dest_rect.w, py), 0.0, 1.0);
    vs_out.uv = float2(px, py);
    return vs_out;
}

float4 PSMain(VSOut input) : SV_Target
{
    float2 uv = input.uv * pad.xy;
    if (color2.z > 0.5 && color2.z < 1.5)
    {
        float3 rgb = texY.Sample(samp, uv).rgb;
        return float4(rgb, 1.0);
    }
    float y = (texY.Sample(samp, uv).r * 255.0 - color.z) / color.w;
    y = clamp(y, 0.0, 1.0);
    float cb;
    float cr;
    if (color2.z > 1.5)
    {
        float2 chroma = texU.Sample(samp, uv).rg;
        cb = (chroma.x * 255.0 - color2.x) / color2.y;
        cr = (chroma.y * 255.0 - color2.x) / color2.y;
    }
    else
    {
        cb = (texU.Sample(samp, uv).r * 255.0 - color2.x) / color2.y;
        cr = (texV.Sample(samp, uv).r * 255.0 - color2.x) / color2.y;
    }
    float kr = color.x;
    float kb = color.y;
    float kg = 1.0 - kr - kb;
    float r = y + 2.0 * (1.0 - kr) * cr;
    float b = y + 2.0 * (1.0 - kb) * cb;
    float g = y - (2.0 * kb * (1.0 - kb) / kg) * cb
                - (2.0 * kr * (1.0 - kr) / kg) * cr;
    return float4(clamp(float3(r, g, b), 0.0, 1.0), 1.0);
}
)HLSL";

struct alignas(16) FrameConstants {
  float dest_rect[4] = {0, 0, 0, 0};
  float color[4] = {0.299f, 0.114f, 16.0f, 219.0f};
  float color2[4] = {128.0f, 224.0f, 0.0f, 0.0f};
  float pad[4] = {1.0f, 1.0f, 0, 0};
};
static_assert(sizeof(FrameConstants) == 64, "FrameConstants layout");

struct FrameMeta {
  std::uint64_t timestamp_us = 0;
  std::int64_t capture_timestamp_us = 0;
  std::int64_t receive_timestamp_us = 0;
  std::int64_t decode_start_us = 0;
  std::int64_t decode_finish_us = 0;
};

struct CpuFrameBuffer {
  int width = 0;
  int height = 0;
  std::vector<std::uint8_t> y;
  std::vector<std::uint8_t> u;
  std::vector<std::uint8_t> v;
};

struct PendingFrame {
  bool has_frame = false;
  bool is_texture = false;
  int width = 0;
  int height = 0;
  int subresource = 0;
  std::shared_ptr<CpuFrameBuffer> cpu;
  ComPtr<ID3D11Texture2D> texture;
  FrameMeta meta;
};

LRESULT CALLBACK VideoWindowProc(HWND hwnd, UINT message, WPARAM wparam,
                                 LPARAM lparam) {
  switch (message) {
    case WM_ERASEBKGND:
      return 1;
    case WM_PAINT: {
      PAINTSTRUCT paint{};
      BeginPaint(hwnd, &paint);
      EndPaint(hwnd, &paint);
      return 0;
    }
    case WM_NCHITTEST:
      return HTTRANSPARENT;
    default:
      return DefWindowProcW(hwnd, message, wparam, lparam);
  }
}

bool RegisterVideoWindowClass() {
  static std::once_flag once;
  static bool registered = false;
  std::call_once(once, []() {
    WNDCLASSEXW cls{};
    cls.cbSize = sizeof(cls);
    cls.style = 0;
    cls.lpfnWndProc = VideoWindowProc;
    cls.hInstance = GetModuleHandleW(nullptr);
    cls.hCursor = nullptr;
    cls.hbrBackground = nullptr;
    cls.lpszClassName = kVideoWindowClass;
    if (RegisterClassExW(&cls) != 0 || GetLastError() == ERROR_CLASS_ALREADY_EXISTS) {
      registered = true;
    }
  });
  return registered;
}

bool SameSize(int w, int h, UINT tw, UINT th) {
  return w > 0 && h > 0 && static_cast<UINT>(w) == tw &&
         static_cast<UINT>(h) == th;
}

class D3D11VideoSurface final : public VideoSurface {
 public:
  D3D11VideoSurface() {
    render_thread_ = std::thread([this]() { RenderThreadMain(); });
  }

  ~D3D11VideoSurface() override {
    Detach();
    stop_requested_.store(true);
    Wake();
    if (render_thread_.joinable()) {
      render_thread_.join();
    }
  }

  bool Attach(void* native_window_view) override {
    HWND hwnd = reinterpret_cast<HWND>(native_window_view);
    if (!hwnd) {
      return false;
    }
    std::unique_lock<std::mutex> lock(control_mutex_);
    if (requested_hwnd_ == hwnd && completed_gen_ == request_gen_ &&
        last_attach_ok_) {
      return true;
    }
    requested_hwnd_ = hwnd;
    ++request_gen_;
    const std::uint64_t gen = request_gen_;
    lock.unlock();
    Wake();
    lock.lock();
    control_cv_.wait_for(lock, std::chrono::seconds(5), [this, gen]() {
      return completed_gen_ >= gen || thread_exited_;
    });
    return completed_gen_ >= gen && last_attach_ok_;
  }

  void Detach() override {
    std::unique_lock<std::mutex> lock(control_mutex_);
    if (requested_hwnd_ == nullptr && completed_gen_ == request_gen_) {
      return;
    }
    requested_hwnd_ = nullptr;
    ++request_gen_;
    const std::uint64_t gen = request_gen_;
    lock.unlock();
    Wake();
    lock.lock();
    control_cv_.wait_for(lock, std::chrono::seconds(5), [this, gen]() {
      return completed_gen_ >= gen || thread_exited_;
    });
  }

  bool IsAttached() const override { return attached_.load(); }

  void SubmitFrame(const NativeVideoFrame& frame) override {
    if (frame.width <= 0 || frame.height <= 0) {
      dropped_.fetch_add(1, std::memory_order_relaxed);
      return;
    }
    if (frame.kind == NativeFrameKind::CpuI420) {
      const int width = frame.width;
      const int height = frame.height;
      const int chroma_w = (width + 1) / 2;
      const int chroma_h = (height + 1) / 2;
      if (!frame.y || !frame.u || !frame.v || frame.stride_y < width ||
          frame.stride_u < chroma_w || frame.stride_v < chroma_w) {
        dropped_.fetch_add(1, std::memory_order_relaxed);
        return;
      }
      std::shared_ptr<CpuFrameBuffer> buffer;
      {
        std::lock_guard<std::mutex> lock(frame_mutex_);
        if (!cpu_pool_.empty()) {
          buffer = std::move(cpu_pool_.back());
          cpu_pool_.pop_back();
        }
      }
      if (!buffer) {
        buffer = std::make_shared<CpuFrameBuffer>();
      }
      buffer->width = width;
      buffer->height = height;
      buffer->y.resize(static_cast<size_t>(width) * height);
      buffer->u.resize(static_cast<size_t>(chroma_w) * chroma_h);
      buffer->v.resize(static_cast<size_t>(chroma_w) * chroma_h);
      for (int row = 0; row < height; ++row) {
        std::memcpy(buffer->y.data() + static_cast<size_t>(row) * width,
                    frame.y + static_cast<size_t>(row) * frame.stride_y,
                    static_cast<size_t>(width));
      }
      for (int row = 0; row < chroma_h; ++row) {
        std::memcpy(buffer->u.data() + static_cast<size_t>(row) * chroma_w,
                    frame.u + static_cast<size_t>(row) * frame.stride_u,
                    static_cast<size_t>(chroma_w));
        std::memcpy(buffer->v.data() + static_cast<size_t>(row) * chroma_w,
                    frame.v + static_cast<size_t>(row) * frame.stride_v,
                    static_cast<size_t>(chroma_w));
      }
      {
        std::lock_guard<std::mutex> lock(frame_mutex_);
        if (pending_.has_frame) {
          dropped_.fetch_add(1, std::memory_order_relaxed);
          if (pending_.cpu && cpu_pool_.size() < 2) {
            cpu_pool_.push_back(std::move(pending_.cpu));
          }
          pending_.texture.Reset();
        }
        pending_.has_frame = true;
        pending_.is_texture = false;
        pending_.width = width;
        pending_.height = height;
        pending_.cpu = std::move(buffer);
        pending_.meta = MakeMeta(frame);
      }
      submitted_.fetch_add(1, std::memory_order_relaxed);
      width_.store(width, std::memory_order_relaxed);
      height_.store(height, std::memory_order_relaxed);
      Wake();
      return;
    }
    if (frame.kind == NativeFrameKind::D3D11Texture && frame.handle) {
      auto* raw =
          static_cast<ID3D11Texture2D*>(const_cast<void*>(frame.handle));
      raw->AddRef();
      ComPtr<ID3D11Texture2D> texture;
      texture.Attach(raw);
      {
        std::lock_guard<std::mutex> lock(frame_mutex_);
        if (pending_.has_frame) {
          dropped_.fetch_add(1, std::memory_order_relaxed);
          if (pending_.cpu && cpu_pool_.size() < 2) {
            cpu_pool_.push_back(std::move(pending_.cpu));
          }
        }
        pending_.has_frame = true;
        pending_.is_texture = true;
        pending_.width = frame.width;
        pending_.height = frame.height;
        pending_.subresource = frame.subresource;
        pending_.cpu.reset();
        pending_.texture = std::move(texture);
        pending_.meta = MakeMeta(frame);
      }
      submitted_.fetch_add(1, std::memory_order_relaxed);
      width_.store(frame.width, std::memory_order_relaxed);
      height_.store(frame.height, std::memory_order_relaxed);
      Wake();
      return;
    }
    dropped_.fetch_add(1, std::memory_order_relaxed);
  }

  void SetConfig(const VideoSurfaceConfig& config) override {
    {
      std::lock_guard<std::mutex> lock(config_mutex_);
      config_ = config;
    }
    Wake();
  }

  VideoSurfaceConfig Config() const override {
    std::lock_guard<std::mutex> lock(config_mutex_);
    return config_;
  }

  void SetPresentationCallback(PresentationCallback callback) override {
    std::lock_guard<std::mutex> lock(presentation_mutex_);
    presentation_callback_ = std::move(callback);
  }

  std::string NativeDeviceType() const override {
    return native_device_.load(std::memory_order_acquire) != nullptr
               ? std::string("d3d11")
               : std::string();
  }

  void* NativeDeviceHandle() const override {
    return static_cast<void*>(native_device_.load(std::memory_order_acquire));
  }

  VideoSurfaceStats Stats() const override {
    VideoSurfaceStats stats;
    stats.submitted_frames = submitted_.load(std::memory_order_relaxed);
    stats.rendered_frames = rendered_.load(std::memory_order_relaxed);
    stats.dropped_frames = dropped_.load(std::memory_order_relaxed);
    stats.skipped_invisible_frames =
        skipped_invisible_.load(std::memory_order_relaxed);
    stats.drawable_timeout_frames =
        drawable_timeouts_.load(std::memory_order_relaxed);
    stats.width = width_.load(std::memory_order_relaxed);
    stats.height = height_.load(std::memory_order_relaxed);
    return stats;
  }

 private:
  static FrameMeta MakeMeta(const NativeVideoFrame& frame) {
    FrameMeta meta;
    meta.timestamp_us = frame.timestamp_us;
    meta.capture_timestamp_us = frame.capture_timestamp_us;
    meta.receive_timestamp_us = frame.receive_timestamp_us;
    meta.decode_start_us = frame.decode_start_us;
    meta.decode_finish_us = frame.decode_finish_us;
    return meta;
  }

  void Wake() {
    {
      std::lock_guard<std::mutex> lock(notify_mutex_);
      notified_ = true;
    }
    notify_cv_.notify_all();
  }

  bool HasPendingFrame() {
    std::lock_guard<std::mutex> lock(frame_mutex_);
    return pending_.has_frame;
  }

  PendingFrame TakePendingFrame() {
    std::lock_guard<std::mutex> lock(frame_mutex_);
    if (!pending_.has_frame) {
      return {};
    }
    PendingFrame frame = std::move(pending_);
    pending_ = PendingFrame{};
    return frame;
  }

  void RecycleFrame(PendingFrame& frame) {
    if (frame.cpu) {
      std::lock_guard<std::mutex> lock(frame_mutex_);
      if (cpu_pool_.size() < 2) {
        cpu_pool_.push_back(std::move(frame.cpu));
      }
    }
    frame.cpu.reset();
    frame.texture.Reset();
  }

  // ---- Render thread state and helpers ----

  bool EnsureDevice() {
    if (device_ && context_) {
      return true;
    }
    const D3D_FEATURE_LEVEL levels[] = {D3D_FEATURE_LEVEL_11_1,
                                        D3D_FEATURE_LEVEL_11_0};
    HRESULT hr = E_FAIL;
    for (D3D_DRIVER_TYPE driver : {D3D_DRIVER_TYPE_HARDWARE,
                                   D3D_DRIVER_TYPE_WARP}) {
      hr = D3D11CreateDevice(nullptr, driver, nullptr,
                             D3D11_CREATE_DEVICE_BGRA_SUPPORT, levels,
                             static_cast<UINT>(std::size(levels)),
                             D3D11_SDK_VERSION, device_.GetAddressOf(),
                             nullptr, context_.GetAddressOf());
      if (SUCCEEDED(hr)) {
        break;
      }
    }
    if (FAILED(hr) || !device_ || !context_) {
      std::fprintf(stderr, "video surface: D3D11CreateDevice failed: %s\n",
                   win::FormatHresult(hr).c_str());
      return false;
    }
    if (!CreatePipeline()) {
      ReleaseDeviceResources();
      return false;
    }
    native_device_.store(device_.Get(), std::memory_order_release);
    return true;
  }

  bool CompileShader(const char* entry, const char* target,
                     ID3DBlob** blob) {
    ComPtr<ID3DBlob> errors;
    const HRESULT hr = D3DCompile(
        kShaderSource, sizeof(kShaderSource) - 1, "neodesk_video", nullptr,
        nullptr, entry, target, 0, 0, blob, errors.GetAddressOf());
    if (FAILED(hr)) {
      std::fprintf(stderr, "video surface: shader compile failed: %s\n",
                   errors ? static_cast<const char*>(errors->GetBufferPointer())
                          : win::FormatHresult(hr).c_str());
      return false;
    }
    return true;
  }

  bool CreatePipeline() {
    ComPtr<ID3DBlob> vs_blob;
    ComPtr<ID3DBlob> ps_blob;
    if (!CompileShader("VSMain", "vs_5_0", vs_blob.GetAddressOf()) ||
        !CompileShader("PSMain", "ps_5_0", ps_blob.GetAddressOf())) {
      return false;
    }
    HRESULT hr = device_->CreateVertexShader(
        vs_blob->GetBufferPointer(), vs_blob->GetBufferSize(), nullptr,
        vs_.GetAddressOf());
    if (SUCCEEDED(hr)) {
      hr = device_->CreatePixelShader(
          ps_blob->GetBufferPointer(), ps_blob->GetBufferSize(), nullptr,
          ps_.GetAddressOf());
    }
    if (FAILED(hr)) {
      std::fprintf(stderr, "video surface: shader creation failed: %s\n",
                   win::FormatHresult(hr).c_str());
      return false;
    }
    D3D11_BUFFER_DESC cb_desc{};
    cb_desc.ByteWidth = sizeof(FrameConstants);
    cb_desc.Usage = D3D11_USAGE_DYNAMIC;
    cb_desc.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    cb_desc.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
    hr = device_->CreateBuffer(&cb_desc, nullptr, constant_buffer_.GetAddressOf());
    if (FAILED(hr)) {
      return false;
    }
    D3D11_SAMPLER_DESC sampler_desc{};
    sampler_desc.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
    sampler_desc.AddressU = D3D11_TEXTURE_ADDRESS_CLAMP;
    sampler_desc.AddressV = D3D11_TEXTURE_ADDRESS_CLAMP;
    sampler_desc.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
    sampler_desc.ComparisonFunc = D3D11_COMPARISON_NEVER;
    sampler_desc.MinLOD = 0.0f;
    sampler_desc.MaxLOD = D3D11_FLOAT32_MAX;
    hr = device_->CreateSamplerState(&sampler_desc, sampler_.GetAddressOf());
    if (FAILED(hr)) {
      return false;
    }
    D3D11_RASTERIZER_DESC raster_desc{};
    raster_desc.FillMode = D3D11_FILL_SOLID;
    raster_desc.CullMode = D3D11_CULL_NONE;
    raster_desc.FrontCounterClockwise = FALSE;
    raster_desc.DepthClipEnable = TRUE;
    raster_desc.ScissorEnable = TRUE;
    hr = device_->CreateRasterizerState(&raster_desc,
                                        rasterizer_.GetAddressOf());
    return SUCCEEDED(hr);
  }

  void ReleaseSwapchain() {
    render_target_.Reset();
    swapchain_.Reset();
    backbuffer_w_ = 0;
    backbuffer_h_ = 0;
  }

  void ReleaseDeviceResources() {
    native_device_.store(nullptr, std::memory_order_release);
    ReleaseSwapchain();
    y_tex_.Reset();
    u_tex_.Reset();
    v_tex_.Reset();
    y_srv_.Reset();
    u_srv_.Reset();
    v_srv_.Reset();
    planar_w_ = 0;
    planar_h_ = 0;
    rasterizer_.Reset();
    sampler_.Reset();
    constant_buffer_.Reset();
    ps_.Reset();
    vs_.Reset();
    if (context_) {
      context_->ClearState();
      context_->Flush();
    }
    context_.Reset();
    device_.Reset();
  }

  bool CreateSwapchain() {
    if (!device_ || !video_hwnd_) {
      return false;
    }
    int width = 1;
    int height = 1;
    if (slint_hwnd_) {
      RECT client{};
      if (GetClientRect(slint_hwnd_, &client)) {
        width = std::max(1, static_cast<int>(client.right - client.left));
        height = std::max(1, static_cast<int>(client.bottom - client.top));
      }
    }
    ComPtr<IDXGIDevice> dxgi_device;
    ComPtr<IDXGIAdapter> adapter;
    ComPtr<IDXGIFactory2> factory;
    HRESULT hr = device_.As(&dxgi_device);
    if (SUCCEEDED(hr)) {
      hr = dxgi_device->GetAdapter(adapter.GetAddressOf());
    }
    if (SUCCEEDED(hr)) {
      hr = adapter->GetParent(IID_PPV_ARGS(factory.GetAddressOf()));
    }
    if (FAILED(hr) || !factory) {
      std::fprintf(stderr, "video surface: DXGI factory unavailable: %s\n",
                   win::FormatHresult(hr).c_str());
      return false;
    }
    DXGI_SWAP_CHAIN_DESC1 desc{};
    desc.Width = static_cast<UINT>(width);
    desc.Height = static_cast<UINT>(height);
    desc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    desc.SampleDesc.Count = 1;
    desc.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    desc.BufferCount = 2;
    desc.Scaling = DXGI_SCALING_STRETCH;
    desc.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
    desc.AlphaMode = DXGI_ALPHA_MODE_IGNORE;
    hr = factory->CreateSwapChainForHwnd(device_.Get(), video_hwnd_, &desc,
                                         nullptr, nullptr,
                                         swapchain_.GetAddressOf());
    if (FAILED(hr)) {
      desc.SwapEffect = DXGI_SWAP_EFFECT_FLIP_SEQUENTIAL;
      hr = factory->CreateSwapChainForHwnd(device_.Get(), video_hwnd_, &desc,
                                           nullptr, nullptr,
                                           swapchain_.GetAddressOf());
    }
    if (FAILED(hr) || !swapchain_) {
      std::fprintf(stderr,
                   "video surface: CreateSwapChainForHwnd failed: %s\n",
                   win::FormatHresult(hr).c_str());
      return false;
    }
    (void)factory->MakeWindowAssociation(video_hwnd_,
                                         DXGI_MWA_NO_ALT_ENTER);
    backbuffer_w_ = static_cast<UINT>(width);
    backbuffer_h_ = static_cast<UINT>(height);
    return EnsureRenderTarget();
  }

  bool EnsureRenderTarget() {
    if (!swapchain_ || !device_) {
      return false;
    }
    if (render_target_) {
      return true;
    }
    ComPtr<ID3D11Texture2D> backbuffer;
    HRESULT hr = swapchain_->GetBuffer(0, IID_PPV_ARGS(backbuffer.GetAddressOf()));
    if (FAILED(hr) || !backbuffer) {
      return false;
    }
    hr = device_->CreateRenderTargetView(backbuffer.Get(), nullptr,
                                         render_target_.GetAddressOf());
    return SUCCEEDED(hr) && render_target_;
  }

  bool ResizeSwapchain(int width, int height) {
    if (!swapchain_ || !context_) {
      return false;
    }
    if (SameSize(width, height, backbuffer_w_, backbuffer_h_)) {
      return EnsureRenderTarget();
    }
    render_target_.Reset();
    context_->OMSetRenderTargets(0, nullptr, nullptr);
    const HRESULT hr = swapchain_->ResizeBuffers(
        0, static_cast<UINT>(width), static_cast<UINT>(height),
        DXGI_FORMAT_B8G8R8A8_UNORM, 0);
    if (FAILED(hr)) {
      std::fprintf(stderr, "video surface: ResizeBuffers failed: %s\n",
                   win::FormatHresult(hr).c_str());
      return false;
    }
    backbuffer_w_ = static_cast<UINT>(width);
    backbuffer_h_ = static_cast<UINT>(height);
    return EnsureRenderTarget();
  }

  bool EnsurePlanarTextures(int width, int height) {
    if (y_tex_ && planar_w_ == width && planar_h_ == height) {
      return true;
    }
    const int chroma_w = (width + 1) / 2;
    const int chroma_h = (height + 1) / 2;
    const auto create_plane = [this](UINT w, UINT h,
                                     ComPtr<ID3D11Texture2D>& texture,
                                     ComPtr<ID3D11ShaderResourceView>& srv) {
      D3D11_TEXTURE2D_DESC desc{};
      desc.Width = w;
      desc.Height = h;
      desc.MipLevels = 1;
      desc.ArraySize = 1;
      desc.Format = DXGI_FORMAT_R8_UNORM;
      desc.SampleDesc.Count = 1;
      desc.Usage = D3D11_USAGE_DYNAMIC;
      desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
      desc.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
      if (FAILED(device_->CreateTexture2D(&desc, nullptr, texture.GetAddressOf()))) {
        return false;
      }
      return SUCCEEDED(device_->CreateShaderResourceView(
          texture.Get(), nullptr, srv.GetAddressOf()));
    };
    y_tex_.Reset();
    u_tex_.Reset();
    v_tex_.Reset();
    y_srv_.Reset();
    u_srv_.Reset();
    v_srv_.Reset();
    if (!create_plane(static_cast<UINT>(width), static_cast<UINT>(height),
                      y_tex_, y_srv_) ||
        !create_plane(static_cast<UINT>(chroma_w),
                      static_cast<UINT>(chroma_h), u_tex_, u_srv_) ||
        !create_plane(static_cast<UINT>(chroma_w),
                      static_cast<UINT>(chroma_h), v_tex_, v_srv_)) {
      ReleasePlanarTextures();
      return false;
    }
    planar_w_ = width;
    planar_h_ = height;
    return true;
  }

  void ReleasePlanarTextures() {
    y_tex_.Reset();
    u_tex_.Reset();
    v_tex_.Reset();
    y_srv_.Reset();
    u_srv_.Reset();
    v_srv_.Reset();
    planar_w_ = 0;
    planar_h_ = 0;
  }

  bool UploadPlane(ID3D11Texture2D* texture, const std::uint8_t* data,
                   int width, int height) {
    D3D11_MAPPED_SUBRESOURCE mapped{};
    HRESULT hr =
        context_->Map(texture, 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped);
    if (FAILED(hr) || !mapped.pData) {
      return false;
    }
    auto* dst = static_cast<std::uint8_t*>(mapped.pData);
    for (int row = 0; row < height; ++row) {
      std::memcpy(dst + static_cast<size_t>(row) * mapped.RowPitch,
                  data + static_cast<size_t>(row) * width,
                  static_cast<size_t>(width));
    }
    context_->Unmap(texture, 0);
    return true;
  }

  void PumpMessages() {
    MSG msg{};
    while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
      TranslateMessage(&msg);
      DispatchMessageW(&msg);
    }
  }

  void DestroyVideoWindow() {
    ReleaseSwapchain();
    if (video_hwnd_) {
      DestroyWindow(video_hwnd_);
      video_hwnd_ = nullptr;
    }
    video_visible_ = false;
    last_x_ = last_y_ = last_w_ = last_h_ = 0;
  }

  void ProcessAttachRequest() {
    HWND requested = nullptr;
    std::uint64_t gen = 0;
    {
      std::lock_guard<std::mutex> lock(control_mutex_);
      requested = requested_hwnd_;
      gen = request_gen_;
    }
    if (gen == processed_gen_) {
      return;
    }
    bool ok = false;
    if (requested && requested == slint_hwnd_ && attached_.load() &&
        video_hwnd_) {
      ok = true;
    } else {
      if (slint_hwnd_ != nullptr) {
        DestroyVideoWindow();
        slint_hwnd_ = nullptr;
        attached_.store(false);
      }
      if (requested != nullptr) {
        if (IsWindow(requested) && RegisterVideoWindowClass() &&
            EnsureDevice()) {
          const HINSTANCE instance = GetModuleHandleW(nullptr);
          HWND video_hwnd = CreateWindowExW(
              WS_EX_NOACTIVATE | WS_EX_TOOLWINDOW, kVideoWindowClass, L"", WS_POPUP,
              0, 0, 1, 1, nullptr, nullptr, instance, nullptr);
          if (video_hwnd) {
            video_hwnd_ = video_hwnd;
            slint_hwnd_ = requested;
            if (CreateSwapchain()) {
              ok = true;
              attached_.store(true);
            } else {
              DestroyVideoWindow();
              slint_hwnd_ = nullptr;
            }
          }
        }
      } else {
        ok = true;
      }
    }
    {
      std::lock_guard<std::mutex> lock(control_mutex_);
      processed_gen_ = gen;
      completed_gen_ = gen;
      last_attach_ok_ = ok;
    }
    control_cv_.notify_all();
  }

  bool SyncWindowBounds(bool force) {
    if (!slint_hwnd_ || !video_hwnd_) {
      return false;
    }
    const bool slint_visible = IsWindow(slint_hwnd_) &&
                               IsWindowVisible(slint_hwnd_) &&
                               !IsIconic(slint_hwnd_);
    if (!slint_visible) {
      if (video_visible_) {
        ShowWindow(video_hwnd_, SW_HIDE);
        video_visible_ = false;
      }
      return false;
    }
    RECT client{};
    if (!GetClientRect(slint_hwnd_, &client)) {
      return false;
    }
    POINT origin{0, 0};
    if (!ClientToScreen(slint_hwnd_, &origin)) {
      return false;
    }
    const int x = origin.x;
    const int y = origin.y;
    const int width = static_cast<int>(client.right - client.left);
    const int height = static_cast<int>(client.bottom - client.top);
    if (width <= 0 || height <= 0) {
      if (video_visible_) {
        ShowWindow(video_hwnd_, SW_HIDE);
        video_visible_ = false;
      }
      return false;
    }
    const std::uint64_t now_us = win::SteadyNowUs();
    const bool geometry_changed =
        !video_visible_ || x != last_x_ || y != last_y_ || width != last_w_ ||
        height != last_h_;
    const bool zorder_refresh = now_us - last_zorder_us_ > 250000;
    if (force || geometry_changed || zorder_refresh) {
      SetWindowPos(video_hwnd_, slint_hwnd_, x, y, width, height,
                   SWP_NOACTIVATE | SWP_SHOWWINDOW);
      if (!video_visible_) {
        ShowWindow(video_hwnd_, SW_SHOWNOACTIVATE);
      }
      video_visible_ = true;
      last_x_ = x;
      last_y_ = y;
      last_w_ = width;
      last_h_ = height;
      last_zorder_us_ = now_us;
    }
    if (!device_) {
      if (!EnsureDevice()) {
        return false;
      }
    }
    if (!swapchain_) {
      if (!CreateSwapchain()) {
        return false;
      }
    } else if (!ResizeSwapchain(width, height)) {
      return false;
    }
    return true;
  }

  void RenderFrame(PendingFrame& frame) {
    if (!device_ || !context_ || !swapchain_ || !render_target_) {
      dropped_.fetch_add(1, std::memory_order_relaxed);
      return;
    }
    const UINT fb_w = backbuffer_w_;
    const UINT fb_h = backbuffer_h_;
    if (fb_w == 0 || fb_h == 0) {
      dropped_.fetch_add(1, std::memory_order_relaxed);
      return;
    }
    int src_w = frame.width;
    int src_h = frame.height;
    ID3D11ShaderResourceView* srvs[3] = {nullptr, nullptr, nullptr};
    ComPtr<ID3D11ShaderResourceView> texture_srv0;
    ComPtr<ID3D11ShaderResourceView> texture_srv1;
    FrameConstants constants;
    if (frame.is_texture) {
      if (!frame.texture) {
        dropped_.fetch_add(1, std::memory_order_relaxed);
        return;
      }
      ComPtr<ID3D11Device> texture_device;
      frame.texture->GetDevice(texture_device.GetAddressOf());
      if (!texture_device || texture_device.Get() != device_.Get()) {
        dropped_.fetch_add(1, std::memory_order_relaxed);
        return;
      }
      D3D11_TEXTURE2D_DESC texture_desc{};
      frame.texture->GetDesc(&texture_desc);
      const int texture_w = static_cast<int>(texture_desc.Width);
      const int texture_h = static_cast<int>(texture_desc.Height);
      if (texture_w <= 0 || texture_h <= 0) {
        dropped_.fetch_add(1, std::memory_order_relaxed);
        return;
      }
      // frame.width/height describe the visible (cropped) region of the
      // texture, e.g. 320x180 inside a macroblock-padded 320x192 decoded
      // surface. Scale sampling UVs so padding rows/columns are skipped.
      src_w = frame.width > 0 ? std::min(frame.width, texture_w) : texture_w;
      src_h = frame.height > 0 ? std::min(frame.height, texture_h) : texture_h;
      constants.pad[0] = static_cast<float>(src_w) / texture_w;
      constants.pad[1] = static_cast<float>(src_h) / texture_h;
      const auto create_srv =
          [&](DXGI_FORMAT format,
              ComPtr<ID3D11ShaderResourceView>& out) -> bool {
        D3D11_SHADER_RESOURCE_VIEW_DESC srv_desc{};
        if (texture_desc.ArraySize > 1) {
          srv_desc.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2DARRAY;
          srv_desc.Texture2DArray.MostDetailedMip = 0;
          srv_desc.Texture2DArray.MipLevels = 1;
          const UINT mip_levels = std::max<UINT>(1, texture_desc.MipLevels);
          const UINT slice =
              static_cast<UINT>(std::max(0, frame.subresource)) / mip_levels;
          srv_desc.Texture2DArray.FirstArraySlice =
              std::min(slice, texture_desc.ArraySize - 1);
          srv_desc.Texture2DArray.ArraySize = 1;
        } else {
          srv_desc.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
          srv_desc.Texture2D.MipLevels = 1;
        }
        srv_desc.Format = format;
        return SUCCEEDED(device_->CreateShaderResourceView(
            frame.texture.Get(), &srv_desc, out.GetAddressOf()));
      };
      if (texture_desc.Format == DXGI_FORMAT_B8G8R8A8_UNORM ||
          texture_desc.Format == DXGI_FORMAT_R8G8B8A8_UNORM) {
        if (!create_srv(texture_desc.Format, texture_srv0)) {
          dropped_.fetch_add(1, std::memory_order_relaxed);
          return;
        }
        srvs[0] = texture_srv0.Get();
        constants.color2[2] = 1.0f;
      } else if (texture_desc.Format == DXGI_FORMAT_NV12) {
        if (!create_srv(DXGI_FORMAT_R8_UNORM, texture_srv0) ||
            !create_srv(DXGI_FORMAT_R8G8_UNORM, texture_srv1)) {
          dropped_.fetch_add(1, std::memory_order_relaxed);
          return;
        }
        srvs[0] = texture_srv0.Get();
        srvs[1] = texture_srv1.Get();
        constants.color2[2] = 2.0f;
      } else {
        dropped_.fetch_add(1, std::memory_order_relaxed);
        return;
      }
    } else {
      if (!frame.cpu || frame.cpu->width != frame.width ||
          frame.cpu->height != frame.height) {
        dropped_.fetch_add(1, std::memory_order_relaxed);
        return;
      }
      if (!EnsurePlanarTextures(frame.width, frame.height)) {
        dropped_.fetch_add(1, std::memory_order_relaxed);
        return;
      }
      const int chroma_w = (frame.width + 1) / 2;
      const int chroma_h = (frame.height + 1) / 2;
      if (!UploadPlane(y_tex_.Get(), frame.cpu->y.data(), frame.width,
                       frame.height) ||
          !UploadPlane(u_tex_.Get(), frame.cpu->u.data(), chroma_w, chroma_h) ||
          !UploadPlane(v_tex_.Get(), frame.cpu->v.data(), chroma_w, chroma_h)) {
        dropped_.fetch_add(1, std::memory_order_relaxed);
        return;
      }
      srvs[0] = y_srv_.Get();
      srvs[1] = u_srv_.Get();
      srvs[2] = v_srv_.Get();
      constants.color2[2] = 0.0f;
    }
    if (src_w <= 0 || src_h <= 0) {
      dropped_.fetch_add(1, std::memory_order_relaxed);
      return;
    }

    VideoSurfaceConfig config;
    {
      std::lock_guard<std::mutex> lock(config_mutex_);
      config = config_;
    }
    UINT dpi = 96;
    if (slint_hwnd_) {
      dpi = GetDpiForWindow(slint_hwnd_);
    }
    const float dpi_scale = (dpi > 0 ? static_cast<float>(dpi) : 96.0f) / 96.0f;
    const float content_x = config.left_inset_logical * dpi_scale;
    const float content_y = config.top_inset_logical * dpi_scale;
    const float content_w =
        static_cast<float>(fb_w) -
        (config.left_inset_logical + config.right_inset_logical) * dpi_scale;
    const float content_h =
        static_cast<float>(fb_h) -
        (config.top_inset_logical + config.bottom_inset_logical) * dpi_scale;
    if (content_w <= 1.0f || content_h <= 1.0f) {
      dropped_.fetch_add(1, std::memory_order_relaxed);
      return;
    }
    D3D11_RECT scissor;
    scissor.left = std::clamp(static_cast<LONG>(std::floor(content_x)), 0L,
                              static_cast<LONG>(fb_w));
    scissor.top = std::clamp(static_cast<LONG>(std::floor(content_y)), 0L,
                             static_cast<LONG>(fb_h));
    scissor.right = std::clamp(
        static_cast<LONG>(std::ceil(content_x + content_w)), 0L,
        static_cast<LONG>(fb_w));
    scissor.bottom = std::clamp(
        static_cast<LONG>(std::ceil(content_y + content_h)), 0L,
        static_cast<LONG>(fb_h));
    if (scissor.right <= scissor.left || scissor.bottom <= scissor.top) {
      dropped_.fetch_add(1, std::memory_order_relaxed);
      return;
    }
    float dst_x = content_x;
    float dst_y = content_y;
    float dst_w = content_w;
    float dst_h = content_h;
    if (config.fit != VideoFit::Fill) {
      const float scale_x = content_w / static_cast<float>(src_w);
      const float scale_y = content_h / static_cast<float>(src_h);
      const float scale = config.fit == VideoFit::Contain
                              ? std::min(scale_x, scale_y)
                              : std::max(scale_x, scale_y);
      dst_w = src_w * scale;
      dst_h = src_h * scale;
      dst_x = content_x + (content_w - dst_w) * 0.5f;
      dst_y = content_y + (content_h - dst_h) * 0.5f;
    }
    const float x0 = dst_x / static_cast<float>(fb_w) * 2.0f - 1.0f;
    const float x1 = (dst_x + dst_w) / static_cast<float>(fb_w) * 2.0f - 1.0f;
    const float y_top = 1.0f - dst_y / static_cast<float>(fb_h) * 2.0f;
    const float y_bottom =
        1.0f - (dst_y + dst_h) / static_cast<float>(fb_h) * 2.0f;
    constants.dest_rect[0] = x0;
    constants.dest_rect[1] = y_top;
    constants.dest_rect[2] = x1;
    constants.dest_rect[3] = y_bottom;

    D3D11_MAPPED_SUBRESOURCE cb_mapped{};
    if (FAILED(context_->Map(constant_buffer_.Get(), 0, D3D11_MAP_WRITE_DISCARD,
                             0, &cb_mapped))) {
      dropped_.fetch_add(1, std::memory_order_relaxed);
      return;
    }
    std::memcpy(cb_mapped.pData, &constants, sizeof(constants));
    context_->Unmap(constant_buffer_.Get(), 0);

    ID3D11RenderTargetView* rtvs[] = {render_target_.Get()};
    context_->OMSetRenderTargets(1, rtvs, nullptr);
    D3D11_VIEWPORT viewport{};
    viewport.Width = static_cast<float>(fb_w);
    viewport.Height = static_cast<float>(fb_h);
    viewport.MaxDepth = 1.0f;
    context_->RSSetViewports(1, &viewport);
    context_->RSSetScissorRects(1, &scissor);
    context_->RSSetState(rasterizer_.Get());
    const float clear_color[4] = {0.0f, 0.0f, 0.0f, 1.0f};
    context_->ClearRenderTargetView(render_target_.Get(), clear_color);
    context_->IASetInputLayout(nullptr);
    context_->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    context_->VSSetShader(vs_.Get(), nullptr, 0);
    context_->PSSetShader(ps_.Get(), nullptr, 0);
    ID3D11Buffer* cbs[] = {constant_buffer_.Get()};
    context_->VSSetConstantBuffers(0, 1, cbs);
    context_->PSSetConstantBuffers(0, 1, cbs);
    context_->PSSetShaderResources(0, 3, srvs);
    ID3D11SamplerState* samplers[] = {sampler_.Get()};
    context_->PSSetSamplers(0, 1, samplers);
    context_->Draw(6, 0);

    HRESULT hr = swapchain_->Present(config.vsync ? 1 : 0, 0);
    ID3D11ShaderResourceView* null_srvs[3] = {nullptr, nullptr, nullptr};
    context_->PSSetShaderResources(0, 3, null_srvs);
    if (hr == DXGI_ERROR_DEVICE_REMOVED || hr == DXGI_ERROR_DEVICE_RESET) {
      std::fprintf(stderr, "video surface: device lost: %s\n",
                   win::FormatHresult(hr).c_str());
      dropped_.fetch_add(1, std::memory_order_relaxed);
      ReleaseDeviceResources();
      return;
    }
    if (FAILED(hr)) {
      drawable_timeouts_.fetch_add(1, std::memory_order_relaxed);
      return;
    }
    rendered_.fetch_add(1, std::memory_order_relaxed);
    if (!logged_first_frame_) {
      logged_first_frame_ = true;
      std::fprintf(stderr,
                   "video surface: first frame %dx%d D3D11 flip-model swapchain\n",
                   src_w, src_h);
    }
    PresentationCallback callback;
    {
      std::lock_guard<std::mutex> lock(presentation_mutex_);
      callback = presentation_callback_;
    }
    if (callback) {
      PresentedFrameInfo info;
      info.frame_timestamp_us = frame.meta.timestamp_us;
      info.presented_at_us = static_cast<std::int64_t>(win::SteadyNowUs());
      info.capture_timestamp_us = frame.meta.capture_timestamp_us;
      info.receive_timestamp_us = frame.meta.receive_timestamp_us;
      info.decode_start_us = frame.meta.decode_start_us;
      info.decode_finish_us = frame.meta.decode_finish_us;
      callback(info);
    }
  }

  void RenderThreadMain() {
    while (true) {
      PumpMessages();
      if (stop_requested_.load()) {
        break;
      }
      ProcessAttachRequest();
      bool visible = false;
      if (slint_hwnd_ && video_hwnd_) {
        visible = SyncWindowBounds(false);
      }
      if (HasPendingFrame()) {
        PendingFrame frame = TakePendingFrame();
        if (!visible) {
          skipped_invisible_.fetch_add(1, std::memory_order_relaxed);
        } else {
          RenderFrame(frame);
        }
        RecycleFrame(frame);
        continue;
      }
      {
        std::unique_lock<std::mutex> lock(notify_mutex_);
        notify_cv_.wait_for(lock, std::chrono::milliseconds(16), [this]() {
          return notified_ || stop_requested_.load();
        });
        notified_ = false;
      }
    }
    DestroyVideoWindow();
    ReleaseDeviceResources();
    {
      std::lock_guard<std::mutex> lock(control_mutex_);
      thread_exited_ = true;
      attached_.store(false);
    }
    control_cv_.notify_all();
  }

  // ---- Cross-thread state ----
  std::thread render_thread_;
  std::mutex control_mutex_;
  std::condition_variable control_cv_;
  HWND requested_hwnd_ = nullptr;
  std::uint64_t request_gen_ = 0;
  std::uint64_t processed_gen_ = 0;
  std::uint64_t completed_gen_ = 0;
  bool last_attach_ok_ = false;
  std::atomic<bool> stop_requested_{false};
  bool thread_exited_ = false;
  std::atomic<bool> attached_{false};
  std::atomic<ID3D11Device*> native_device_{nullptr};

  std::mutex notify_mutex_;
  std::condition_variable notify_cv_;
  bool notified_ = false;

  mutable std::mutex config_mutex_;
  VideoSurfaceConfig config_{};

  std::mutex frame_mutex_;
  PendingFrame pending_;
  std::vector<std::shared_ptr<CpuFrameBuffer>> cpu_pool_;

  std::mutex presentation_mutex_;
  PresentationCallback presentation_callback_;

  // ---- Render-thread-only state ----
  HWND slint_hwnd_ = nullptr;
  HWND video_hwnd_ = nullptr;
  bool video_visible_ = false;
  int last_x_ = 0;
  int last_y_ = 0;
  int last_w_ = 0;
  int last_h_ = 0;
  std::uint64_t last_zorder_us_ = 0;
  ComPtr<ID3D11Device> device_;
  ComPtr<ID3D11DeviceContext> context_;
  ComPtr<IDXGISwapChain1> swapchain_;
  ComPtr<ID3D11RenderTargetView> render_target_;
  UINT backbuffer_w_ = 0;
  UINT backbuffer_h_ = 0;
  ComPtr<ID3D11VertexShader> vs_;
  ComPtr<ID3D11PixelShader> ps_;
  ComPtr<ID3D11Buffer> constant_buffer_;
  ComPtr<ID3D11SamplerState> sampler_;
  ComPtr<ID3D11RasterizerState> rasterizer_;
  ComPtr<ID3D11Texture2D> y_tex_;
  ComPtr<ID3D11Texture2D> u_tex_;
  ComPtr<ID3D11Texture2D> v_tex_;
  ComPtr<ID3D11ShaderResourceView> y_srv_;
  ComPtr<ID3D11ShaderResourceView> u_srv_;
  ComPtr<ID3D11ShaderResourceView> v_srv_;
  int planar_w_ = 0;
  int planar_h_ = 0;
  bool logged_first_frame_ = false;

  // ---- Stats ----
  std::atomic<std::uint64_t> submitted_{0};
  std::atomic<std::uint64_t> rendered_{0};
  std::atomic<std::uint64_t> dropped_{0};
  std::atomic<std::uint64_t> skipped_invisible_{0};
  std::atomic<std::uint64_t> drawable_timeouts_{0};
  std::atomic<int> width_{0};
  std::atomic<int> height_{0};
};

}  // namespace

std::unique_ptr<VideoSurface> CreateNativeVideoSurface() {
  return std::make_unique<D3D11VideoSurface>();
}

}  // namespace neodesk::platform
