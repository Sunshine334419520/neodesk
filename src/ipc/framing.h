#pragma once

#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "ipc/error.h"

namespace neodesk::ipc {

// Local IPC wire framing: 4-byte little-endian payload length + payload bytes.
inline constexpr std::size_t kFrameHeaderBytes = 4;
inline constexpr std::size_t kMaxFramePayloadBytes = 1024 * 1024;  // 1 MiB

Result<std::vector<std::uint8_t>> EncodeFrame(std::string_view payload);

// Streaming frame decoder: accepts arbitrary byte chunks and returns every
// complete payload contained in the buffer so far.
class FrameDecoder {
 public:
  Result<std::vector<std::string>> Append(
      std::span<const std::uint8_t> bytes);
  Result<std::vector<std::string>> Append(std::string_view bytes);

  std::size_t BufferedBytes() const noexcept { return buffer_.size(); }
  void Clear() noexcept { buffer_.clear(); }

 private:
  std::vector<std::uint8_t> buffer_;
};

}  // namespace neodesk::ipc
