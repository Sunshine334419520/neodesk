#include "ipc/framing.h"

#include <cstring>
#include <utility>

namespace neodesk::ipc {
namespace {

Error InvalidArgument(std::string message) {
  return Error{ErrorCode::InvalidArgument, std::move(message)};
}

Error InvalidMessage(std::string message) {
  return Error{ErrorCode::InvalidMessage, std::move(message)};
}

std::uint32_t ReadLength(const std::uint8_t* bytes) {
  return static_cast<std::uint32_t>(bytes[0]) |
         (static_cast<std::uint32_t>(bytes[1]) << 8) |
         (static_cast<std::uint32_t>(bytes[2]) << 16) |
         (static_cast<std::uint32_t>(bytes[3]) << 24);
}

void WriteLength(std::vector<std::uint8_t>& out, std::uint32_t length) {
  out.push_back(static_cast<std::uint8_t>(length & 0xFF));
  out.push_back(static_cast<std::uint8_t>((length >> 8) & 0xFF));
  out.push_back(static_cast<std::uint8_t>((length >> 16) & 0xFF));
  out.push_back(static_cast<std::uint8_t>((length >> 24) & 0xFF));
}

}  // namespace

Result<std::vector<std::uint8_t>> EncodeFrame(std::string_view payload) {
  if (payload.size() > kMaxFramePayloadBytes) {
    return InvalidArgument("frame payload exceeds maximum size");
  }
  std::vector<std::uint8_t> frame;
  frame.reserve(kFrameHeaderBytes + payload.size());
  WriteLength(frame, static_cast<std::uint32_t>(payload.size()));
  frame.insert(frame.end(),
               reinterpret_cast<const std::uint8_t*>(payload.data()),
               reinterpret_cast<const std::uint8_t*>(payload.data()) +
                   payload.size());
  return frame;
}

Result<std::vector<std::string>> FrameDecoder::Append(
    std::span<const std::uint8_t> bytes) {
  buffer_.insert(buffer_.end(), bytes.begin(), bytes.end());
  std::vector<std::string> frames;
  while (buffer_.size() >= kFrameHeaderBytes) {
    const std::uint32_t length = ReadLength(buffer_.data());
    if (length > kMaxFramePayloadBytes) {
      return InvalidMessage("frame length exceeds maximum size");
    }
    const std::size_t total = kFrameHeaderBytes + static_cast<std::size_t>(length);
    if (buffer_.size() < total) {
      break;
    }
    frames.emplace_back(
        reinterpret_cast<const char*>(buffer_.data() + kFrameHeaderBytes),
        static_cast<std::size_t>(length));
    buffer_.erase(buffer_.begin(),
                  buffer_.begin() + static_cast<std::ptrdiff_t>(total));
  }
  return frames;
}

Result<std::vector<std::string>> FrameDecoder::Append(std::string_view bytes) {
  return Append(std::span<const std::uint8_t>(
      reinterpret_cast<const std::uint8_t*>(bytes.data()), bytes.size()));
}

}  // namespace neodesk::ipc
