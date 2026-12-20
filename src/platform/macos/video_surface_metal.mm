#include "platform/video_surface.h"

#import <AppKit/AppKit.h>
#import <CoreVideo/CoreVideo.h>
#import <Metal/Metal.h>
#import <QuartzCore/CAMetalLayer.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <mutex>

// NSView backed by a CAMetalLayer.
@interface NeoMetalVideoView : NSView
@property(nonatomic, readonly) CAMetalLayer* metalLayer;
- (instancetype)initWithDevice:(id<MTLDevice>)device;
@end

@implementation NeoMetalVideoView

- (CALayer*)makeBackingLayer {
  return [CAMetalLayer layer];
}

- (instancetype)initWithDevice:(id<MTLDevice>)device {
  self = [super initWithFrame:NSZeroRect];
  if (self) {
    self.wantsLayer = YES;
    self.layerContentsRedrawPolicy = NSViewLayerContentsRedrawNever;
    CAMetalLayer* layer = (CAMetalLayer*)self.layer;
    layer.device = device;
    layer.pixelFormat = MTLPixelFormatBGRA8Unorm;
    layer.framebufferOnly = YES;
    layer.maximumDrawableCount = 2;
    layer.displaySyncEnabled = YES;
    layer.allowsNextDrawableTimeout = YES;
    layer.opaque = YES;
    layer.backgroundColor = [NSColor blackColor].CGColor;
  }
  return self;
}

- (CAMetalLayer*)metalLayer {
  return (CAMetalLayer*)self.layer;
}

// The Metal surface sits behind the Slint view; it must never swallow mouse
// events, otherwise Slint controls and the input capture window never receive
// pointer interactions.
- (NSView*)hitTest:(NSPoint)point {
  (void)point;
  return nil;
}

- (BOOL)acceptsFirstMouse:(NSEvent*)event {
  (void)event;
  return NO;
}

@end

namespace neodesk::platform {
namespace {

constexpr float kScaleEpsilon = 0.001f;

struct ColorParams {
  float kr;
  float kb;
  float y_offset;
  float y_scale;
  float uv_offset;
  float uv_scale;
  float pad0;
  float pad1;
};

ColorParams MakeColorParams(CVPixelBufferRef buffer) {
  ColorParams params{0.2126f, 0.0722f, 16.0f, 219.0f, 128.0f, 224.0f, 0.0f,
                     0.0f};
  const OSType format = CVPixelBufferGetPixelFormatType(buffer);
  const bool full_range =
      format == kCVPixelFormatType_420YpCbCr8BiPlanarFullRange;
  if (full_range) {
    params.y_offset = 0.0f;
    params.y_scale = 255.0f;
    params.uv_scale = 255.0f;
  }

  bool is_bt601 = CVPixelBufferGetHeight(buffer) < 720;
  CFDictionaryRef attachments =
      CVBufferGetAttachments(buffer, kCVAttachmentMode_ShouldPropagate);
  if (attachments) {
    auto matrix = static_cast<CFStringRef>(
        CFDictionaryGetValue(attachments, kCVImageBufferYCbCrMatrixKey));
    if (matrix) {
      if (CFEqual(matrix, kCVImageBufferYCbCrMatrix_ITU_R_601_4)) {
        is_bt601 = true;
      } else if (CFEqual(matrix, kCVImageBufferYCbCrMatrix_ITU_R_709_2)) {
        is_bt601 = false;
      }
    }
  }
  if (is_bt601) {
    params.kr = 0.299f;
    params.kb = 0.114f;
  }
  return params;
}

CVPixelBufferRef CreateNv12PixelBufferFromI420(
    const NativeVideoFrame& frame) {
  if (frame.width <= 0 || frame.height <= 0 || !frame.y || !frame.u ||
      !frame.v || frame.stride_y <= 0 || frame.stride_u <= 0 ||
      frame.stride_v <= 0) {
    return nullptr;
  }
  const int width = frame.width;
  const int height = frame.height;
  const int chroma_width = (width + 1) / 2;
  const int chroma_height = (height + 1) / 2;
  if (frame.stride_y < width || frame.stride_u < chroma_width ||
      frame.stride_v < chroma_width) {
    return nullptr;
  }
  NSDictionary* attributes = @{
    (id)kCVPixelBufferPixelFormatTypeKey :
        @(kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange),
    (id)kCVPixelBufferMetalCompatibilityKey : @YES,
    (id)kCVPixelBufferIOSurfacePropertiesKey : @{},
  };
  CVPixelBufferRef buffer = nullptr;
  const CVReturn create_result = CVPixelBufferCreate(
      kCFAllocatorDefault, static_cast<size_t>(width),
      static_cast<size_t>(height),
      kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange,
      (__bridge CFDictionaryRef)attributes, &buffer);
  if (create_result != kCVReturnSuccess || !buffer) {
    return nullptr;
  }
  CVBufferSetAttachment(
      buffer, kCVImageBufferYCbCrMatrixKey,
      height < 720 ? kCVImageBufferYCbCrMatrix_ITU_R_601_4
                   : kCVImageBufferYCbCrMatrix_ITU_R_709_2,
      kCVAttachmentMode_ShouldPropagate);
  if (CVPixelBufferLockBaseAddress(buffer, 0) != kCVReturnSuccess) {
    CVPixelBufferRelease(buffer);
    return nullptr;
  }
  uint8_t* dst_y = static_cast<uint8_t*>(
      CVPixelBufferGetBaseAddressOfPlane(buffer, 0));
  uint8_t* dst_uv = static_cast<uint8_t*>(
      CVPixelBufferGetBaseAddressOfPlane(buffer, 1));
  const size_t dst_stride_y = CVPixelBufferGetBytesPerRowOfPlane(buffer, 0);
  const size_t dst_stride_uv = CVPixelBufferGetBytesPerRowOfPlane(buffer, 1);
  if (!dst_y || !dst_uv) {
    CVPixelBufferUnlockBaseAddress(buffer, 0);
    CVPixelBufferRelease(buffer);
    return nullptr;
  }
  for (int row = 0; row < height; ++row) {
    std::memcpy(dst_y + static_cast<size_t>(row) * dst_stride_y,
                frame.y + static_cast<size_t>(row) * frame.stride_y,
                static_cast<size_t>(width));
  }
  for (int row = 0; row < chroma_height; ++row) {
    const uint8_t* src_u =
        frame.u + static_cast<size_t>(row) * frame.stride_u;
    const uint8_t* src_v =
        frame.v + static_cast<size_t>(row) * frame.stride_v;
    uint8_t* dst = dst_uv + static_cast<size_t>(row) * dst_stride_uv;
    for (int col = 0; col < chroma_width; ++col) {
      dst[col * 2] = src_u[col];
      dst[col * 2 + 1] = src_v[col];
    }
  }
  CVPixelBufferUnlockBaseAddress(buffer, 0);
  return buffer;
}

class MetalVideoSurface final : public VideoSurface {
 public:
  MetalVideoSurface() {
    dispatch_queue_t main_queue = dispatch_get_main_queue();
    frame_source_ =
        dispatch_source_create(DISPATCH_SOURCE_TYPE_DATA_ADD, 0, 0, main_queue);
    if (frame_source_) {
      dispatch_source_set_event_handler(frame_source_, ^{
        RenderLatest();
      });
      dispatch_resume(frame_source_);
    }
  }

  ~MetalVideoSurface() override { Shutdown(); }

  bool Attach(void* native_window_view) override {
    NSView* slint_view = (__bridge NSView*)native_window_view;
    if (!slint_view || !slint_view.window) {
      return false;
    }
    if (attached_ && video_view_ && video_view_.superview == slint_view) {
      return true;
    }
    @autoreleasepool {
      if (!device_) {
        device_ = MTLCreateSystemDefaultDevice();
        if (!device_) {
          std::fprintf(stderr, "video surface: no Metal device\n");
          return false;
        }
        command_queue_ = [device_ newCommandQueue];
        CVMetalTextureCacheCreate(nullptr, nullptr, device_, nullptr,
                                  &texture_cache_);
        if (!CreatePipeline()) {
          return false;
        }
      }
      if (video_view_) {
        [video_view_ removeFromSuperview];
        video_view_ = nil;
      }
      video_view_ = [[NeoMetalVideoView alloc] initWithDevice:device_];
      slint_view_ = slint_view;
      slint_view.wantsLayer = YES;
      slint_view.layer.opaque = NO;
      slint_view.layer.backgroundColor = NSColor.clearColor.CGColor;
      const NSRect host_bounds = slint_view.bounds;
      video_view_.frame =
          NSMakeRect(0.0, 0.0, host_bounds.size.width,
                     host_bounds.size.height);
      video_view_.autoresizingMask = NSViewWidthSizable | NSViewHeightSizable;
      [slint_view addSubview:video_view_
                positioned:NSWindowBelow
                relativeTo:nil];
      video_view_.layer.zPosition = -1;
      [slint_view layoutSubtreeIfNeeded];
      last_drawable_size_ = CGSizeZero;
      last_scale_ = 0.0;
      video_view_.metalLayer.displaySyncEnabled = config_.vsync;
      attached_ = true;
      if (frame_source_) {
        dispatch_source_merge_data(frame_source_, 1);
      }
      return true;
    }
  }

  void Detach() override {
    if (video_view_) {
      @autoreleasepool {
        [video_view_ removeFromSuperview];
      }
      video_view_ = nil;
    }
    slint_view_ = nil;
    attached_ = false;
    ReleasePending();
    last_drawable_size_ = CGSizeZero;
    last_scale_ = 0.0;
  }

  bool IsAttached() const override { return attached_; }

  void SubmitFrame(const NativeVideoFrame& frame) override {
    CVPixelBufferRef buffer = nullptr;
    if (frame.kind == NativeFrameKind::CpuI420) {
      buffer = CreateNv12PixelBufferFromI420(frame);
      if (!buffer) {
        dropped_.fetch_add(1, std::memory_order_relaxed);
        return;
      }
    } else {
      if (frame.kind != NativeFrameKind::CvPixelBuffer || !frame.handle) {
        dropped_.fetch_add(1, std::memory_order_relaxed);
        return;
      }
      buffer =
          static_cast<CVPixelBufferRef>(const_cast<void*>(frame.handle));
      CVPixelBufferRetain(buffer);
    }
    const int width = static_cast<int>(CVPixelBufferGetWidth(buffer));
    const int height = static_cast<int>(CVPixelBufferGetHeight(buffer));
    bool replaced_pending = false;
    {
      std::lock_guard<std::mutex> lock(frame_mutex_);
      if (pending_buffer_) {
        CVPixelBufferRelease(pending_buffer_);
        replaced_pending = true;
      }
      pending_buffer_ = buffer;
      pending_timestamp_us_ = frame.timestamp_us;
      pending_capture_timestamp_us_ = frame.capture_timestamp_us;
      pending_receive_timestamp_us_ = frame.receive_timestamp_us;
      pending_decode_start_us_ = frame.decode_start_us;
      pending_decode_finish_us_ = frame.decode_finish_us;
    }
    if (replaced_pending) {
      dropped_.fetch_add(1, std::memory_order_relaxed);
    }
    submitted_.fetch_add(1, std::memory_order_relaxed);
    width_.store(width, std::memory_order_relaxed);
    height_.store(height, std::memory_order_relaxed);
    if (frame_source_ && attached_) {
      dispatch_source_merge_data(frame_source_, 1);
    }
  }

  void SetConfig(const VideoSurfaceConfig& config) override {
    {
      std::lock_guard<std::mutex> lock(config_mutex_);
      config_ = config;
    }
    if (attached_ && video_view_) {
      video_view_.metalLayer.displaySyncEnabled = config.vsync;
      if (frame_source_) {
        dispatch_source_merge_data(frame_source_, 1);
      }
    }
  }

  VideoSurfaceConfig Config() const override {
    std::lock_guard<std::mutex> lock(config_mutex_);
    return config_;
  }

  void SetPresentationCallback(PresentationCallback callback) override {
    std::lock_guard<std::mutex> lock(presentation_mutex_);
    presentation_callback_ = std::move(callback);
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
  bool CreatePipeline() {
    const char* shader_source = R"METAL(
#include <metal_stdlib>
using namespace metal;

struct VertexIn {
    float2 pos;
    float2 tex;
};

struct VertexOut {
    float4 position [[position]];
    float2 tex;
};

struct ColorParams {
    float kr;
    float kb;
    float y_offset;
    float y_scale;
    float uv_offset;
    float uv_scale;
    float pad0;
    float pad1;
};

vertex VertexOut vertex_main(const device VertexIn* verts [[buffer(0)]],
                             uint vid [[vertex_id]]) {
    VertexOut out;
    out.position = float4(verts[vid].pos, 0.0, 1.0);
    out.tex = verts[vid].tex;
    return out;
}

fragment float4 fragment_main(VertexOut in [[stage_in]],
                              texture2d<float> y_tex [[texture(0)]],
                              texture2d<float> uv_tex [[texture(1)]],
                              constant ColorParams& p [[buffer(0)]]) {
    constexpr sampler s(address::clamp_to_edge, filter::linear,
                        coord::normalized);
    const float raw_y = y_tex.sample(s, in.tex).r;
    const float2 raw_uv = uv_tex.sample(s, in.tex).rg;
    const float y = clamp((raw_y * 255.0 - p.y_offset) / p.y_scale, 0.0, 1.0);
    const float cb = (raw_uv.x * 255.0 - p.uv_offset) / p.uv_scale;
    const float cr = (raw_uv.y * 255.0 - p.uv_offset) / p.uv_scale;
    const float kg = 1.0 - p.kr - p.kb;
    const float r = y + 2.0 * (1.0 - p.kr) * cr;
    const float b = y + 2.0 * (1.0 - p.kb) * cb;
    const float g = y
        - (2.0 * p.kb * (1.0 - p.kb) / kg) * cb
        - (2.0 * p.kr * (1.0 - p.kr) / kg) * cr;
    return float4(clamp(float3(r, g, b), 0.0, 1.0), 1.0);
}
)METAL";
    NSError* error = nil;
    id<MTLLibrary> library = [device_
        newLibraryWithSource:[NSString stringWithUTF8String:shader_source]
                     options:nil
                       error:&error];
    if (!library) {
      std::fprintf(stderr, "video surface: shader compile failed: %s\n",
                   error ? error.localizedDescription.UTF8String : "unknown");
      return false;
    }
    id<MTLFunction> vertex_fn = [library newFunctionWithName:@"vertex_main"];
    id<MTLFunction> fragment_fn = [library newFunctionWithName:@"fragment_main"];
    if (!vertex_fn || !fragment_fn) {
      return false;
    }
    MTLRenderPipelineDescriptor* desc =
        [[MTLRenderPipelineDescriptor alloc] init];
    desc.vertexFunction = vertex_fn;
    desc.fragmentFunction = fragment_fn;
    desc.colorAttachments[0].pixelFormat = MTLPixelFormatBGRA8Unorm;
    pipeline_state_ =
        [device_ newRenderPipelineStateWithDescriptor:desc error:&error];
    if (!pipeline_state_) {
      std::fprintf(stderr, "video surface: pipeline failed: %s\n",
                   error ? error.localizedDescription.UTF8String : "unknown");
      return false;
    }
    return true;
  }

  void Shutdown() {
    if (frame_source_) {
      dispatch_source_cancel(frame_source_);
      frame_source_ = nullptr;
    }
    Detach();
    if (texture_cache_) {
      CFRelease(texture_cache_);
      texture_cache_ = nullptr;
    }
    pipeline_state_ = nil;
    command_queue_ = nil;
    device_ = nil;
  }

  void ReleasePending() {
    std::lock_guard<std::mutex> lock(frame_mutex_);
    if (pending_buffer_) {
      CVPixelBufferRelease(pending_buffer_);
      pending_buffer_ = nullptr;
    }
    pending_timestamp_us_ = 0;
    pending_capture_timestamp_us_ = 0;
    pending_receive_timestamp_us_ = 0;
    pending_decode_start_us_ = 0;
    pending_decode_finish_us_ = 0;
  }

  void RenderLatest() {
    if (!attached_ || !video_view_ || !pipeline_state_) {
      return;
    }
    CVPixelBufferRef buffer = nullptr;
    std::uint64_t frame_timestamp_us = 0;
    std::int64_t capture_timestamp_us = 0;
    std::int64_t receive_timestamp_us = 0;
    std::int64_t decode_start_us = 0;
    std::int64_t decode_finish_us = 0;
    {
      std::lock_guard<std::mutex> lock(frame_mutex_);
      buffer = pending_buffer_;
      pending_buffer_ = nullptr;
      frame_timestamp_us = pending_timestamp_us_;
      pending_timestamp_us_ = 0;
      capture_timestamp_us = pending_capture_timestamp_us_;
      pending_capture_timestamp_us_ = 0;
      receive_timestamp_us = pending_receive_timestamp_us_;
      pending_receive_timestamp_us_ = 0;
      decode_start_us = pending_decode_start_us_;
      pending_decode_start_us_ = 0;
      decode_finish_us = pending_decode_finish_us_;
      pending_decode_finish_us_ = 0;
    }
    if (!buffer) {
      return;
    }
    @autoreleasepool {
      NSWindow* window = video_view_.window;
      if (!window || window.isMiniaturized || ![window isVisible]) {
        skipped_invisible_.fetch_add(1, std::memory_order_relaxed);
        CVPixelBufferRelease(buffer);
        return;
      }
      VideoSurfaceConfig config;
      {
        std::lock_guard<std::mutex> lock(config_mutex_);
        config = config_;
      }

      // Keep the native video view locked to the Slint view bounds on every
      // frame. This also covers macOS native fullscreen transitions where
      // AppKit resizes the window/content view asynchronously.
      if (slint_view_) {
        [slint_view_ layoutSubtreeIfNeeded];
        const NSRect host_bounds = slint_view_.bounds;
        if (std::fabs(video_view_.frame.size.width -
                      host_bounds.size.width) > 0.5 ||
            std::fabs(video_view_.frame.size.height -
                      host_bounds.size.height) > 0.5 ||
            std::fabs(video_view_.frame.origin.x) > 0.5 ||
            std::fabs(video_view_.frame.origin.y) > 0.5) {
          video_view_.frame =
              NSMakeRect(0.0, 0.0, host_bounds.size.width,
                         host_bounds.size.height);
        }
      }

      const NSRect bounds = video_view_.bounds;
      const CGFloat backing_scale = window.backingScaleFactor;
      const CGSize drawable_size =
          CGSizeMake(std::round(bounds.size.width * backing_scale),
                     std::round(bounds.size.height * backing_scale));
      if (drawable_size.width <= 1.0 || drawable_size.height <= 1.0) {
        CVPixelBufferRelease(buffer);
        return;
      }
      CAMetalLayer* layer = video_view_.metalLayer;
      if (std::fabs(last_scale_ - backing_scale) > kScaleEpsilon ||
          !CGSizeEqualToSize(last_drawable_size_, drawable_size)) {
        layer.contentsScale = backing_scale;
        layer.drawableSize = drawable_size;
        last_scale_ = backing_scale;
        last_drawable_size_ = drawable_size;
      }
      id<CAMetalDrawable> drawable = [layer nextDrawable];
      if (!drawable) {
        drawable_timeouts_.fetch_add(1, std::memory_order_relaxed);
        CVPixelBufferRelease(buffer);
        return;
      }

      const int src_w = static_cast<int>(CVPixelBufferGetWidth(buffer));
      const int src_h = static_cast<int>(CVPixelBufferGetHeight(buffer));
      if (!logged_first_frame_) {
        logged_first_frame_ = true;
        std::fprintf(stderr,
                     "video surface: first frame %dx%d zero-copy "
                     "CVMetalTextureCache -> CAMetalLayer (iosurface=%s)\n",
                     src_w, src_h,
                     CVPixelBufferGetIOSurface(buffer) ? "yes" : "no");
      }
      const int y_w =
          static_cast<int>(CVPixelBufferGetWidthOfPlane(buffer, 0));
      const int y_h =
          static_cast<int>(CVPixelBufferGetHeightOfPlane(buffer, 0));
      const int uv_w =
          static_cast<int>(CVPixelBufferGetWidthOfPlane(buffer, 1));
      const int uv_h =
          static_cast<int>(CVPixelBufferGetHeightOfPlane(buffer, 1));

      CVMetalTextureRef y_cv = nullptr;
      CVMetalTextureRef uv_cv = nullptr;
      CVReturn y_result = CVMetalTextureCacheCreateTextureFromImage(
          kCFAllocatorDefault, texture_cache_, buffer, nullptr,
          MTLPixelFormatR8Unorm, static_cast<size_t>(y_w),
          static_cast<size_t>(y_h), 0, &y_cv);
      CVReturn uv_result = CVMetalTextureCacheCreateTextureFromImage(
          kCFAllocatorDefault, texture_cache_, buffer, nullptr,
          MTLPixelFormatRG8Unorm, static_cast<size_t>(uv_w),
          static_cast<size_t>(uv_h), 1, &uv_cv);
      if (y_result != kCVReturnSuccess || uv_result != kCVReturnSuccess ||
          !y_cv || !uv_cv) {
        if (y_cv) CFRelease(y_cv);
        if (uv_cv) CFRelease(uv_cv);
        CVPixelBufferRelease(buffer);
        dropped_.fetch_add(1, std::memory_order_relaxed);
        return;
      }
      id<MTLTexture> y_texture = CVMetalTextureGetTexture(y_cv);
      id<MTLTexture> uv_texture = CVMetalTextureGetTexture(uv_cv);
      if (!y_texture || !uv_texture) {
        CFRelease(y_cv);
        CFRelease(uv_cv);
        CVPixelBufferRelease(buffer);
        dropped_.fetch_add(1, std::memory_order_relaxed);
        return;
      }

      // Work in logical coordinates with top-left origin, convert to Metal NDC
      // (x right, y up). Scissor to the content area defined by config insets.
      const float vw = static_cast<float>(bounds.size.width);
      const float vh = static_cast<float>(bounds.size.height);
      const float content_x = static_cast<float>(config.left_inset_logical);
      const float content_y = static_cast<float>(config.top_inset_logical);
      const float content_w =
          vw - config.left_inset_logical - config.right_inset_logical;
      const float content_h =
          vh - config.top_inset_logical - config.bottom_inset_logical;
      if (content_w <= 1.0f || content_h <= 1.0f) {
        CFRelease(y_cv);
        CFRelease(uv_cv);
        CVPixelBufferRelease(buffer);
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
      const float x0 = dst_x / vw * 2.0f - 1.0f;
      const float x1 = (dst_x + dst_w) / vw * 2.0f - 1.0f;
      const float y_top = 1.0f - dst_y / vh * 2.0f;
      const float y_bottom = 1.0f - (dst_y + dst_h) / vh * 2.0f;

      struct Vertex {
        float pos[2];
        float tex[2];
      };
      const Vertex vertices[6] = {
          {{x0, y_top}, {0.0f, 0.0f}},
          {{x1, y_top}, {1.0f, 0.0f}},
          {{x0, y_bottom}, {0.0f, 1.0f}},
          {{x1, y_top}, {1.0f, 0.0f}},
          {{x1, y_bottom}, {1.0f, 1.0f}},
          {{x0, y_bottom}, {0.0f, 1.0f}},
      };

      const ColorParams color = MakeColorParams(buffer);

      MTLRenderPassDescriptor* pass =
          [MTLRenderPassDescriptor renderPassDescriptor];
      pass.colorAttachments[0].texture = drawable.texture;
      pass.colorAttachments[0].loadAction = MTLLoadActionClear;
      pass.colorAttachments[0].storeAction = MTLStoreActionStore;
      pass.colorAttachments[0].clearColor =
          MTLClearColorMake(0.0, 0.0, 0.0, 1.0);

      id<MTLCommandBuffer> command_buffer = [command_queue_ commandBuffer];
      id<MTLRenderCommandEncoder> encoder =
          [command_buffer renderCommandEncoderWithDescriptor:pass];

      // Content rect scissor in drawable pixels (Metal origin top-left).
      const double scale = backing_scale;
      MTLScissorRect scissor;
      scissor.x = static_cast<NSUInteger>(
          std::max(0.0, std::floor(content_x * scale)));
      scissor.y = static_cast<NSUInteger>(
          std::max(0.0, std::floor(content_y * scale)));
      scissor.width = static_cast<NSUInteger>(
          std::max(0.0, std::ceil(content_w * scale)));
      scissor.height = static_cast<NSUInteger>(
          std::max(0.0, std::ceil(content_h * scale)));
      [encoder setScissorRect:scissor];
      [encoder setRenderPipelineState:pipeline_state_];
      [encoder setVertexBytes:vertices length:sizeof(vertices) atIndex:0];
      [encoder setFragmentTexture:y_texture atIndex:0];
      [encoder setFragmentTexture:uv_texture atIndex:1];
      [encoder setFragmentBytes:&color length:sizeof(color) atIndex:0];
      [encoder drawPrimitives:MTLPrimitiveTypeTriangle
                  vertexStart:0
                  vertexCount:6];
      [encoder endEncoding];

      [command_buffer addCompletedHandler:^(id<MTLCommandBuffer> cb) {
        (void)cb;
        CFRelease(y_cv);
        CFRelease(uv_cv);
        CVPixelBufferRelease(buffer);
        PresentationCallback callback;
        {
          std::lock_guard<std::mutex> lock(presentation_mutex_);
          callback = presentation_callback_;
        }
        if (callback) {
          PresentedFrameInfo info;
          info.frame_timestamp_us = frame_timestamp_us;
          info.presented_at_us = static_cast<std::int64_t>(
              std::chrono::duration_cast<std::chrono::microseconds>(
                  std::chrono::steady_clock::now().time_since_epoch())
                  .count());
          info.capture_timestamp_us = capture_timestamp_us;
          info.receive_timestamp_us = receive_timestamp_us;
          info.decode_start_us = decode_start_us;
          info.decode_finish_us = decode_finish_us;
          callback(info);
        }
      }];
      [command_buffer presentDrawable:drawable];
      [command_buffer commit];
      rendered_.fetch_add(1, std::memory_order_relaxed);
    }
  }

  std::atomic<bool> attached_{false};
  VideoSurfaceConfig config_{};
  mutable std::mutex config_mutex_;

  std::mutex frame_mutex_;
  CVPixelBufferRef pending_buffer_ = nullptr;
  std::uint64_t pending_timestamp_us_ = 0;
  std::int64_t pending_capture_timestamp_us_ = 0;
  std::int64_t pending_receive_timestamp_us_ = 0;
  std::int64_t pending_decode_start_us_ = 0;
  std::int64_t pending_decode_finish_us_ = 0;
  std::mutex presentation_mutex_;
  PresentationCallback presentation_callback_;

  dispatch_source_t frame_source_ = nullptr;
  id<MTLDevice> device_ = nil;
  id<MTLCommandQueue> command_queue_ = nil;
  id<MTLRenderPipelineState> pipeline_state_ = nil;
  CVMetalTextureCacheRef texture_cache_ = nullptr;
  NeoMetalVideoView* video_view_ = nil;
  NSView* slint_view_ = nil;

  CGSize last_drawable_size_ = CGSizeZero;
  CGFloat last_scale_ = 0.0;

  bool logged_first_frame_ = false;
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
  return std::make_unique<MetalVideoSurface>();
}

}  // namespace neodesk::platform
