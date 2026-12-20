#include <slint.h>

#include <OpenGL/OpenGL.h>
#include <OpenGL/gl3.h>

#import <AVFoundation/AVFoundation.h>
#import <CoreMedia/CoreMedia.h>
#import <CoreVideo/CoreVideo.h>

#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "video_demo.h"

#ifndef GL_TEXTURE_RECTANGLE
#define GL_TEXTURE_RECTANGLE 0x84F5
#endif
#ifndef GL_TEXTURE_BINDING_RECTANGLE
#define GL_TEXTURE_BINDING_RECTANGLE 0x84F6
#endif

namespace {

constexpr float kTopBarLogicalHeight = 44.0f;

slint::SharedString ToSharedString(const std::string& text) {
  return slint::SharedString(std::string_view(text.data(), text.size()));
}

// Latest-frame mailbox shared between the AVFoundation decode thread and the
// Slint/OpenGL render thread. Holds a retained CVPixelBuffer (IOSurface-backed).
class FrameMailbox {
 public:
  ~FrameMailbox() { Reset(); }

  void Publish(CVPixelBufferRef buffer) {
    if (!buffer) {
      return;
    }
    CVPixelBufferRetain(buffer);
    int width = static_cast<int>(CVPixelBufferGetWidth(buffer));
    int height = static_cast<int>(CVPixelBufferGetHeight(buffer));
    {
      std::lock_guard<std::mutex> lock(mutex_);
      if (latest_) {
        CVPixelBufferRelease(latest_);
      }
      latest_ = buffer;
      ++sequence_;
      width_ = width;
      height_ = height;
    }
    published_sequence_.store(sequence_, std::memory_order_release);
    width_atomic_.store(width, std::memory_order_release);
    height_atomic_.store(height, std::memory_order_release);
  }

  CVPixelBufferRef TakeIfNewer(std::uint64_t& last_seen) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!latest_ || sequence_ == last_seen) {
      return nullptr;
    }
    last_seen = sequence_;
    CVPixelBufferRetain(latest_);
    return latest_;
  }

  std::uint64_t LatestSequence() const {
    return published_sequence_.load(std::memory_order_acquire);
  }
  int Width() const { return width_atomic_.load(std::memory_order_acquire); }
  int Height() const { return height_atomic_.load(std::memory_order_acquire); }

  void Reset() {
    std::lock_guard<std::mutex> lock(mutex_);
    if (latest_) {
      CVPixelBufferRelease(latest_);
      latest_ = nullptr;
    }
  }

 private:
  std::mutex mutex_;
  CVPixelBufferRef latest_ = nullptr;
  std::uint64_t sequence_ = 0;
  int width_ = 0;
  int height_ = 0;
  std::atomic<std::uint64_t> published_sequence_{0};
  std::atomic<int> width_atomic_{0};
  std::atomic<int> height_atomic_{0};
};

GLuint CompileShader(GLenum type, const char* source) {
  GLuint shader = glCreateShader(type);
  glShaderSource(shader, 1, &source, nullptr);
  glCompileShader(shader);
  GLint ok = GL_FALSE;
  glGetShaderiv(shader, GL_COMPILE_STATUS, &ok);
  if (!ok) {
    char log[2048];
    GLsizei length = 0;
    glGetShaderInfoLog(shader, sizeof(log), &length, log);
    std::fprintf(stderr, "video demo: shader compile failed: %.*s\n",
                 static_cast<int>(length), log);
    glDeleteShader(shader);
    return 0;
  }
  return shader;
}

GLuint LinkProgram(const char* vertex_source, const char* fragment_source) {
  GLuint vs = CompileShader(GL_VERTEX_SHADER, vertex_source);
  if (!vs) return 0;
  GLuint fs = CompileShader(GL_FRAGMENT_SHADER, fragment_source);
  if (!fs) {
    glDeleteShader(vs);
    return 0;
  }
  GLuint program = glCreateProgram();
  glAttachShader(program, vs);
  glAttachShader(program, fs);
  glBindAttribLocation(program, 0, "aPos");
  glBindAttribLocation(program, 1, "aTex");
  glLinkProgram(program);
  glDeleteShader(vs);
  glDeleteShader(fs);
  GLint ok = GL_FALSE;
  glGetProgramiv(program, GL_LINK_STATUS, &ok);
  if (!ok) {
    char log[2048];
    GLsizei length = 0;
    glGetProgramInfoLog(program, sizeof(log), &length, log);
    std::fprintf(stderr, "video demo: program link failed: %.*s\n",
                 static_cast<int>(length), log);
    glDeleteProgram(program);
    return 0;
  }
  return program;
}

// Draws the latest CVPixelBuffer in the Slint window's OpenGL context inside
// RenderingState::BeforeRendering (as an underlay beneath the transparent
// Slint scene). Prefers zero-copy CVPixelBuffer -> CVOpenGLTextureCache.
class VideoGLRenderer {
 public:
  bool Setup() {
    const char* renderer = reinterpret_cast<const char*>(glGetString(GL_RENDERER));
    const char* version = reinterpret_cast<const char*>(glGetString(GL_VERSION));
    std::fprintf(stderr, "video demo: GL renderer=%s version=%s\n",
                 renderer ? renderer : "?", version ? version : "?");

    const char* vertex_source = R"(#version 150
in vec2 aPos;
in vec2 aTex;
out vec2 vTex;
void main() {
    gl_Position = vec4(aPos, 0.0, 1.0);
    vTex = aTex;
}
)";
    const char* rect_fragment_source = R"(#version 150
uniform sampler2DRect uTexture;
in vec2 vTex;
out vec4 outColor;
void main() {
    outColor = texture(uTexture, vTex);
}
)";
    const char* tex2d_fragment_source = R"(#version 150
uniform sampler2D uTexture;
in vec2 vTex;
out vec4 outColor;
void main() {
    outColor = texture(uTexture, vTex);
}
)";

    program_rect_ = LinkProgram(vertex_source, rect_fragment_source);
    program_2d_ = LinkProgram(vertex_source, tex2d_fragment_source);
    if (!program_rect_ || !program_2d_) {
      return false;
    }

    glGenVertexArrays(1, &vao_);
    glGenBuffers(1, &vbo_);
    glBindVertexArray(vao_);
    glBindBuffer(GL_ARRAY_BUFFER, vbo_);
    glEnableVertexAttribArray(0);
    glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 4 * sizeof(float),
                          reinterpret_cast<const void*>(0));
    glEnableVertexAttribArray(1);
    glVertexAttribPointer(1, 2, GL_FLOAT, GL_FALSE, 4 * sizeof(float),
                          reinterpret_cast<const void*>(2 * sizeof(float)));
    glBindVertexArray(0);
    glBindBuffer(GL_ARRAY_BUFFER, 0);

    CGLContextObj cgl_context = CGLGetCurrentContext();
    CGLPixelFormatObj cgl_pixel_format =
        cgl_context ? CGLGetPixelFormat(cgl_context) : nullptr;
    if (cgl_context && cgl_pixel_format &&
        CVOpenGLTextureCacheCreate(kCFAllocatorDefault, nullptr, cgl_context,
                                   cgl_pixel_format, nullptr,
                                   &texture_cache_) == kCVReturnSuccess &&
        texture_cache_) {
      std::fprintf(stderr, "video demo: CVOpenGLTextureCache ready (zero-copy path)\n");
    } else {
      texture_cache_ = nullptr;
      std::fprintf(stderr,
                   "video demo: CVOpenGLTextureCache unavailable; using CPU upload fallback\n");
    }
    setup_ = true;
    return true;
  }

  void Teardown() {
    if (!setup_) {
      return;
    }
    ReleaseCurrentFrame();
    if (fallback_texture_) {
      glDeleteTextures(1, &fallback_texture_);
      fallback_texture_ = 0;
    }
    if (program_rect_) {
      glDeleteProgram(program_rect_);
      program_rect_ = 0;
    }
    if (program_2d_) {
      glDeleteProgram(program_2d_);
      program_2d_ = 0;
    }
    if (vbo_) {
      glDeleteBuffers(1, &vbo_);
      vbo_ = 0;
    }
    if (vao_) {
      glDeleteVertexArrays(1, &vao_);
      vao_ = 0;
    }
    if (texture_cache_) {
      CVOpenGLTextureCacheFlush(texture_cache_, 0);
      CFRelease(texture_cache_);
      texture_cache_ = nullptr;
    }
    setup_ = false;
  }

  void Render(int viewport_width, int viewport_height, int top_inset_px,
              CVPixelBufferRef new_buffer) {
    if (!setup_ || viewport_width <= 0 || viewport_height <= 0) {
      return;
    }
    if (new_buffer) {
      BindNewBuffer(new_buffer);
    }

    GLint previous_program = 0;
    GLint previous_vao = 0;
    GLint previous_array_buffer = 0;
    GLint previous_active_texture = 0;
    GLint previous_tex_2d = 0;
    GLint previous_tex_rect = 0;
    GLint previous_viewport[4] = {0, 0, 0, 0};
    GLint previous_fbo = 0;
    GLboolean previous_blend = glIsEnabled(GL_BLEND);
    GLboolean previous_depth = glIsEnabled(GL_DEPTH_TEST);
    GLboolean previous_scissor = glIsEnabled(GL_SCISSOR_TEST);
    GLfloat previous_clear_color[4] = {0, 0, 0, 0};

    glGetIntegerv(GL_CURRENT_PROGRAM, &previous_program);
    glGetIntegerv(GL_VERTEX_ARRAY_BINDING, &previous_vao);
    glGetIntegerv(GL_ARRAY_BUFFER_BINDING, &previous_array_buffer);
    glGetIntegerv(GL_ACTIVE_TEXTURE, &previous_active_texture);
    glGetIntegerv(GL_TEXTURE_BINDING_2D, &previous_tex_2d);
    glGetIntegerv(GL_TEXTURE_BINDING_RECTANGLE, &previous_tex_rect);
    glGetIntegerv(GL_VIEWPORT, previous_viewport);
    glGetIntegerv(GL_FRAMEBUFFER_BINDING, &previous_fbo);
    glGetFloatv(GL_COLOR_CLEAR_VALUE, previous_clear_color);

    glDisable(GL_BLEND);
    glDisable(GL_DEPTH_TEST);
    glDisable(GL_SCISSOR_TEST);
    glViewport(0, 0, viewport_width, viewport_height);
    glClearColor(0.0f, 0.0f, 0.0f, 1.0f);
    glClear(GL_COLOR_BUFFER_BIT);

    if (has_frame_) {
      DrawVideo(viewport_width, viewport_height, top_inset_px);
    }

    glUseProgram(previous_program);
    glBindVertexArray(previous_vao);
    glBindBuffer(GL_ARRAY_BUFFER, previous_array_buffer);
    glActiveTexture(previous_active_texture);
    glBindTexture(GL_TEXTURE_2D, previous_tex_2d);
    glBindTexture(GL_TEXTURE_RECTANGLE, previous_tex_rect);
    glViewport(previous_viewport[0], previous_viewport[1], previous_viewport[2],
               previous_viewport[3]);
    glBindFramebuffer(GL_FRAMEBUFFER, previous_fbo);
    glClearColor(previous_clear_color[0], previous_clear_color[1],
                 previous_clear_color[2], previous_clear_color[3]);
    if (previous_blend) glEnable(GL_BLEND);
    if (previous_depth) glEnable(GL_DEPTH_TEST);
    if (previous_scissor) glEnable(GL_SCISSOR_TEST);
  }

 private:
  void ReleaseCurrentFrame() {
    if (current_cv_texture_) {
      CVOpenGLTextureRelease(current_cv_texture_);
      current_cv_texture_ = nullptr;
    }
    if (current_buffer_) {
      CVPixelBufferRelease(current_buffer_);
      current_buffer_ = nullptr;
    }
    has_frame_ = false;
  }

  void BindNewBuffer(CVPixelBufferRef buffer) {
    ReleaseCurrentFrame();
    CVPixelBufferRetain(buffer);
    current_buffer_ = buffer;
    src_width_ = static_cast<int>(CVPixelBufferGetWidth(buffer));
    src_height_ = static_cast<int>(CVPixelBufferGetHeight(buffer));
    has_frame_ = true;

    zero_copy_ = false;
    if (texture_cache_) {
      CVOpenGLTextureRef texture = nullptr;
      CVReturn result = CVOpenGLTextureCacheCreateTextureFromImage(
          kCFAllocatorDefault, texture_cache_, buffer, nullptr, &texture);
      if (result == kCVReturnSuccess && texture) {
        current_cv_texture_ = texture;
        zero_copy_ = true;
        if (!logged_texture_path_) {
          logged_texture_path_ = true;
          const bool has_iosurface = CVPixelBufferGetIOSurface(buffer) != nullptr;
          std::fprintf(stderr,
                       "video demo: frame %dx%d zero-copy texture target=0x%x "
                       "iosurface=%s\n",
                       src_width_, src_height_,
                       static_cast<unsigned>(CVOpenGLTextureGetTarget(texture)),
                       has_iosurface ? "yes" : "no");
        }
        return;
      }
      std::fprintf(stderr,
                   "video demo: CVOpenGLTextureCacheCreateTextureFromImage failed (%d); "
                   "using CPU upload\n",
                   static_cast<int>(result));
    }

    // Fallback: upload BGRA bytes into a regular 2D texture.
    if (CVPixelBufferLockBaseAddress(buffer, kCVPixelBufferLock_ReadOnly) ==
        kCVReturnSuccess) {
      const void* base = CVPixelBufferGetBaseAddress(buffer);
      const size_t bytes_per_row = CVPixelBufferGetBytesPerRow(buffer);
      if (!fallback_texture_) {
        glGenTextures(1, &fallback_texture_);
      }
      GLint previous_tex = 0;
      glGetIntegerv(GL_TEXTURE_BINDING_2D, &previous_tex);
      GLint previous_row_length = 0;
      glGetIntegerv(GL_UNPACK_ROW_LENGTH, &previous_row_length);
      glBindTexture(GL_TEXTURE_2D, fallback_texture_);
      glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
      glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
      glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
      glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
      glPixelStorei(GL_UNPACK_ROW_LENGTH,
                    static_cast<GLint>(bytes_per_row / 4));
      glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, src_width_, src_height_, 0,
                   GL_BGRA, GL_UNSIGNED_INT_8_8_8_8_REV, base);
      glPixelStorei(GL_UNPACK_ROW_LENGTH, previous_row_length);
      glBindTexture(GL_TEXTURE_2D, previous_tex);
      CVPixelBufferUnlockBaseAddress(buffer, kCVPixelBufferLock_ReadOnly);
      if (!logged_texture_path_) {
        logged_texture_path_ = true;
        std::fprintf(stderr,
                     "video demo: frame %dx%d CPU upload fallback texture\n",
                     src_width_, src_height_);
      }
    }
  }

  void DrawVideo(int viewport_width, int viewport_height, int top_inset_px) {
    const int avail_h = viewport_height - top_inset_px;
    if (avail_h <= 0 || src_width_ <= 0 || src_height_ <= 0) {
      return;
    }
    const float scale = std::min(static_cast<float>(viewport_width) / src_width_,
                                 static_cast<float>(avail_h) / src_height_);
    const float dst_w = src_width_ * scale;
    const float dst_h = src_height_ * scale;
    const float dst_x = (viewport_width - dst_w) * 0.5f;
    const float dst_y = (avail_h - dst_h) * 0.5f;

    const float x0 = dst_x / viewport_width * 2.0f - 1.0f;
    const float x1 = (dst_x + dst_w) / viewport_width * 2.0f - 1.0f;
    const float y0 = dst_y / viewport_height * 2.0f - 1.0f;
    const float y1 = (dst_y + dst_h) / viewport_height * 2.0f - 1.0f;

    GLfloat ll[2], lr[2], ur[2], ul[2];
    GLuint texture_target = GL_TEXTURE_2D;
    GLuint texture_name = 0;
    GLuint program = program_2d_;
    if (zero_copy_ && current_cv_texture_) {
      texture_target = CVOpenGLTextureGetTarget(current_cv_texture_);
      texture_name = CVOpenGLTextureGetName(current_cv_texture_);
      CVOpenGLTextureGetCleanTexCoords(current_cv_texture_, ll, lr, ur, ul);
      if (texture_target == GL_TEXTURE_RECTANGLE) {
        program = program_rect_;
      } else {
        texture_target = GL_TEXTURE_2D;
        program = program_2d_;
      }
    } else if (fallback_texture_) {
      texture_target = GL_TEXTURE_2D;
      texture_name = fallback_texture_;
      program = program_2d_;
      ll[0] = 0.0f; ll[1] = 1.0f;
      lr[0] = 1.0f; lr[1] = 1.0f;
      ur[0] = 1.0f; ur[1] = 0.0f;
      ul[0] = 0.0f; ul[1] = 0.0f;
    } else {
      return;
    }

    // Two triangles: BL, BR, TR, BL, TR, TL.
    const float vertices[] = {
        x0, y0, ll[0], ll[1],  x1, y0, lr[0], lr[1],  x1, y1, ur[0], ur[1],
        x0, y0, ll[0], ll[1],  x1, y1, ur[0], ur[1],  x0, y1, ul[0], ul[1],
    };

    glUseProgram(program);
    glActiveTexture(GL_TEXTURE0);
    glBindTexture(texture_target, texture_name);
    const GLint sampler_location = glGetUniformLocation(program, "uTexture");
    if (sampler_location >= 0) {
      glUniform1i(sampler_location, 0);
    }
    glBindVertexArray(vao_);
    glBindBuffer(GL_ARRAY_BUFFER, vbo_);
    glBufferData(GL_ARRAY_BUFFER, sizeof(vertices), vertices, GL_STREAM_DRAW);
    glDrawArrays(GL_TRIANGLES, 0, 6);
    glBindTexture(texture_target, 0);
  }

  bool setup_ = false;
  GLuint program_rect_ = 0;
  GLuint program_2d_ = 0;
  GLuint vao_ = 0;
  GLuint vbo_ = 0;
  CVOpenGLTextureCacheRef texture_cache_ = nullptr;
  CVOpenGLTextureRef current_cv_texture_ = nullptr;
  CVPixelBufferRef current_buffer_ = nullptr;
  GLuint fallback_texture_ = 0;
  int src_width_ = 0;
  int src_height_ = 0;
  bool has_frame_ = false;
  bool zero_copy_ = false;
  bool logged_texture_path_ = false;
};

// Decodes the video file with AVFoundation (hardware decode) into
// IOSurface-backed BGRA CVPixelBuffers and publishes frames at video FPS.
class VideoDecoder {
 public:
  VideoDecoder(NSString* path, FrameMailbox* mailbox)
      : path_(path), mailbox_(mailbox) {}

  ~VideoDecoder() { Stop(); }

  void Start() {
    if (running_.exchange(true)) {
      return;
    }
    if (worker_.joinable()) {
      worker_.join();
    }
    worker_ = std::thread([this] { DecodeLoop(); });
  }

  void Stop() {
    if (!running_.exchange(false)) {
      if (worker_.joinable()) {
        worker_.join();
      }
      return;
    }
    if (worker_.joinable()) {
      worker_.join();
    }
  }

 private:
  void DecodeLoop() {
    while (running_.load()) {
      @autoreleasepool {
        AVURLAsset* asset =
            [AVURLAsset URLAssetWithURL:[NSURL fileURLWithPath:path_]
                                options:nil];
        NSArray<AVAssetTrack*>* tracks =
            [asset tracksWithMediaType:AVMediaTypeVideo];
        AVAssetTrack* track = tracks.firstObject;
        if (!track) {
          std::fprintf(stderr, "video demo: no video track in file\n");
          running_.store(false);
          break;
        }
        float fps = track.nominalFrameRate > 1.0f ? track.nominalFrameRate : 30.0f;
        const auto frame_duration =
            std::chrono::duration<double>(1.0 / static_cast<double>(fps));

        NSError* error = nil;
        AVAssetReader* reader = [[AVAssetReader alloc] initWithAsset:asset
                                                              error:&error];
        if (!reader) {
          std::fprintf(stderr, "video demo: AVAssetReader error: %s\n",
                       error ? error.localizedDescription.UTF8String : "unknown");
          running_.store(false);
          break;
        }
        NSDictionary* settings = @{
          (id)kCVPixelBufferPixelFormatTypeKey : @(kCVPixelFormatType_32BGRA),
          (id)kCVPixelBufferIOSurfacePropertiesKey : @{}
        };
        AVAssetReaderTrackOutput* output =
            [AVAssetReaderTrackOutput assetReaderTrackOutputWithTrack:track
                                                       outputSettings:settings];
        output.alwaysCopiesSampleData = NO;
        if (![reader canAddOutput:output]) {
          std::fprintf(stderr, "video demo: cannot add track output\n");
          running_.store(false);
          break;
        }
        [reader addOutput:output];
        if (![reader startReading]) {
          std::fprintf(stderr, "video demo: reader startReading failed\n");
          running_.store(false);
          break;
        }

        auto next_frame_time = std::chrono::steady_clock::now();
        while (running_.load()) {
          @autoreleasepool {
            CMSampleBufferRef sample = [output copyNextSampleBuffer];
            if (!sample) {
              break;
            }
            CVImageBufferRef image = CMSampleBufferGetImageBuffer(sample);
            if (image) {
              mailbox_->Publish(image);
            }
            CFRelease(sample);
          }
          next_frame_time += std::chrono::duration_cast<std::chrono::steady_clock::duration>(
              frame_duration);
          std::this_thread::sleep_until(next_frame_time);
        }
        [reader cancelReading];
        if (!running_.load()) {
          break;
        }
        // Loop: pause briefly at end before restarting.
        std::this_thread::sleep_for(std::chrono::milliseconds(200));
      }
    }
  }

  NSString* path_;
  FrameMailbox* mailbox_;
  std::atomic<bool> running_{false};
  std::thread worker_;
};

}  // namespace

int main(int argc, char** argv) {
  const char* video_path = nullptr;
  bool smoke = false;
  for (int i = 1; i < argc; ++i) {
    if (std::strcmp(argv[i], "--smoke") == 0) {
      smoke = true;
    } else if (!video_path) {
      video_path = argv[i];
    }
  }
  if (!video_path) {
    std::fprintf(stderr,
                 "usage: slint_video <video-file> [--smoke]\n"
                 "  e.g. slint_video /tmp/neodesk-test.mp4\n");
    return 1;
  }

  slint::BackendRequirements requirements;
  requirements.backend = "winit";
  requirements.renderer = "femtovg";
  requirements.graphics_api = slint::GraphicsAPI::OpenGL;
  requirements.min_opengl_version =
      slint::BackendRequirements::OpenGLVersion{3, 2};
  slint::select_backend(requirements);

  auto window = VideoDemoWindow::create();
  window->set_status(ToSharedString(std::string("Loading ") + video_path));

  auto mailbox = std::make_shared<FrameMailbox>();
  auto renderer = std::make_shared<VideoGLRenderer>();
  NSString* ns_path = [NSString stringWithUTF8String:video_path];
  VideoDecoder decoder(ns_path, mailbox.get());

  slint::Window* slint_window = &window->window();
  std::uint64_t last_taken_sequence = 0;
  auto notifier = slint_window->set_rendering_notifier(
      [renderer_ptr = renderer.get(), mailbox_ptr = mailbox.get(),
       slint_window](slint::RenderingState state, slint::GraphicsAPI api) {
        if (api != slint::GraphicsAPI::OpenGL) {
          return;
        }
        if (state == slint::RenderingState::RenderingSetup) {
          renderer_ptr->Setup();
        } else if (state == slint::RenderingState::BeforeRendering) {
          const auto logical = slint_window->size();
          const float scale = slint_window->scale_factor();
          const int width = static_cast<int>(std::lround(logical.width * scale));
          const int height =
              static_cast<int>(std::lround(logical.height * scale));
          const int top_inset =
              static_cast<int>(std::lround(kTopBarLogicalHeight * scale));
          static std::uint64_t last_seen = 0;
          CVPixelBufferRef frame = mailbox_ptr->TakeIfNewer(last_seen);
          renderer_ptr->Render(width, height, top_inset, frame);
          if (frame) {
            CVPixelBufferRelease(frame);
          }
        } else if (state == slint::RenderingState::RenderingTeardown) {
          renderer_ptr->Teardown();
        }
      });
  if (notifier.has_value()) {
    std::fprintf(stderr, "video demo: set_rendering_notifier failed (%d)\n",
                 static_cast<int>(*notifier));
    return 1;
  }

  std::uint64_t last_requested_sequence = 0;
  bool status_updated = false;
  slint::Timer timer;
  timer.start(slint::TimerMode::Repeated, std::chrono::milliseconds(16), [&] {
    const std::uint64_t seq = mailbox->LatestSequence();
    if (seq != last_requested_sequence) {
      last_requested_sequence = seq;
      if (!status_updated && mailbox->Width() > 0 && mailbox->Height() > 0) {
        status_updated = true;
        window->set_status(ToSharedString(
            std::string("Playing ") + video_path + "  " +
            std::to_string(mailbox->Width()) + "x" +
            std::to_string(mailbox->Height()) +
            "  (Slint + native OpenGL video underlay)"));
      }
      slint_window->request_redraw();
    }
  });

  if (smoke) {
    slint::Timer::single_shot(std::chrono::milliseconds(2500), [] {
      slint::quit_event_loop();
    });
  }

  decoder.Start();
  window->run();
  decoder.Stop();
  timer.stop();
  renderer->Teardown();
  std::fprintf(stderr, "video demo: exited\n");
  return 0;
}
