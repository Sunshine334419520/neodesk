#include "platform/windows/win_util.h"

#include <d3d11.h>
#include <d3d11_1.h>
#include <dxgi1_2.h>
#include <dxgi1_5.h>
#include <shellscalingapi.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <iterator>
#include <limits>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "platform/screen_capture.h"

namespace neodesk::platform {
namespace {

using Microsoft::WRL::ComPtr;

ScreenCaptureError MakeError(ScreenCaptureErrorCode code, std::string message) {
  return ScreenCaptureError{code, std::move(message)};
}

bool ParseDecimal(const std::string& text, std::uint64_t& value) {
  if (text.empty()) {
    return false;
  }
  std::uint64_t result = 0;
  for (char ch : text) {
    if (ch < '0' || ch > '9') {
      return false;
    }
    const std::uint64_t digit = static_cast<std::uint64_t>(ch - '0');
    if (result > (std::numeric_limits<std::uint64_t>::max() - digit) / 10) {
      return false;
    }
    result = result * 10 + digit;
  }
  value = result;
  return true;
}

std::string MonitorId(HMONITOR monitor) {
  return std::to_string(
      static_cast<unsigned long long>(reinterpret_cast<std::uintptr_t>(monitor)));
}

struct OutputEntry {
  ComPtr<IDXGIAdapter1> adapter;
  ComPtr<IDXGIOutput> output;
  ComPtr<IDXGIOutput1> output1;
  DXGI_OUTPUT_DESC desc{};
};

std::vector<OutputEntry> EnumerateOutputs() {
  std::vector<OutputEntry> entries;
  ComPtr<IDXGIFactory1> factory;
  HRESULT hr = CreateDXGIFactory1(IID_PPV_ARGS(factory.GetAddressOf()));
  if (FAILED(hr)) {
    return entries;
  }
  for (UINT adapter_index = 0;; ++adapter_index) {
    ComPtr<IDXGIAdapter1> adapter;
    hr = factory->EnumAdapters1(adapter_index, adapter.GetAddressOf());
    if (hr == DXGI_ERROR_NOT_FOUND) {
      break;
    }
    if (FAILED(hr)) {
      break;
    }
    for (UINT output_index = 0;; ++output_index) {
      ComPtr<IDXGIOutput> output;
      hr = adapter->EnumOutputs(output_index, output.GetAddressOf());
      if (hr == DXGI_ERROR_NOT_FOUND) {
        break;
      }
      if (FAILED(hr)) {
        break;
      }
      DXGI_OUTPUT_DESC desc{};
      if (FAILED(output->GetDesc(&desc)) || !desc.AttachedToDesktop) {
        continue;
      }
      ComPtr<IDXGIOutput1> output1;
      if (FAILED(output.As(&output1))) {
        continue;
      }
      OutputEntry entry;
      entry.adapter = adapter;
      entry.output = std::move(output);
      entry.output1 = std::move(output1);
      entry.desc = desc;
      entries.push_back(std::move(entry));
    }
  }
  return entries;
}

bool IsPrimaryMonitor(HMONITOR monitor) {
  MONITORINFO info{};
  info.cbSize = sizeof(info);
  if (!GetMonitorInfoW(monitor, &info)) {
    return false;
  }
  return (info.dwFlags & MONITORINFOF_PRIMARY) != 0;
}

std::string DisplayNameForMonitor(HMONITOR monitor, const wchar_t* device_name) {
  std::wstring name =
      device_name && *device_name ? std::wstring(device_name) : L"Display";
  if (device_name && *device_name) {
    DISPLAY_DEVICEW display{};
    display.cb = sizeof(display);
    if (EnumDisplayDevicesW(device_name, 0, &display, 0) &&
        display.DeviceString[0] != L'\0') {
      name = display.DeviceString;
    }
  }
  return win::WideToUtf8(name.c_str());
}

double MonitorScale(HMONITOR monitor) {
  UINT dpi_x = 96;
  UINT dpi_y = 96;
  if (SUCCEEDED(GetDpiForMonitor(monitor, MDT_EFFECTIVE_DPI, &dpi_x,
                                 &dpi_y)) &&
      dpi_y > 0) {
    return static_cast<double>(dpi_y) / 96.0;
  }
  return 1.0;
}

bool IsSupportedDesktopFormat(DXGI_FORMAT format) {
  switch (format) {
    case DXGI_FORMAT_B8G8R8A8_UNORM:
    case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:
    case DXGI_FORMAT_R8G8B8A8_UNORM:
    case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
    case DXGI_FORMAT_R10G10B10A2_UNORM:
      return true;
    default:
      return false;
  }
}

struct Bgra {
  std::uint8_t b = 0;
  std::uint8_t g = 0;
  std::uint8_t r = 0;
};

Bgra ReadPixel(const std::uint8_t* base, int pitch, int x, int y,
               DXGI_FORMAT format) {
  const std::uint8_t* row = base + static_cast<size_t>(y) * pitch;
  if (format == DXGI_FORMAT_B8G8R8A8_UNORM ||
      format == DXGI_FORMAT_B8G8R8A8_UNORM_SRGB) {
    const std::uint8_t* p = row + static_cast<size_t>(x) * 4;
    return Bgra{p[0], p[1], p[2]};
  }
  if (format == DXGI_FORMAT_R8G8B8A8_UNORM ||
      format == DXGI_FORMAT_R8G8B8A8_UNORM_SRGB) {
    const std::uint8_t* p = row + static_cast<size_t>(x) * 4;
    return Bgra{p[2], p[1], p[0]};
  }
  const std::uint32_t packed =
      *reinterpret_cast<const std::uint32_t*>(row + static_cast<size_t>(x) * 4);
  const std::uint32_t r10 = packed & 0x3FFu;
  const std::uint32_t g10 = (packed >> 10) & 0x3FFu;
  const std::uint32_t b10 = (packed >> 20) & 0x3FFu;
  return Bgra{static_cast<std::uint8_t>((b10 * 255u + 511u) / 1023u),
              static_cast<std::uint8_t>((g10 * 255u + 511u) / 1023u),
              static_cast<std::uint8_t>((r10 * 255u + 511u) / 1023u)};
}

struct CursorState {
  std::vector<std::uint8_t> shape;
  DXGI_OUTDUPL_POINTER_SHAPE_INFO info{};
  bool valid = false;
};

void CompositeCursor(std::vector<std::uint8_t>& target, int target_w,
                     int target_h, int source_w, int source_h,
                     const CursorState& cursor,
                     const DXGI_OUTDUPL_POINTER_POSITION& position,
                     const RECT& output_rect) {
  if (!cursor.valid || !position.Visible || cursor.shape.empty()) {
    return;
  }
  if (cursor.info.Width == 0 || cursor.info.Height == 0) {
    return;
  }
  int px = position.Position.x;
  int py = position.Position.y;
  if (px < -static_cast<int>(cursor.info.Width) || px >= source_w ||
      py < -static_cast<int>(cursor.info.Height) || py >= source_h) {
    px -= output_rect.left;
    py -= output_rect.top;
  }
  const double scale_x =
      static_cast<double>(target_w) / static_cast<double>(source_w);
  const double scale_y =
      static_cast<double>(target_h) / static_cast<double>(source_h);
  const int draw_x = static_cast<int>(std::lround(px * scale_x));
  const int draw_y = static_cast<int>(std::lround(py * scale_y));
  const int cursor_w = std::max(
      1, static_cast<int>(std::lround(cursor.info.Width * scale_x)));
  const int cursor_h = std::max(
      1, static_cast<int>(std::lround(cursor.info.Height * scale_y)));
  if (cursor_w <= 0 || cursor_h <= 0) {
    return;
  }

  const auto put_pixel = [&](int x, int y, std::uint8_t b, std::uint8_t g,
                             std::uint8_t r) {
    if (x < 0 || y < 0 || x >= target_w || y >= target_h) {
      return;
    }
    std::uint8_t* p =
        target.data() +
        (static_cast<size_t>(y) * target_w + static_cast<size_t>(x)) * 4;
    p[0] = b;
    p[1] = g;
    p[2] = r;
    p[3] = 0xFF;
  };

  for (int dy = 0; dy < cursor_h; ++dy) {
    const int y = draw_y + dy;
    if (y < 0 || y >= target_h) {
      continue;
    }
    const int cy = std::min(
        static_cast<int>(cursor.info.Height) - 1,
        static_cast<int>(static_cast<long long>(dy) * cursor.info.Height /
                         cursor_h));
    for (int dx = 0; dx < cursor_w; ++dx) {
      const int x = draw_x + dx;
      if (x < 0 || x >= target_w) {
        continue;
      }
      const int cx = std::min(
          static_cast<int>(cursor.info.Width) - 1,
          static_cast<int>(static_cast<long long>(dx) * cursor.info.Width /
                           cursor_w));
      std::uint8_t* dst =
          target.data() +
          (static_cast<size_t>(y) * target_w + static_cast<size_t>(x)) * 4;
      if (cursor.info.Type == DXGI_OUTDUPL_POINTER_SHAPE_TYPE_COLOR) {
        const size_t offset =
            static_cast<size_t>(cy) * cursor.info.Pitch +
            static_cast<size_t>(cx) * 4;
        if (offset + 3 >= cursor.shape.size()) {
          continue;
        }
        const std::uint8_t sb = cursor.shape[offset + 0];
        const std::uint8_t sg = cursor.shape[offset + 1];
        const std::uint8_t sr = cursor.shape[offset + 2];
        const std::uint32_t sa = cursor.shape[offset + 3];
        const std::uint32_t inv = 255 - sa;
        dst[0] = static_cast<std::uint8_t>((sb * sa + dst[0] * inv) / 255);
        dst[1] = static_cast<std::uint8_t>((sg * sa + dst[1] * inv) / 255);
        dst[2] = static_cast<std::uint8_t>((sr * sa + dst[2] * inv) / 255);
        dst[3] = 0xFF;
      } else if (cursor.info.Type ==
                 DXGI_OUTDUPL_POINTER_SHAPE_TYPE_MASKED_COLOR) {
        const size_t offset =
            static_cast<size_t>(cy) * cursor.info.Pitch +
            static_cast<size_t>(cx) * 4;
        if (offset + 3 >= cursor.shape.size()) {
          continue;
        }
        if (cursor.shape[offset + 3] != 0) {
          dst[0] = cursor.shape[offset + 0];
          dst[1] = cursor.shape[offset + 1];
          dst[2] = cursor.shape[offset + 2];
        } else {
          dst[0] = static_cast<std::uint8_t>(255 - dst[0]);
          dst[1] = static_cast<std::uint8_t>(255 - dst[1]);
          dst[2] = static_cast<std::uint8_t>(255 - dst[2]);
        }
        dst[3] = 0xFF;
      } else if (cursor.info.Type ==
                 DXGI_OUTDUPL_POINTER_SHAPE_TYPE_MONOCHROME) {
        const std::uint8_t byte_index = static_cast<std::uint8_t>(cx >> 3);
        const std::uint8_t bit = static_cast<std::uint8_t>(1u << (7 - (cx & 7)));
        const size_t and_offset =
            static_cast<size_t>(cy) * cursor.info.Pitch + byte_index;
        const size_t xor_offset =
            static_cast<size_t>(cursor.info.Height) * cursor.info.Pitch +
            static_cast<size_t>(cy) * cursor.info.Pitch + byte_index;
        if (and_offset >= cursor.shape.size() ||
            xor_offset >= cursor.shape.size()) {
          continue;
        }
        const bool and_bit = (cursor.shape[and_offset] & bit) != 0;
        const bool xor_bit = (cursor.shape[xor_offset] & bit) != 0;
        const std::uint8_t keep = and_bit ? 0xFF : 0x00;
        const std::uint8_t invert = xor_bit ? 0xFF : 0x00;
        put_pixel(x, y, static_cast<std::uint8_t>((dst[0] & keep) ^ invert),
                  static_cast<std::uint8_t>((dst[1] & keep) ^ invert),
                  static_cast<std::uint8_t>((dst[2] & keep) ^ invert));
      }
    }
  }
}

std::vector<std::uint8_t> ConvertToNv12(const std::vector<std::uint8_t>& bgra,
                                        int width, int height) {
  const int chroma_w = width / 2;
  const int chroma_h = height / 2;
  const size_t y_size = static_cast<size_t>(width) * height;
  std::vector<std::uint8_t> nv12(y_size +
                                 static_cast<size_t>(width) * chroma_h);
  std::uint8_t* y_dst = nv12.data();
  std::uint8_t* uv_dst = nv12.data() + y_size;
  const auto clamp = [](int v) -> std::uint8_t {
    return static_cast<std::uint8_t>(std::clamp(v, 0, 255));
  };
  for (int y = 0; y < height; ++y) {
    const std::uint8_t* row =
        bgra.data() + static_cast<size_t>(y) * width * 4;
    std::uint8_t* y_row = y_dst + static_cast<size_t>(y) * width;
    for (int x = 0; x < width; ++x) {
      const int b = row[x * 4 + 0];
      const int g = row[x * 4 + 1];
      const int r = row[x * 4 + 2];
      y_row[x] = clamp(16 + ((66 * r + 129 * g + 25 * b + 128) >> 8));
    }
  }
  for (int cy = 0; cy < chroma_h; ++cy) {
    for (int cx = 0; cx < chroma_w; ++cx) {
      int sum_r = 0;
      int sum_g = 0;
      int sum_b = 0;
      for (int dy = 0; dy < 2; ++dy) {
        const int y = cy * 2 + dy;
        for (int dx = 0; dx < 2; ++dx) {
          const int x = cx * 2 + dx;
          const std::uint8_t* p =
              bgra.data() +
              (static_cast<size_t>(y) * width + static_cast<size_t>(x)) * 4;
          sum_b += p[0];
          sum_g += p[1];
          sum_r += p[2];
        }
      }
      const int r = sum_r / 4;
      const int g = sum_g / 4;
      const int b = sum_b / 4;
      std::uint8_t* uv =
          uv_dst + static_cast<size_t>(cy) * width + static_cast<size_t>(cx) * 2;
      uv[0] = clamp(128 + ((-38 * r - 74 * g + 112 * b + 128) >> 8));
      uv[1] = clamp(128 + ((112 * r - 94 * g - 18 * b + 128) >> 8));
    }
  }
  return nv12;
}

bool RotationSwapsAxes(DXGI_MODE_ROTATION rotation) {
  return rotation == DXGI_MODE_ROTATION_ROTATE90 ||
         rotation == DXGI_MODE_ROTATION_ROTATE270;
}

D3D11_VIDEO_PROCESSOR_ROTATION ToVideoProcessorRotation(
    DXGI_MODE_ROTATION rotation) {
  switch (rotation) {
    case DXGI_MODE_ROTATION_ROTATE90:
      return D3D11_VIDEO_PROCESSOR_ROTATION_90;
    case DXGI_MODE_ROTATION_ROTATE180:
      return D3D11_VIDEO_PROCESSOR_ROTATION_180;
    case DXGI_MODE_ROTATION_ROTATE270:
      return D3D11_VIDEO_PROCESSOR_ROTATION_270;
    default:
      return D3D11_VIDEO_PROCESSOR_ROTATION_IDENTITY;
  }
}

// Maps a normalized coordinate in the oriented (upright) desktop image back to
// the unrotated surface returned by Desktop Duplication.
void MapOrientedToSurface(double u, double v, DXGI_MODE_ROTATION rotation,
                          double& su, double& sv) {
  switch (rotation) {
    case DXGI_MODE_ROTATION_ROTATE90:
      su = v;
      sv = 1.0 - u;
      break;
    case DXGI_MODE_ROTATION_ROTATE180:
      su = 1.0 - u;
      sv = 1.0 - v;
      break;
    case DXGI_MODE_ROTATION_ROTATE270:
      su = 1.0 - v;
      sv = u;
      break;
    default:
      su = u;
      sv = v;
      break;
  }
}

std::uint8_t ClampByte(double value) {
  return static_cast<std::uint8_t>(std::clamp(std::lround(value), 0L, 255L));
}

void Nv12ToBgr(const std::uint8_t* y_plane, const std::uint8_t* uv_plane,
               int width, int x, int y, std::uint8_t& b, std::uint8_t& g,
               std::uint8_t& r) {
  const int yy = y_plane[static_cast<size_t>(y) * width + x];
  const size_t uv_index =
      static_cast<size_t>(y / 2) * width + static_cast<size_t>(x / 2) * 2;
  const int u = uv_plane[uv_index];
  const int v = uv_plane[uv_index + 1];
  const double c = static_cast<double>(yy - 16);
  const double d = static_cast<double>(u - 128);
  const double e = static_cast<double>(v - 128);
  r = ClampByte(1.164383 * c + 1.792741 * e);
  g = ClampByte(1.164383 * c - 0.213249 * d - 0.532909 * e);
  b = ClampByte(1.164383 * c + 2.112402 * d);
}

void BgrToNv12(std::uint8_t* y_plane, std::uint8_t* uv_plane, int width,
               int x, int y, std::uint8_t b, std::uint8_t g, std::uint8_t r) {
  const double rd = r;
  const double gd = g;
  const double bd = b;
  y_plane[static_cast<size_t>(y) * width + x] = ClampByte(
      16.0 + 0.182586 * rd + 0.614231 * gd + 0.062007 * bd);
  const size_t uv_index =
      static_cast<size_t>(y / 2) * width + static_cast<size_t>(x / 2) * 2;
  uv_plane[uv_index] =
      ClampByte(128.0 - 0.100644 * rd - 0.338572 * gd + 0.439216 * bd);
  uv_plane[uv_index + 1] =
      ClampByte(128.0 + 0.439216 * rd - 0.398942 * gd - 0.040274 * bd);
}

void CompositeCursorOnNv12(std::vector<std::uint8_t>& nv12, int target_w,
                           int target_h, int oriented_w, int oriented_h,
                           const CursorState& cursor,
                           const DXGI_OUTDUPL_POINTER_POSITION& position,
                           const RECT& output_rect) {
  if (!cursor.valid || !position.Visible || cursor.shape.empty() ||
      cursor.info.Width == 0 || cursor.info.Height == 0) {
    return;
  }
  int px = position.Position.x;
  int py = position.Position.y;
  if (px < -static_cast<int>(cursor.info.Width) || px >= oriented_w ||
      py < -static_cast<int>(cursor.info.Height) || py >= oriented_h) {
    px -= output_rect.left;
    py -= output_rect.top;
  }
  const double scale_x =
      static_cast<double>(target_w) / static_cast<double>(oriented_w);
  const double scale_y =
      static_cast<double>(target_h) / static_cast<double>(oriented_h);
  const int draw_x = static_cast<int>(std::lround(px * scale_x));
  const int draw_y = static_cast<int>(std::lround(py * scale_y));
  const int cursor_w = std::max(
      1, static_cast<int>(std::lround(cursor.info.Width * scale_x)));
  const int cursor_h = std::max(
      1, static_cast<int>(std::lround(cursor.info.Height * scale_y)));
  if (cursor_w <= 0 || cursor_h <= 0) {
    return;
  }

  const size_t y_size = static_cast<size_t>(target_w) * target_h;
  std::uint8_t* y_plane = nv12.data();
  std::uint8_t* uv_plane = nv12.data() + y_size;
  for (int dy = 0; dy < cursor_h; ++dy) {
    const int y = draw_y + dy;
    if (y < 0 || y >= target_h) {
      continue;
    }
    const int cy = std::min(
        static_cast<int>(cursor.info.Height) - 1,
        static_cast<int>(static_cast<long long>(dy) * cursor.info.Height /
                         cursor_h));
    for (int dx = 0; dx < cursor_w; ++dx) {
      const int x = draw_x + dx;
      if (x < 0 || x >= target_w) {
        continue;
      }
      const int cx = std::min(
          static_cast<int>(cursor.info.Width) - 1,
          static_cast<int>(static_cast<long long>(dx) * cursor.info.Width /
                           cursor_w));
      std::uint8_t b = 0, g = 0, r = 0;
      Nv12ToBgr(y_plane, uv_plane, target_w, x, y, b, g, r);
      if (cursor.info.Type == DXGI_OUTDUPL_POINTER_SHAPE_TYPE_COLOR) {
        const size_t offset =
            static_cast<size_t>(cy) * cursor.info.Pitch +
            static_cast<size_t>(cx) * 4;
        if (offset + 3 >= cursor.shape.size()) {
          continue;
        }
        const std::uint32_t sa = cursor.shape[offset + 3];
        const std::uint32_t inv = 255 - sa;
        b = static_cast<std::uint8_t>(
            (cursor.shape[offset + 0] * sa + b * inv) / 255);
        g = static_cast<std::uint8_t>(
            (cursor.shape[offset + 1] * sa + g * inv) / 255);
        r = static_cast<std::uint8_t>(
            (cursor.shape[offset + 2] * sa + r * inv) / 255);
      } else if (cursor.info.Type ==
                 DXGI_OUTDUPL_POINTER_SHAPE_TYPE_MASKED_COLOR) {
        const size_t offset =
            static_cast<size_t>(cy) * cursor.info.Pitch +
            static_cast<size_t>(cx) * 4;
        if (offset + 3 >= cursor.shape.size()) {
          continue;
        }
        if (cursor.shape[offset + 3] != 0) {
          b = cursor.shape[offset + 0];
          g = cursor.shape[offset + 1];
          r = cursor.shape[offset + 2];
        } else {
          b = static_cast<std::uint8_t>(255 - b);
          g = static_cast<std::uint8_t>(255 - g);
          r = static_cast<std::uint8_t>(255 - r);
        }
      } else if (cursor.info.Type ==
                 DXGI_OUTDUPL_POINTER_SHAPE_TYPE_MONOCHROME) {
        const std::uint8_t byte_index = static_cast<std::uint8_t>(cx >> 3);
        const std::uint8_t bit =
            static_cast<std::uint8_t>(1u << (7 - (cx & 7)));
        const size_t and_offset =
            static_cast<size_t>(cy) * cursor.info.Pitch + byte_index;
        const size_t xor_offset =
            static_cast<size_t>(cursor.info.Height) * cursor.info.Pitch +
            static_cast<size_t>(cy) * cursor.info.Pitch + byte_index;
        if (and_offset >= cursor.shape.size() ||
            xor_offset >= cursor.shape.size()) {
          continue;
        }
        const bool and_bit = (cursor.shape[and_offset] & bit) != 0;
        const bool xor_bit = (cursor.shape[xor_offset] & bit) != 0;
        const std::uint8_t keep = and_bit ? 0xFF : 0x00;
        const std::uint8_t invert = xor_bit ? 0xFF : 0x00;
        b = static_cast<std::uint8_t>((b & keep) ^ invert);
        g = static_cast<std::uint8_t>((g & keep) ^ invert);
        r = static_cast<std::uint8_t>((r & keep) ^ invert);
      } else {
        continue;
      }
      BgrToNv12(y_plane, uv_plane, target_w, x, y, b, g, r);
    }
  }
}

std::uint64_t HashCursorShape(int width, int height, int hotspot_x,
                              int hotspot_y,
                              const std::vector<std::uint8_t>& bgra) {
  std::uint64_t hash = 1469598103934665603ULL;
  const auto mix = [&hash](std::uint8_t byte) {
    hash ^= static_cast<std::uint64_t>(byte);
    hash *= 1099511628211ULL;
  };
  const auto mix_u32 = [&mix](std::uint32_t value) {
    for (int i = 0; i < 4; ++i) {
      mix(static_cast<std::uint8_t>((value >> (8 * i)) & 0xFF));
    }
  };
  mix_u32(static_cast<std::uint32_t>(width));
  mix_u32(static_cast<std::uint32_t>(height));
  mix_u32(static_cast<std::uint32_t>(hotspot_x));
  mix_u32(static_cast<std::uint32_t>(hotspot_y));
  for (std::uint8_t byte : bgra) {
    mix(byte);
  }
  return hash == 0 ? 1 : hash;
}

bool RasterizeCursorShape(const CursorState& cursor,
                          std::vector<std::uint8_t>& out_bgra, int& out_width,
                          int& out_height, int& out_hotspot_x,
                          int& out_hotspot_y) {
  if (!cursor.valid || cursor.shape.empty() || cursor.info.Width == 0 ||
      cursor.info.Height == 0) {
    return false;
  }
  const int width = static_cast<int>(cursor.info.Width);
  const int height = static_cast<int>(cursor.info.Height);
  if (width <= 0 || height <= 0 || width > 128 || height > 128) {
    return false;
  }
  out_width = width;
  out_height = height;
  out_hotspot_x = std::clamp(static_cast<int>(cursor.info.HotSpot.x), 0, width);
  out_hotspot_y = std::clamp(static_cast<int>(cursor.info.HotSpot.y), 0, height);
  out_bgra.assign(static_cast<size_t>(width) * height * 4, 0);
  const int pitch = static_cast<int>(cursor.info.Pitch);
  for (int y = 0; y < height; ++y) {
    for (int x = 0; x < width; ++x) {
      const size_t dst =
          (static_cast<size_t>(y) * width + static_cast<size_t>(x)) * 4;
      std::uint8_t b = 0, g = 0, r = 0, a = 0;
      if (cursor.info.Type == DXGI_OUTDUPL_POINTER_SHAPE_TYPE_COLOR) {
        const size_t offset =
            static_cast<size_t>(y) * pitch + static_cast<size_t>(x) * 4;
        if (offset + 3 >= cursor.shape.size()) {
          continue;
        }
        b = cursor.shape[offset + 0];
        g = cursor.shape[offset + 1];
        r = cursor.shape[offset + 2];
        a = cursor.shape[offset + 3];
      } else if (cursor.info.Type ==
                 DXGI_OUTDUPL_POINTER_SHAPE_TYPE_MASKED_COLOR) {
        const size_t offset =
            static_cast<size_t>(y) * pitch + static_cast<size_t>(x) * 4;
        if (offset + 3 >= cursor.shape.size()) {
          continue;
        }
        if (cursor.shape[offset + 3] != 0) {
          b = cursor.shape[offset + 0];
          g = cursor.shape[offset + 1];
          r = cursor.shape[offset + 2];
          a = 0xFF;
        } else {
          // Invert is approximated as black in the client-side overlay.
          b = g = r = 0;
          a = 0xFF;
        }
      } else if (cursor.info.Type ==
                 DXGI_OUTDUPL_POINTER_SHAPE_TYPE_MONOCHROME) {
        const std::uint8_t byte_index = static_cast<std::uint8_t>(x >> 3);
        const std::uint8_t bit =
            static_cast<std::uint8_t>(1u << (7 - (x & 7)));
        const size_t and_offset =
            static_cast<size_t>(y) * pitch + byte_index;
        const size_t xor_offset =
            static_cast<size_t>(height) * pitch +
            static_cast<size_t>(y) * pitch + byte_index;
        if (and_offset >= cursor.shape.size() ||
            xor_offset >= cursor.shape.size()) {
          continue;
        }
        const bool and_bit = (cursor.shape[and_offset] & bit) != 0;
        const bool xor_bit = (cursor.shape[xor_offset] & bit) != 0;
        if (and_bit && !xor_bit) {
          continue;  // Transparent.
        }
        if (!and_bit && xor_bit) {
          b = g = r = 0xFF;
        } else {
          // Black or inverted pixels are represented as black.
          b = g = r = 0;
        }
        a = 0xFF;
      } else {
        continue;
      }
      out_bgra[dst + 0] = b;
      out_bgra[dst + 1] = g;
      out_bgra[dst + 2] = r;
      out_bgra[dst + 3] = a;
    }
  }
  return true;
}

// GPU BGRA/R10 -> NV12 scaling using the D3D11 video processor. Keeping the
// conversion on the video engine avoids CPU bilinear scaling and a full BGRA
// readback; only the NV12 result is mapped for the software/hardware encoder
// input.
class GpuNv12Converter {
 public:
  bool Initialize(ID3D11Device* device, ID3D11DeviceContext* context) {
    if (!device || !context) {
      return false;
    }
    device_ = device;
    context_ = context;
    if (FAILED(device->QueryInterface(IID_PPV_ARGS(&video_device_))) ||
        FAILED(context->QueryInterface(IID_PPV_ARGS(&video_context_)))) {
      return false;
    }
    video_context_.As(&video_context1_);
    return true;
  }

  bool Convert(ID3D11Texture2D* source, DXGI_FORMAT source_format,
               int source_w, int source_h, int oriented_w, int oriented_h,
               int target_w, int target_h, DXGI_MODE_ROTATION rotation,
               std::vector<std::uint8_t>& out_nv12) {
    if (!video_device_ || !video_context_ || !source) {
      return false;
    }
    if (!EnsureProcessor(source_w, source_h, target_w, target_h)) {
      return false;
    }
    if (!EnsureInputView(source, source_format)) {
      return false;
    }
    if (!EnsureOutputTargets(target_w, target_h)) {
      return false;
    }

    if (!ConfigureStream(source_w, source_h, target_w, target_h, rotation)) {
      return false;
    }

    D3D11_VIDEO_PROCESSOR_STREAM stream{};
    stream.Enable = TRUE;
    stream.pInputSurface = input_view_.Get();
    const HRESULT blt_hr = video_context_->VideoProcessorBlt(
        processor_.Get(), output_view_.Get(), 0, 1, &stream);
    if (FAILED(blt_hr)) {
      return false;
    }
    context_->CopyResource(staging_.Get(), nv12_.Get());
    D3D11_MAPPED_SUBRESOURCE mapped{};
    if (FAILED(context_->Map(staging_.Get(), 0, D3D11_MAP_READ, 0, &mapped)) ||
        !mapped.pData) {
      return false;
    }
    struct Unmap {
      ID3D11DeviceContext* context;
      ID3D11Texture2D* texture;
      ~Unmap() {
        if (context) {
          context->Unmap(texture, 0);
        }
      }
    } unmap{context_.Get(), staging_.Get()};

    const int width = target_w;
    const int height = target_h;
    const int chroma_height = (height + 1) / 2;
    const size_t y_size = static_cast<size_t>(width) * height;
    out_nv12.resize(y_size + static_cast<size_t>(width) * chroma_height);
    const auto* base = static_cast<const std::uint8_t*>(mapped.pData);
    const int pitch = static_cast<int>(mapped.RowPitch);
    for (int y = 0; y < height; ++y) {
      std::memcpy(out_nv12.data() + static_cast<size_t>(y) * width,
                  base + static_cast<size_t>(y) * pitch, width);
    }
    const std::uint8_t* uv_src = base + static_cast<size_t>(pitch) * height;
    std::uint8_t* uv_dst = out_nv12.data() + y_size;
    for (int y = 0; y < chroma_height; ++y) {
      std::memcpy(uv_dst + static_cast<size_t>(y) * width,
                  uv_src + static_cast<size_t>(y) * pitch, width);
    }
    (void)oriented_w;
    (void)oriented_h;
    return true;
  }

  // GPU->GPU path: convert directly into a caller-owned NV12 texture. No
  // staging texture is created and no CPU readback/copy happens.
  bool ConvertToTexture(ID3D11Texture2D* source, DXGI_FORMAT source_format,
                        int source_w, int source_h, int oriented_w,
                        int oriented_h, int target_w, int target_h,
                        DXGI_MODE_ROTATION rotation,
                        ID3D11Texture2D* target) {
    (void)oriented_w;
    (void)oriented_h;
    if (!video_device_ || !video_context_ || !source || !target) {
      return false;
    }
    if (!EnsureProcessor(source_w, source_h, target_w, target_h) ||
        !EnsureInputView(source, source_format) ||
        !ConfigureStream(source_w, source_h, target_w, target_h, rotation)) {
      return false;
    }
    D3D11_VIDEO_PROCESSOR_OUTPUT_VIEW_DESC view_desc{};
    view_desc.ViewDimension = D3D11_VPOV_DIMENSION_TEXTURE2D;
    view_desc.Texture2D.MipSlice = 0;
    ComPtr<ID3D11VideoProcessorOutputView> target_view;
    if (FAILED(video_device_->CreateVideoProcessorOutputView(
            target, enumerator_.Get(), &view_desc,
            target_view.GetAddressOf())) ||
        !target_view) {
      return false;
    }
    D3D11_VIDEO_PROCESSOR_STREAM stream{};
    stream.Enable = TRUE;
    stream.pInputSurface = input_view_.Get();
    if (FAILED(video_context_->VideoProcessorBlt(
            processor_.Get(), target_view.Get(), 0, 1, &stream))) {
      return false;
    }
    // Make sure the blit referencing the duplicated desktop texture is
    // submitted before the caller releases the DDA frame.
    context_->Flush();
    return true;
  }

 private:
  bool ConfigureStream(int source_w, int source_h, int target_w, int target_h,
                       DXGI_MODE_ROTATION rotation) {
    RECT src_rect{0, 0, source_w, source_h};
    RECT dst_rect{0, 0, target_w, target_h};
    video_context_->VideoProcessorSetStreamFrameFormat(
        processor_.Get(), 0, D3D11_VIDEO_FRAME_FORMAT_PROGRESSIVE);
    video_context_->VideoProcessorSetStreamSourceRect(processor_.Get(), 0, TRUE,
                                                      &src_rect);
    video_context_->VideoProcessorSetStreamDestRect(processor_.Get(), 0, TRUE,
                                                    &dst_rect);
    video_context_->VideoProcessorSetOutputTargetRect(processor_.Get(), TRUE,
                                                      &dst_rect);
    const D3D11_VIDEO_PROCESSOR_ROTATION vp_rotation =
        ToVideoProcessorRotation(rotation);
    video_context_->VideoProcessorSetStreamRotation(
        processor_.Get(), 0,
        vp_rotation != D3D11_VIDEO_PROCESSOR_ROTATION_IDENTITY, vp_rotation);
    if (video_context1_) {
      video_context1_->VideoProcessorSetStreamColorSpace1(
          processor_.Get(), 0, DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709);
      video_context1_->VideoProcessorSetOutputColorSpace1(
          processor_.Get(), DXGI_COLOR_SPACE_YCBCR_STUDIO_G22_LEFT_P709);
      video_context1_->VideoProcessorSetStreamAutoProcessingMode(
          processor_.Get(), 0, FALSE);
    } else {
      D3D11_VIDEO_PROCESSOR_COLOR_SPACE in_space{};
      in_space.RGB_Range = 0;
      in_space.YCbCr_Matrix = 1;
      D3D11_VIDEO_PROCESSOR_COLOR_SPACE out_space{};
      out_space.RGB_Range = 0;
      out_space.YCbCr_Matrix = 1;
      video_context_->VideoProcessorSetStreamColorSpace(processor_.Get(), 0,
                                                        &in_space);
      video_context_->VideoProcessorSetOutputColorSpace(processor_.Get(),
                                                        &out_space);
    }
    return true;
  }

  bool EnsureProcessor(int source_w, int source_h, int target_w, int target_h) {
    if (processor_ && processor_source_w_ == source_w &&
        processor_source_h_ == source_h && processor_target_w_ == target_w &&
        processor_target_h_ == target_h) {
      return true;
    }
    processor_.Reset();
    enumerator_.Reset();
    input_view_.Reset();
    output_view_.Reset();
    nv12_.Reset();
    staging_.Reset();
    input_texture_ = nullptr;
    input_format_ = DXGI_FORMAT_UNKNOWN;
    output_target_w_ = 0;
    output_target_h_ = 0;

    D3D11_VIDEO_PROCESSOR_CONTENT_DESC desc{};
    desc.InputFrameFormat = D3D11_VIDEO_FRAME_FORMAT_PROGRESSIVE;
    desc.InputWidth = static_cast<UINT>(source_w);
    desc.InputHeight = static_cast<UINT>(source_h);
    desc.OutputWidth = static_cast<UINT>(target_w);
    desc.OutputHeight = static_cast<UINT>(target_h);
    desc.Usage = D3D11_VIDEO_USAGE_PLAYBACK_NORMAL;
    if (FAILED(video_device_->CreateVideoProcessorEnumerator(
            &desc, enumerator_.GetAddressOf())) ||
        FAILED(video_device_->CreateVideoProcessor(enumerator_.Get(), 0,
                                                   processor_.GetAddressOf()))) {
      processor_.Reset();
      enumerator_.Reset();
      return false;
    }
    processor_source_w_ = source_w;
    processor_source_h_ = source_h;
    processor_target_w_ = target_w;
    processor_target_h_ = target_h;
    return true;
  }

  bool EnsureInputView(ID3D11Texture2D* source, DXGI_FORMAT format) {
    if (input_view_ && input_texture_ == source && input_format_ == format) {
      return true;
    }
    input_view_.Reset();
    D3D11_VIDEO_PROCESSOR_INPUT_VIEW_DESC desc{};
    desc.FourCC = 0;
    desc.ViewDimension = D3D11_VPIV_DIMENSION_TEXTURE2D;
    desc.Texture2D.MipSlice = 0;
    desc.Texture2D.ArraySlice = 0;
    if (FAILED(video_device_->CreateVideoProcessorInputView(
            source, enumerator_.Get(), &desc, input_view_.GetAddressOf()))) {
      input_texture_ = nullptr;
      return false;
    }
    input_texture_ = source;
    input_format_ = format;
    return true;
  }

  bool EnsureOutputTargets(int target_w, int target_h) {
    if (nv12_ && staging_ && output_view_ && output_target_w_ == target_w &&
        output_target_h_ == target_h) {
      return true;
    }
    output_view_.Reset();
    nv12_.Reset();
    staging_.Reset();
    D3D11_TEXTURE2D_DESC desc{};
    desc.Width = static_cast<UINT>(target_w);
    desc.Height = static_cast<UINT>(target_h);
    desc.MipLevels = 1;
    desc.ArraySize = 1;
    desc.Format = DXGI_FORMAT_NV12;
    desc.SampleDesc.Count = 1;
    desc.Usage = D3D11_USAGE_DEFAULT;
    desc.BindFlags = D3D11_BIND_RENDER_TARGET;
    if (FAILED(device_->CreateTexture2D(&desc, nullptr,
                                        nv12_.GetAddressOf()))) {
      return false;
    }
    D3D11_VIDEO_PROCESSOR_OUTPUT_VIEW_DESC view_desc{};
    view_desc.ViewDimension = D3D11_VPOV_DIMENSION_TEXTURE2D;
    view_desc.Texture2D.MipSlice = 0;
    if (FAILED(video_device_->CreateVideoProcessorOutputView(
            nv12_.Get(), enumerator_.Get(), &view_desc,
            output_view_.GetAddressOf()))) {
      nv12_.Reset();
      return false;
    }
    desc.Usage = D3D11_USAGE_STAGING;
    desc.BindFlags = 0;
    desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    if (FAILED(device_->CreateTexture2D(&desc, nullptr,
                                        staging_.GetAddressOf()))) {
      output_view_.Reset();
      nv12_.Reset();
      return false;
    }
    output_target_w_ = target_w;
    output_target_h_ = target_h;
    return true;
  }

  ComPtr<ID3D11Device> device_;
  ComPtr<ID3D11DeviceContext> context_;
  ComPtr<ID3D11VideoDevice> video_device_;
  ComPtr<ID3D11VideoContext> video_context_;
  ComPtr<ID3D11VideoContext1> video_context1_;
  ComPtr<ID3D11VideoProcessorEnumerator> enumerator_;
  ComPtr<ID3D11VideoProcessor> processor_;
  ComPtr<ID3D11VideoProcessorInputView> input_view_;
  ComPtr<ID3D11VideoProcessorOutputView> output_view_;
  ComPtr<ID3D11Texture2D> nv12_;
  ComPtr<ID3D11Texture2D> staging_;
  ID3D11Texture2D* input_texture_ = nullptr;
  DXGI_FORMAT input_format_ = DXGI_FORMAT_UNKNOWN;
  int processor_source_w_ = 0;
  int processor_source_h_ = 0;
  int processor_target_w_ = 0;
  int processor_target_h_ = 0;
  int output_target_w_ = 0;
  int output_target_h_ = 0;
};

// Pool of GPU NV12 textures handed out as ScreenFrame native buffers.
// ScreenFrame::buffer_ref keeps the lease alive; when the last reference is
// released the texture returns to the pool for reuse.
class NativeTexturePool;

class NativeTextureLease final {
 public:
  NativeTextureLease(std::shared_ptr<NativeTexturePool> pool,
                     ComPtr<ID3D11Texture2D> texture, int width, int height);
  ~NativeTextureLease();
  NativeTextureLease(const NativeTextureLease&) = delete;
  NativeTextureLease& operator=(const NativeTextureLease&) = delete;

  ID3D11Texture2D* get() const { return texture_.Get(); }

 private:
  std::shared_ptr<NativeTexturePool> pool_;
  ComPtr<ID3D11Texture2D> texture_;
  int width_ = 0;
  int height_ = 0;
};

class NativeTexturePool final
    : public std::enable_shared_from_this<NativeTexturePool> {
 public:
  static std::shared_ptr<NativeTexturePool> Create(ID3D11Device* device) {
    if (!device) {
      return nullptr;
    }
    return std::shared_ptr<NativeTexturePool>(
        new NativeTexturePool(device));
  }

  std::shared_ptr<NativeTextureLease> Acquire(int width, int height) {
    if (width <= 0 || height <= 0 || !device_) {
      return nullptr;
    }
    ComPtr<ID3D11Texture2D> texture;
    {
      std::lock_guard<std::mutex> lock(mutex_);
      if (width_ != width || height_ != height) {
        free_.clear();
        width_ = width;
        height_ = height;
      }
      if (!free_.empty()) {
        texture = std::move(free_.back());
        free_.pop_back();
      } else {
        D3D11_TEXTURE2D_DESC desc{};
        desc.Width = static_cast<UINT>(width);
        desc.Height = static_cast<UINT>(height);
        desc.MipLevels = 1;
        desc.ArraySize = 1;
        desc.Format = DXGI_FORMAT_NV12;
        desc.SampleDesc.Count = 1;
        desc.Usage = D3D11_USAGE_DEFAULT;
        desc.BindFlags =
            D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
        HRESULT hr = device_->CreateTexture2D(&desc, nullptr,
                                              texture.GetAddressOf());
        if (FAILED(hr)) {
          // Some drivers reject NV12 SRV views; render-target binding alone
          // is sufficient for the VideoProcessor output and CPU readback.
          desc.BindFlags = D3D11_BIND_RENDER_TARGET;
          hr = device_->CreateTexture2D(&desc, nullptr,
                                        texture.GetAddressOf());
        }
        if (FAILED(hr) || !texture) {
          return nullptr;
        }
      }
    }
    return std::make_shared<NativeTextureLease>(shared_from_this(),
                                                std::move(texture), width,
                                                height);
  }

  void Release(ComPtr<ID3D11Texture2D> texture, int width, int height) {
    if (!texture) {
      return;
    }
    std::lock_guard<std::mutex> lock(mutex_);
    if (width == width_ && height == height_ &&
        free_.size() < kMaxPooledTextures) {
      free_.push_back(std::move(texture));
    }
  }

 private:
  explicit NativeTexturePool(ID3D11Device* device) { device_ = device; }
  static constexpr std::size_t kMaxPooledTextures = 3;
  ComPtr<ID3D11Device> device_;
  std::mutex mutex_;
  int width_ = 0;
  int height_ = 0;
  std::vector<ComPtr<ID3D11Texture2D>> free_;
};

NativeTextureLease::NativeTextureLease(
    std::shared_ptr<NativeTexturePool> pool, ComPtr<ID3D11Texture2D> texture,
    int width, int height)
    : pool_(std::move(pool)),
      texture_(std::move(texture)),
      width_(width),
      height_(height) {}

NativeTextureLease::~NativeTextureLease() {
  if (pool_) {
    pool_->Release(std::move(texture_), width_, height_);
  }
}

bool CreateDuplication(const OutputEntry& entry, ID3D11Device* device,
                       ComPtr<IDXGIOutputDuplication>& out) {
  ComPtr<IDXGIOutput5> output5;
  if (SUCCEEDED(entry.output1.As(&output5)) && output5) {
    const DXGI_FORMAT formats[] = {DXGI_FORMAT_B8G8R8A8_UNORM,
                                   DXGI_FORMAT_R10G10B10A2_UNORM};
    HRESULT hr = output5->DuplicateOutput1(
        device, 0, static_cast<UINT>(std::size(formats)), formats,
        out.GetAddressOf());
    if (SUCCEEDED(hr) && out) {
      return true;
    }
    out.Reset();
  }
  return SUCCEEDED(entry.output1->DuplicateOutput(device, out.GetAddressOf())) &&
         out;
}

class DxgiScreenCapturer final : public ScreenCapturer {
 public:
  ~DxgiScreenCapturer() override { Stop(); }

  ScreenCaptureResult<void> Start(const ScreenCaptureConfig& config,
                                  ScreenFrameCallback on_frame,
                                  ScreenCaptureErrorCallback on_error,
                                  ScreenCursorCallback on_cursor) override {
    if (!on_frame) {
      return MakeError(ScreenCaptureErrorCode::InvalidArgument,
                       "screen frame callback must not be empty");
    }
    if (config.max_fps <= 0 || config.max_fps > 240) {
      return MakeError(ScreenCaptureErrorCode::InvalidArgument,
                       "max_fps must be in [1, 240]");
    }
    if (config.max_width < 0 || config.max_height < 0) {
      return MakeError(ScreenCaptureErrorCode::InvalidArgument,
                       "max_width/max_height must not be negative");
    }
    if (config.pixel_format != ScreenFrameFormat::Nv12 &&
        config.pixel_format != ScreenFrameFormat::Bgra8) {
      return MakeError(ScreenCaptureErrorCode::InvalidArgument,
                       "unsupported screen frame format");
    }
    std::uint64_t requested_id = 0;
    if (!config.display_id.empty() &&
        !ParseDecimal(config.display_id, requested_id)) {
      return MakeError(ScreenCaptureErrorCode::InvalidArgument,
                       "display_id must be a decimal monitor identifier");
    }
    bool running = false;
    {
      std::lock_guard<std::mutex> lock(mutex_);
      running = running_;
      if (running) {
        return MakeError(ScreenCaptureErrorCode::InvalidState,
                         "screen capturer is already running");
      }
    }
    auto outputs = EnumerateOutputs();
    if (outputs.empty()) {
      return MakeError(ScreenCaptureErrorCode::NotFound,
                       "no capturable desktop display was found");
    }
    OutputEntry selected;
    bool found = false;
    for (const auto& entry : outputs) {
      if (config.display_id.empty()) {
        if (IsPrimaryMonitor(entry.desc.Monitor)) {
          selected = entry;
          found = true;
          break;
        }
      } else {
        const auto id = reinterpret_cast<std::uintptr_t>(entry.desc.Monitor);
        if (static_cast<std::uint64_t>(id) == requested_id) {
          selected = entry;
          found = true;
          break;
        }
      }
    }
    if (!found && config.display_id.empty()) {
      selected = outputs.front();
      found = true;
    }
    if (!found) {
      return MakeError(ScreenCaptureErrorCode::NotFound,
                       "requested display was not found");
    }

    ComPtr<ID3D11Device> device;
    ComPtr<ID3D11DeviceContext> context;
    D3D_FEATURE_LEVEL feature_level = D3D_FEATURE_LEVEL_11_0;
    const D3D_FEATURE_LEVEL levels[] = {D3D_FEATURE_LEVEL_11_1,
                                        D3D_FEATURE_LEVEL_11_0};
    HRESULT hr = D3D11CreateDevice(
        selected.adapter.Get(), D3D_DRIVER_TYPE_UNKNOWN, nullptr,
        D3D11_CREATE_DEVICE_BGRA_SUPPORT, levels,
        static_cast<UINT>(std::size(levels)), D3D11_SDK_VERSION,
        device.GetAddressOf(), &feature_level, context.GetAddressOf());
    if (FAILED(hr)) {
      return MakeError(ScreenCaptureErrorCode::Failed,
                       "D3D11CreateDevice failed: " + win::FormatHresult(hr));
    }
    ComPtr<IDXGIOutputDuplication> duplication;
    if (!CreateDuplication(selected, device.Get(), duplication)) {
      // Retry through the legacy entry point so an unsupported format list
      // degrades to BGRA instead of failing capture.
      hr = selected.output1->DuplicateOutput(device.Get(),
                                             duplication.GetAddressOf());
      if (FAILED(hr)) {
        const auto code = hr == E_ACCESSDENIED
                              ? ScreenCaptureErrorCode::PermissionDenied
                              : ScreenCaptureErrorCode::Failed;
        return MakeError(code, "DuplicateOutput failed: " +
                                   win::FormatHresult(hr));
      }
    }

    {
      std::lock_guard<std::mutex> lock(mutex_);
      if (running_) {
        return MakeError(ScreenCaptureErrorCode::InvalidState,
                         "screen capturer is already running");
      }
      if (stop_.load()) {
        return MakeError(ScreenCaptureErrorCode::InvalidState,
                         "screen capturer was stopped");
      }
      running_ = true;
      config_ = config;
      on_frame_ = std::move(on_frame);
      on_error_ = std::move(on_error);
      on_cursor_ = std::move(on_cursor);
      stats_ = ScreenCaptureStats{};
      stats_.configured_fps = static_cast<double>(config.max_fps);
      display_id_ = MonitorId(selected.desc.Monitor);
      output_rect_ = selected.desc.DesktopCoordinates;
      rotation_ = selected.desc.Rotation;
      device_ = std::move(device);
      shared_device_ = device_;
      context_ = std::move(context);
      duplication_ = std::move(duplication);
    }
    worker_ = std::thread([this]() { CaptureLoop(); });
    return {};
  }

  void Stop() override {
    {
      std::lock_guard<std::mutex> lock(mutex_);
      stop_.store(true);
    }
    if (worker_.joinable()) {
      worker_.join();
    }
    {
      std::lock_guard<std::mutex> lock(mutex_);
      running_ = false;
      stop_.store(false);
      on_frame_ = nullptr;
      on_error_ = nullptr;
      on_cursor_ = nullptr;
      staging_.Reset();
      duplication_.Reset();
      context_.Reset();
      device_.Reset();
      shared_device_.Reset();
    }
  }

  bool IsRunning() const override {
    std::lock_guard<std::mutex> lock(mutex_);
    return running_;
  }

  std::string NativeDeviceType() const override {
    std::lock_guard<std::mutex> lock(mutex_);
    return running_ && shared_device_ ? std::string("d3d11") : std::string();
  }

  void* NativeDeviceHandle() const override {
    std::lock_guard<std::mutex> lock(mutex_);
    return running_ && shared_device_ ? shared_device_.Get() : nullptr;
  }

  ScreenCaptureConfig Config() const override {
    std::lock_guard<std::mutex> lock(mutex_);
    return config_;
  }

  ScreenCaptureStats Stats() const override {
    std::lock_guard<std::mutex> lock(mutex_);
    return stats_;
  }

 private:
  void EmitError(const ScreenCaptureError& error) {
    ScreenCaptureErrorCallback callback;
    {
      std::lock_guard<std::mutex> lock(mutex_);
      if (stop_.load()) {
        return;
      }
      callback = on_error_;
    }
    if (callback) {
      callback(error);
    }
  }

  void CaptureLoop() {
    ComPtr<IDXGIOutputDuplication> duplication;
    ComPtr<ID3D11Device> device;
    ComPtr<ID3D11DeviceContext> context;
    ScreenCaptureConfig config;
    ScreenFrameCallback on_frame;
    ScreenCursorCallback on_cursor;
    std::string display_id;
    RECT output_rect{};
    DXGI_MODE_ROTATION rotation = DXGI_MODE_ROTATION_IDENTITY;
    {
      std::lock_guard<std::mutex> lock(mutex_);
      duplication = duplication_;
      device = device_;
      context = context_;
      config = config_;
      on_frame = on_frame_;
      on_cursor = on_cursor_;
      display_id = display_id_;
      output_rect = output_rect_;
      rotation = rotation_;
    }
    // The COM resources above are thread-affine only in the sense that the
    // context is used on this single worker thread; clear the shared copies
    // after moving them out.
    {
      std::lock_guard<std::mutex> lock(mutex_);
      duplication_.Reset();
      device_.Reset();
      context_.Reset();
    }

    ComPtr<ID3D11Texture2D> staging;
    DXGI_FORMAT staging_format = DXGI_FORMAT_UNKNOWN;
    UINT staging_width = 0;
    UINT staging_height = 0;
    CursorState cursor;
    std::vector<std::uint8_t> cursor_shape_bgra;
    int cursor_shape_width = 0;
    int cursor_shape_height = 0;
    int cursor_hotspot_x = 0;
    int cursor_hotspot_y = 0;
    std::uint64_t cursor_shape_id = 0;
    bool cursor_shape_changed = false;
    bool cursor_emitted = false;
    bool last_cursor_visible = false;
    int last_cursor_x = 0;
    int last_cursor_y = 0;
    std::uint64_t frame_index = 0;
    std::uint64_t last_delivery_us = 0;
    bool logged_native_frame = false;
    const std::uint64_t interval_us =
        static_cast<std::uint64_t>(1000000.0 / config.max_fps);
    bool logged_format_error = false;

    GpuNv12Converter gpu_converter;
    bool gpu_available =
        config.pixel_format == ScreenFrameFormat::Nv12 &&
        gpu_converter.Initialize(device.Get(), context.Get());
    bool gpu_failed = false;
    std::shared_ptr<NativeTexturePool> texture_pool;
    if (config.prefer_native_gpu_frames && gpu_available && !gpu_failed &&
        config.pixel_format == ScreenFrameFormat::Nv12 &&
        !config.capture_cursor) {
      texture_pool = NativeTexturePool::Create(device.Get());
    }
    // Last desktop frame before cursor compositing, used to serve
    // pointer-only updates without another GPU conversion/readback.
    std::vector<std::uint8_t> last_clean_nv12;
    int last_clean_w = 0;
    int last_clean_h = 0;

    auto deliver_nv12 = [&](std::vector<std::uint8_t>&& nv12, int width,
                            int height,
                            std::chrono::steady_clock::time_point frame_time,
                            std::uint64_t now_us) {
      ++frame_index;
      auto buffer =
          std::make_shared<std::vector<std::uint8_t>>(std::move(nv12));
      ScreenFrame frame;
      frame.width = width;
      frame.height = height;
      frame.format = ScreenFrameFormat::Nv12;
      frame.native_kind = NativeFrameKind::CpuPacked;
      frame.native_handle = nullptr;
      frame.data = buffer->data();
      frame.stride_y = width;
      frame.stride_uv = width;
      frame.frame_index = frame_index;
      frame.timestamp =
          std::chrono::duration_cast<std::chrono::microseconds>(
              frame_time.time_since_epoch());
      frame.display_id = display_id;
      frame.buffer_ref = buffer;
      last_delivery_us = now_us;
      {
        std::lock_guard<std::mutex> lock(mutex_);
        stats_.captured_frames++;
        stats_.delivered_frames++;
        stats_.width = width;
        stats_.height = height;
      }
      if (on_frame) {
        on_frame(frame);
      }
    };

    auto deliver_bgra = [&](std::vector<std::uint8_t>&& bgra, int width,
                            int height,
                            std::chrono::steady_clock::time_point frame_time,
                            std::uint64_t now_us) {
      ++frame_index;
      auto buffer =
          std::make_shared<std::vector<std::uint8_t>>(std::move(bgra));
      ScreenFrame frame;
      frame.width = width;
      frame.height = height;
      frame.format = ScreenFrameFormat::Bgra8;
      frame.native_kind = NativeFrameKind::CpuPacked;
      frame.native_handle = nullptr;
      frame.data = buffer->data();
      frame.data_stride = width * 4;
      frame.frame_index = frame_index;
      frame.timestamp =
          std::chrono::duration_cast<std::chrono::microseconds>(
              frame_time.time_since_epoch());
      frame.display_id = display_id;
      frame.buffer_ref = buffer;
      last_delivery_us = now_us;
      {
        std::lock_guard<std::mutex> lock(mutex_);
        stats_.captured_frames++;
        stats_.delivered_frames++;
        stats_.width = width;
        stats_.height = height;
      }
      if (on_frame) {
        on_frame(frame);
      }
    };

    auto deliver_native_texture = [&](ID3D11Texture2D* texture,
                                      std::shared_ptr<const void> ownership,
                                      int width, int height,
                                      std::chrono::steady_clock::time_point frame_time,
                                      std::uint64_t now_us) {
      ++frame_index;
      ScreenFrame frame;
      frame.width = width;
      frame.height = height;
      frame.format = ScreenFrameFormat::Nv12;
      frame.native_kind = NativeFrameKind::D3D11Texture;
      frame.native_handle = texture;
      frame.buffer_ref = std::move(ownership);
      frame.data = nullptr;
      frame.data_stride = 0;
      frame.stride_y = 0;
      frame.stride_uv = 0;
      frame.frame_index = frame_index;
      frame.timestamp =
          std::chrono::duration_cast<std::chrono::microseconds>(
              frame_time.time_since_epoch());
      frame.display_id = display_id;
      last_delivery_us = now_us;
      if (!logged_native_frame) {
        logged_native_frame = true;
        std::fprintf(stderr,
                     "screen_capture: delivering native D3D11 NV12 frames "
                     "(%dx%d, pooled, no CPU readback)\n",
                     width, height);
      }
      {
        std::lock_guard<std::mutex> lock(mutex_);
        stats_.captured_frames++;
        stats_.delivered_frames++;
        stats_.width = width;
        stats_.height = height;
      }
      if (on_frame) {
        on_frame(frame);
      }
    };

    while (!stop_.load()) {
      DXGI_OUTDUPL_FRAME_INFO frame_info{};
      ComPtr<IDXGIResource> resource;
      HRESULT hr = duplication->AcquireNextFrame(50, &frame_info,
                                                 resource.GetAddressOf());
      if (hr == DXGI_ERROR_WAIT_TIMEOUT) {
        continue;
      }
      if (hr == DXGI_ERROR_ACCESS_LOST) {
        // Desktop mode changed or the session was locked. Release and
        // reacquire the duplication on the same device.
        duplication.Reset();
        last_clean_nv12.clear();
        last_clean_w = 0;
        last_clean_h = 0;
        for (int attempt = 0; attempt < 20 && !stop_.load(); ++attempt) {
          auto outputs = EnumerateOutputs();
          OutputEntry target;
          bool found = false;
          for (const auto& entry : outputs) {
            if (MonitorId(entry.desc.Monitor) == display_id) {
              target = entry;
              found = true;
              break;
            }
          }
          if (!found) {
            break;
          }
          if (CreateDuplication(target, device.Get(), duplication)) {
            rotation = target.desc.Rotation;
            break;
          }
          Sleep(100);
        }
        if (!duplication) {
          EmitError(MakeError(ScreenCaptureErrorCode::Failed,
                              "desktop duplication was lost and could not be "
                              "reacquired"));
          break;
        }
        continue;
      }
      if (FAILED(hr)) {
        EmitError(MakeError(ScreenCaptureErrorCode::Failed,
                            "AcquireNextFrame failed: " +
                                win::FormatHresult(hr)));
        break;
      }

      const auto frame_time = std::chrono::steady_clock::now();

      struct FrameRelease {
        IDXGIOutputDuplication* dup;
        ~FrameRelease() {
          if (dup) {
            dup->ReleaseFrame();
          }
        }
      } release{duplication.Get()};

      // Update cursor shape before any rate-limit skip so the cached shape
      // stays valid.
      if (frame_info.PointerShapeBufferSize > 0) {
        cursor.shape.resize(frame_info.PointerShapeBufferSize);
        UINT required = 0;
        DXGI_OUTDUPL_POINTER_SHAPE_INFO info{};
        hr = duplication->GetFramePointerShape(
            static_cast<UINT>(cursor.shape.size()), cursor.shape.data(),
            &required, &info);
        if (FAILED(hr) && required > cursor.shape.size()) {
          cursor.shape.resize(required);
          hr = duplication->GetFramePointerShape(
              static_cast<UINT>(cursor.shape.size()), cursor.shape.data(),
              &required, &info);
        }
        if (SUCCEEDED(hr)) {
          cursor.info = info;
          cursor.valid = true;
          std::vector<std::uint8_t> rasterized;
          int width = 0;
          int height = 0;
          int hotspot_x = 0;
          int hotspot_y = 0;
          if (RasterizeCursorShape(cursor, rasterized, width, height,
                                   hotspot_x, hotspot_y)) {
            const std::uint64_t id = HashCursorShape(
                width, height, hotspot_x, hotspot_y, rasterized);
            if (id != cursor_shape_id || !cursor_shape_changed) {
              if (id != cursor_shape_id) {
                cursor_shape_changed = true;
              }
              cursor_shape_id = id;
              cursor_shape_bgra = std::move(rasterized);
              cursor_shape_width = width;
              cursor_shape_height = height;
              cursor_hotspot_x = hotspot_x;
              cursor_hotspot_y = hotspot_y;
            }
          }
        } else {
          cursor.valid = false;
        }
      }

      // Emit cursor updates independently of video frame pacing so the
      // controller can draw the pointer at its native update rate.
      if (on_cursor && cursor.valid) {
        const int display_w =
            static_cast<int>(output_rect.right - output_rect.left);
        const int display_h =
            static_cast<int>(output_rect.bottom - output_rect.top);
        const bool visible = frame_info.PointerPosition.Visible != 0;
        const int cursor_x = frame_info.PointerPosition.Position.x;
        const int cursor_y = frame_info.PointerPosition.Position.y;
        const bool changed =
            !cursor_emitted || cursor_shape_changed ||
            visible != last_cursor_visible || cursor_x != last_cursor_x ||
            cursor_y != last_cursor_y;
        if (changed) {
          ScreenCursor event;
          event.visible = visible;
          event.x = cursor_x;
          event.y = cursor_y;
          event.display_width = std::max(1, display_w);
          event.display_height = std::max(1, display_h);
          event.shape_id = cursor_shape_id;
          if (cursor_shape_changed) {
            event.width = cursor_shape_width;
            event.height = cursor_shape_height;
            event.hotspot_x = cursor_hotspot_x;
            event.hotspot_y = cursor_hotspot_y;
            event.bgra = cursor_shape_bgra;
          }
          on_cursor(event);
          cursor_emitted = true;
          cursor_shape_changed = false;
          last_cursor_visible = visible;
          last_cursor_x = cursor_x;
          last_cursor_y = cursor_y;
        }
      }

      const std::uint64_t now_us = win::SteadyNowUs();
      if (last_delivery_us != 0 &&
          now_us < last_delivery_us + interval_us) {
        std::lock_guard<std::mutex> lock(mutex_);
        stats_.dropped_frames++;
        continue;
      }

      // A fresh duplication session may hand out an unpopulated placeholder
      // frame (LastPresentTime == 0, AccumulatedFrames == 0, all-zero pixels)
      // before the first real desktop frame. Only frames with an actual
      // desktop present are used as base images. Pointer-only updates are
      // served from the cached clean NV12 frame when embedded cursor capture
      // is enabled.
      const bool desktop_frame =
          frame_info.AccumulatedFrames > 0 &&
          frame_info.LastPresentTime.QuadPart != 0;
      const bool pointer_only =
          !desktop_frame && frame_info.LastMouseUpdateTime.QuadPart != 0;
      if (!desktop_frame) {
        if (pointer_only && config.capture_cursor &&
            !last_clean_nv12.empty()) {
          std::vector<std::uint8_t> updated = last_clean_nv12;
          CompositeCursorOnNv12(updated, last_clean_w, last_clean_h,
                                last_clean_w, last_clean_h, cursor,
                                frame_info.PointerPosition, output_rect);
          deliver_nv12(std::move(updated), last_clean_w, last_clean_h,
                       frame_time, now_us);
        } else {
          std::lock_guard<std::mutex> lock(mutex_);
          stats_.dropped_frames++;
        }
        continue;
      }

      ComPtr<ID3D11Texture2D> texture;
      hr = resource.As(&texture);
      if (FAILED(hr) || !texture) {
        std::lock_guard<std::mutex> lock(mutex_);
        stats_.dropped_frames++;
        continue;
      }
      D3D11_TEXTURE2D_DESC desc{};
      texture->GetDesc(&desc);
      if (!IsSupportedDesktopFormat(desc.Format)) {
        if (!logged_format_error) {
          logged_format_error = true;
          EmitError(MakeError(ScreenCaptureErrorCode::Failed,
                              "unsupported desktop pixel format " +
                                  std::to_string(static_cast<int>(desc.Format))));
        }
        std::lock_guard<std::mutex> lock(mutex_);
        stats_.dropped_frames++;
        continue;
      }

      const int source_w = static_cast<int>(desc.Width);
      const int source_h = static_cast<int>(desc.Height);
      const int oriented_w = RotationSwapsAxes(rotation) ? source_h : source_w;
      const int oriented_h = RotationSwapsAxes(rotation) ? source_w : source_h;
      double scale = 1.0;
      if (config.max_width > 0 && oriented_w > config.max_width) {
        scale = std::min(scale,
                         static_cast<double>(config.max_width) / oriented_w);
      }
      if (config.max_height > 0 && oriented_h > config.max_height) {
        scale = std::min(scale,
                         static_cast<double>(config.max_height) / oriented_h);
      }
      int target_w =
          std::max(2, static_cast<int>(std::floor(oriented_w * scale)));
      int target_h =
          std::max(2, static_cast<int>(std::floor(oriented_h * scale)));
      target_w &= ~1;
      target_h &= ~1;
      if (target_w < 2) target_w = 2;
      if (target_h < 2) target_h = 2;

      if (gpu_available && !gpu_failed) {
        if (texture_pool && config.prefer_native_gpu_frames &&
            config.pixel_format == ScreenFrameFormat::Nv12 &&
            !config.capture_cursor) {
          std::shared_ptr<NativeTextureLease> lease =
              texture_pool->Acquire(target_w, target_h);
          if (lease &&
              gpu_converter.ConvertToTexture(
                  texture.Get(), desc.Format, source_w, source_h, oriented_w,
                  oriented_h, target_w, target_h, rotation, lease->get())) {
            ID3D11Texture2D* native_texture = lease->get();
            std::shared_ptr<const void> owner(
                lease, static_cast<const void*>(native_texture));
            deliver_native_texture(native_texture, std::move(owner), target_w,
                                   target_h, frame_time, now_us);
            continue;
          }
          // Native GPU path unavailable/unsupported for this device or
          // mode; continue with CPU/GPU-vector fallback paths.
          texture_pool.reset();
        }
        std::vector<std::uint8_t> nv12;
        if (gpu_converter.Convert(
                texture.Get(), desc.Format, source_w, source_h, oriented_w,
                oriented_h, target_w, target_h, rotation, nv12)) {
          if (config.capture_cursor) {
            last_clean_nv12 = nv12;
            last_clean_w = target_w;
            last_clean_h = target_h;
            CompositeCursorOnNv12(nv12, target_w, target_h, oriented_w,
                                  oriented_h, cursor, frame_info.PointerPosition,
                                  output_rect);
          }
          deliver_nv12(std::move(nv12), target_w, target_h, frame_time,
                       now_us);
          continue;
        }
        // Fall back to the CPU path if the video processor is unavailable or
        // rejects this format/mode.
        gpu_failed = true;
      }

      if (!staging || staging_format != desc.Format ||
          staging_width != desc.Width || staging_height != desc.Height) {
        D3D11_TEXTURE2D_DESC staging_desc = desc;
        staging_desc.Usage = D3D11_USAGE_STAGING;
        staging_desc.BindFlags = 0;
        staging_desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        staging_desc.MiscFlags = 0;
        staging_desc.ArraySize = 1;
        staging_desc.MipLevels = 1;
        staging_desc.SampleDesc.Count = 1;
        staging_desc.SampleDesc.Quality = 0;
        staging.Reset();
        hr = device->CreateTexture2D(&staging_desc, nullptr,
                                     staging.GetAddressOf());
        if (FAILED(hr)) {
          EmitError(MakeError(ScreenCaptureErrorCode::Failed,
                              "failed to create staging texture: " +
                                  win::FormatHresult(hr)));
          break;
        }
        staging_format = desc.Format;
        staging_width = desc.Width;
        staging_height = desc.Height;
      }
      context->CopyResource(staging.Get(), texture.Get());
      D3D11_MAPPED_SUBRESOURCE mapped{};
      hr = context->Map(staging.Get(), 0, D3D11_MAP_READ, 0, &mapped);
      if (FAILED(hr) || !mapped.pData) {
        std::lock_guard<std::mutex> lock(mutex_);
        stats_.dropped_frames++;
        continue;
      }
      struct UnmapGuard {
        ID3D11DeviceContext* context;
        ID3D11Texture2D* texture;
        ~UnmapGuard() {
          if (context) {
            context->Unmap(texture, 0);
          }
        }
      } unmap{context.Get(), staging.Get()};

      std::vector<std::uint8_t> bgra(static_cast<size_t>(target_w) *
                                         target_h * 4,
                                     0);
      const int source_pitch = static_cast<int>(mapped.RowPitch);
      const auto* source = static_cast<const std::uint8_t*>(mapped.pData);
      const bool identity = rotation == DXGI_MODE_ROTATION_IDENTITY ||
                            rotation == DXGI_MODE_ROTATION_UNSPECIFIED;
      if (identity && target_w == source_w && target_h == source_h &&
          (desc.Format == DXGI_FORMAT_B8G8R8A8_UNORM ||
           desc.Format == DXGI_FORMAT_B8G8R8A8_UNORM_SRGB)) {
        for (int y = 0; y < target_h; ++y) {
          std::memcpy(bgra.data() + static_cast<size_t>(y) * target_w * 4,
                      source + static_cast<size_t>(y) * source_pitch,
                      static_cast<size_t>(target_w) * 4);
        }
      } else {
        for (int y = 0; y < target_h; ++y) {
          const double v = (static_cast<double>(y) + 0.5) / target_h;
          std::uint8_t* out_row =
              bgra.data() + static_cast<size_t>(y) * target_w * 4;
          for (int x = 0; x < target_w; ++x) {
            const double u = (static_cast<double>(x) + 0.5) / target_w;
            double su = u;
            double sv = v;
            MapOrientedToSurface(u, v, rotation, su, sv);
            const double sx = su * source_w - 0.5;
            const double sy = sv * source_h - 0.5;
            const int x0 =
                std::clamp(static_cast<int>(std::floor(sx)), 0, source_w - 1);
            const int x1 = std::min(source_w - 1, x0 + 1);
            const int y0 =
                std::clamp(static_cast<int>(std::floor(sy)), 0, source_h - 1);
            const int y1 = std::min(source_h - 1, y0 + 1);
            const double fx = std::clamp(sx - x0, 0.0, 1.0);
            const double fy = std::clamp(sy - y0, 0.0, 1.0);
            const Bgra p00 = ReadPixel(source, source_pitch, x0, y0,
                                       desc.Format);
            const Bgra p10 = ReadPixel(source, source_pitch, x1, y0,
                                       desc.Format);
            const Bgra p01 = ReadPixel(source, source_pitch, x0, y1,
                                       desc.Format);
            const Bgra p11 = ReadPixel(source, source_pitch, x1, y1,
                                       desc.Format);
            const auto lerp = [fx, fy](std::uint8_t a, std::uint8_t b,
                                       std::uint8_t c, std::uint8_t d) {
              const double top = a + (b - a) * fx;
              const double bottom = c + (d - c) * fx;
              return static_cast<std::uint8_t>(
                  std::clamp(std::lround(top + (bottom - top) * fy), 0L, 255L));
            };
            out_row[x * 4 + 0] = lerp(p00.b, p10.b, p01.b, p11.b);
            out_row[x * 4 + 1] = lerp(p00.g, p10.g, p01.g, p11.g);
            out_row[x * 4 + 2] = lerp(p00.r, p10.r, p01.r, p11.r);
            out_row[x * 4 + 3] = 0xFF;
          }
        }
      }
      if (config.capture_cursor) {
        CompositeCursor(bgra, target_w, target_h, oriented_w, oriented_h,
                        cursor, frame_info.PointerPosition, output_rect);
      }
      unmap.context->Unmap(unmap.texture, 0);
      unmap.context = nullptr;

      if (config.pixel_format == ScreenFrameFormat::Nv12) {
        deliver_nv12(ConvertToNv12(bgra, target_w, target_h), target_w,
                     target_h, frame_time, now_us);
      } else {
        deliver_bgra(std::move(bgra), target_w, target_h, frame_time,
                     now_us);
      }
    }
  }

  mutable std::mutex mutex_;
  bool running_ = false;
  std::atomic<bool> stop_{false};
  ScreenCaptureConfig config_;
  ScreenFrameCallback on_frame_;
  ScreenCaptureErrorCallback on_error_;
  ScreenCursorCallback on_cursor_;
  ScreenCaptureStats stats_;
  std::string display_id_;
  RECT output_rect_{};
  DXGI_MODE_ROTATION rotation_ = DXGI_MODE_ROTATION_IDENTITY;
  ComPtr<ID3D11Device> device_;
  ComPtr<ID3D11Device> shared_device_;
  ComPtr<ID3D11DeviceContext> context_;
  ComPtr<IDXGIOutputDuplication> duplication_;
  ComPtr<ID3D11Texture2D> staging_;
  std::thread worker_;
};

}  // namespace

ScreenCaptureResult<std::vector<DisplayInfo>> ListDisplays() {
  auto outputs = EnumerateOutputs();
  std::vector<DisplayInfo> displays;
  displays.reserve(outputs.size());
  for (const auto& entry : outputs) {
    DisplayInfo info;
    info.id = MonitorId(entry.desc.Monitor);
    MONITORINFOEXW monitor_info{};
    monitor_info.cbSize = sizeof(monitor_info);
    const bool have_monitor =
        GetMonitorInfoW(entry.desc.Monitor, &monitor_info) != FALSE;
    info.name = DisplayNameForMonitor(
        entry.desc.Monitor, have_monitor ? monitor_info.szDevice : nullptr);
    const RECT& rect = entry.desc.DesktopCoordinates;
    info.x = rect.left;
    info.y = rect.top;
    info.width = rect.right - rect.left;
    info.height = rect.bottom - rect.top;
    info.pixel_width = info.width;
    info.pixel_height = info.height;
    info.scale_factor = MonitorScale(entry.desc.Monitor);
    info.primary = IsPrimaryMonitor(entry.desc.Monitor);
    if (info.width > 0 && info.height > 0) {
      displays.push_back(std::move(info));
    }
  }
  if (displays.empty()) {
    return MakeError(ScreenCaptureErrorCode::NotFound,
                     "no capturable desktop display was found");
  }
  return displays;
}

bool HasScreenCapturePermission() { return true; }

bool RequestScreenCapturePermission() { return true; }

ScreenCaptureResult<std::unique_ptr<ScreenCapturer>> CreateScreenCapturer() {
  return std::unique_ptr<ScreenCapturer>(new DxgiScreenCapturer());
}

}  // namespace neodesk::platform
