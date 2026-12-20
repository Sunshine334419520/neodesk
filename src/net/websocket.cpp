#include "net/websocket.h"

#include <algorithm>
#include <array>
#include <cctype>
#include <cstdint>
#include <cstring>
#include <random>
#include <sstream>
#include <string>
#include <vector>

namespace neodesk::net {
namespace {

constexpr std::size_t kMaxMessageBytes = 1024 * 1024;
constexpr std::size_t kMaxHandshakeBytes = 32 * 1024;

Error ProtocolError(std::string message) {
  return Error{ErrorCode::ProtocolError, std::move(message)};
}

Error InvalidArgument(std::string message) {
  return Error{ErrorCode::InvalidArgument, std::move(message)};
}

// --- SHA-1 ---------------------------------------------------------------

std::array<std::uint8_t, 20> Sha1(const std::string& data) {
  std::uint32_t h[5] = {0x67452301, 0xEFCDAB89, 0x98BADCFE, 0x10325476,
                        0xC3D2E1F0};
  std::uint64_t bit_length = static_cast<std::uint64_t>(data.size()) * 8;
  std::string message = data;
  message.push_back(static_cast<char>(0x80));
  while (message.size() % 64 != 56) {
    message.push_back('\0');
  }
  for (int i = 7; i >= 0; --i) {
    message.push_back(static_cast<char>((bit_length >> (i * 8)) & 0xFF));
  }
  auto rol = [](std::uint32_t value, int bits) {
    return (value << bits) | (value >> (32 - bits));
  };
  for (std::size_t chunk = 0; chunk < message.size(); chunk += 64) {
    std::uint32_t w[80];
    for (int i = 0; i < 16; ++i) {
      const auto* p =
          reinterpret_cast<const std::uint8_t*>(message.data() + chunk + i * 4);
      w[i] = (static_cast<std::uint32_t>(p[0]) << 24) |
             (static_cast<std::uint32_t>(p[1]) << 16) |
             (static_cast<std::uint32_t>(p[2]) << 8) |
             static_cast<std::uint32_t>(p[3]);
    }
    for (int i = 16; i < 80; ++i) {
      w[i] = rol(w[i - 3] ^ w[i - 8] ^ w[i - 14] ^ w[i - 16], 1);
    }
    std::uint32_t a = h[0], b = h[1], c = h[2], d = h[3], e = h[4];
    for (int i = 0; i < 80; ++i) {
      std::uint32_t f = 0, k = 0;
      if (i < 20) {
        f = (b & c) | ((~b) & d);
        k = 0x5A827999;
      } else if (i < 40) {
        f = b ^ c ^ d;
        k = 0x6ED9EBA1;
      } else if (i < 60) {
        f = (b & c) | (b & d) | (c & d);
        k = 0x8F1BBCDC;
      } else {
        f = b ^ c ^ d;
        k = 0xCA62C1D6;
      }
      const std::uint32_t temp = rol(a, 5) + f + e + k + w[i];
      e = d;
      d = c;
      c = rol(b, 30);
      b = a;
      a = temp;
    }
    h[0] += a;
    h[1] += b;
    h[2] += c;
    h[3] += d;
    h[4] += e;
  }
  std::array<std::uint8_t, 20> digest;
  for (int i = 0; i < 5; ++i) {
    digest[i * 4] = static_cast<std::uint8_t>((h[i] >> 24) & 0xFF);
    digest[i * 4 + 1] = static_cast<std::uint8_t>((h[i] >> 16) & 0xFF);
    digest[i * 4 + 2] = static_cast<std::uint8_t>((h[i] >> 8) & 0xFF);
    digest[i * 4 + 3] = static_cast<std::uint8_t>(h[i] & 0xFF);
  }
  return digest;
}

std::string Base64Encode(std::span<const std::uint8_t> data) {
  static constexpr char kAlphabet[] =
      "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
  std::string result;
  result.reserve(((data.size() + 2) / 3) * 4);
  for (std::size_t i = 0; i < data.size(); i += 3) {
    const std::uint32_t a = data[i];
    const std::uint32_t b = (i + 1 < data.size()) ? data[i + 1] : 0;
    const std::uint32_t c = (i + 2 < data.size()) ? data[i + 2] : 0;
    const std::uint32_t triple = (a << 16) | (b << 8) | c;
    result.push_back(kAlphabet[(triple >> 18) & 0x3F]);
    result.push_back(kAlphabet[(triple >> 12) & 0x3F]);
    result.push_back(i + 1 < data.size() ? kAlphabet[(triple >> 6) & 0x3F]
                                         : '=');
    result.push_back(i + 2 < data.size() ? kAlphabet[triple & 0x3F] : '=');
  }
  return result;
}

std::string RandomBytesBase64(std::size_t count) {
  std::vector<std::uint8_t> bytes(count);
  std::random_device device;
  for (auto& byte : bytes) {
    byte = static_cast<std::uint8_t>(device());
  }
  return Base64Encode(bytes);
}

std::string RandomMaskKey() {
  std::random_device device;
  std::string key(4, '\0');
  for (int i = 0; i < 4; ++i) {
    key[i] = static_cast<char>(device() & 0xFF);
  }
  return key;
}

std::string Trim(std::string_view text) {
  std::size_t begin = 0;
  while (begin < text.size() &&
         std::isspace(static_cast<unsigned char>(text[begin]))) {
    ++begin;
  }
  std::size_t end = text.size();
  while (end > begin &&
         std::isspace(static_cast<unsigned char>(text[end - 1]))) {
    --end;
  }
  return std::string(text.substr(begin, end - begin));
}

std::string Lower(std::string text) {
  for (char& ch : text) {
    ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
  }
  return text;
}

std::vector<std::pair<std::string, std::string>> ParseHeaders(
    const std::string& head) {
  std::vector<std::pair<std::string, std::string>> headers;
  std::istringstream stream(head);
  std::string line;
  std::getline(stream, line);  // request/status line
  while (std::getline(stream, line)) {
    if (line.size() >= 2 && line.back() == '\r') {
      line.pop_back();
    }
    if (line.empty()) {
      break;
    }
    const std::size_t colon = line.find(':');
    if (colon == std::string::npos) {
      continue;
    }
    headers.emplace_back(Lower(Trim(line.substr(0, colon))),
                         Trim(line.substr(colon + 1)));
  }
  return headers;
}

const std::string* FindHeader(
    const std::vector<std::pair<std::string, std::string>>& headers,
    std::string_view name) {
  for (const auto& [key, value] : headers) {
    if (key == name) {
      return &value;
    }
  }
  return nullptr;
}

std::string AcceptKey(const std::string& key) {
  static constexpr char kGuid[] = "258EAFA5-E914-47DA-95CA-C5AB0DC85B11";
  const std::array<std::uint8_t, 20> digest = Sha1(key + kGuid);
  return Base64Encode(digest);
}

uint16_t ReadU16(const uint8_t* data) {
  return static_cast<uint16_t>((static_cast<uint16_t>(data[0]) << 8) |
                               static_cast<uint16_t>(data[1]));
}

void AppendU16(std::string* out, std::uint16_t value) {
  out->push_back(static_cast<char>((value >> 8) & 0xFF));
  out->push_back(static_cast<char>(value & 0xFF));
}

}  // namespace

Result<WebSocketUrl> ParseWebSocketUrl(std::string_view url) {
  if (url.rfind("ws://", 0) != 0 && url.rfind("wss://", 0) != 0) {
    return InvalidArgument("only ws:// URLs are supported");
  }
  WebSocketUrl parsed;
  const bool tls = url.rfind("wss://", 0) == 0;
  const std::string_view rest = url.substr(tls ? 6 : 5);
  const std::size_t slash = rest.find('/');
  const std::string_view authority =
      slash == std::string_view::npos ? rest : rest.substr(0, slash);
  parsed.path = slash == std::string_view::npos
                    ? "/"
                    : std::string(rest.substr(slash));
  if (authority.empty()) {
    return InvalidArgument("websocket URL host is empty");
  }
  const std::size_t colon = authority.rfind(':');
  if (colon != std::string_view::npos) {
    parsed.host = std::string(authority.substr(0, colon));
    try {
      const int port = std::stoi(std::string(authority.substr(colon + 1)));
      if (port <= 0 || port > 65535) {
        return InvalidArgument("invalid port in URL");
      }
      parsed.port = static_cast<std::uint16_t>(port);
    } catch (...) {
      return InvalidArgument("invalid port in URL");
    }
  } else {
    parsed.host = std::string(authority);
    parsed.port = tls ? 443 : 80;
  }
  parsed.tls = tls;
  if (parsed.tls) {
    return Error{ErrorCode::Unsupported, "wss:// (TLS) is not implemented"};
  }
  return parsed;
}

Result<WebSocketUrl> ParseHttpUrl(std::string_view url) {
  if (url.rfind("http://", 0) != 0) {
    return InvalidArgument("only http:// URLs are supported");
  }
  WebSocketUrl parsed;
  const std::string_view rest = url.substr(7);
  const std::size_t slash = rest.find('/');
  const std::string_view authority =
      slash == std::string_view::npos ? rest : rest.substr(0, slash);
  parsed.path =
      slash == std::string_view::npos ? "/" : std::string(rest.substr(slash));
  if (authority.empty()) {
    return InvalidArgument("http URL host is empty");
  }
  const std::size_t colon = authority.rfind(':');
  if (colon != std::string_view::npos) {
    parsed.host = std::string(authority.substr(0, colon));
    try {
      const int port = std::stoi(std::string(authority.substr(colon + 1)));
      if (port <= 0 || port > 65535) {
        return InvalidArgument("invalid port in URL");
      }
      parsed.port = static_cast<std::uint16_t>(port);
    } catch (...) {
      return InvalidArgument("invalid port in URL");
    }
  } else {
    parsed.host = std::string(authority);
    parsed.port = 80;
  }
  return parsed;
}

WebSocketConnection::WebSocketConnection(TcpSocket socket, bool is_client)
    : socket_(std::move(socket)), is_client_(is_client) {}

Result<void> WebSocketConnection::WriteHttp(
    std::string_view data, std::chrono::milliseconds timeout) {
  return socket_.WriteAll(data, timeout);
}

Result<void> WebSocketConnection::ClientHandshake(
    const WebSocketUrl& url, std::chrono::milliseconds timeout) {
  const std::string key = RandomBytesBase64(16);
  std::string request = "GET " + url.path + " HTTP/1.1\r\n";
  request += "Host: " + url.host;
  if (url.port != 80) {
    request += ":" + std::to_string(url.port);
  }
  request += "\r\n";
  request += "Upgrade: websocket\r\n";
  request += "Connection: Upgrade\r\n";
  request += "Sec-WebSocket-Key: " + key + "\r\n";
  request += "Sec-WebSocket-Version: 13\r\n\r\n";
  auto written = WriteHttp(request, timeout);
  if (!written) {
    return written.error();
  }
  auto head_result = socket_.ReadHttpHead(kMaxHandshakeBytes, timeout);
  if (!head_result) {
    return head_result.error();
  }
  std::istringstream stream(*head_result);
  std::string status_line;
  std::getline(stream, status_line);
  if (status_line.find(" 101 ") == std::string::npos &&
      status_line.find(" 101\r") == std::string::npos) {
    return ProtocolError("websocket upgrade rejected: " + Trim(status_line));
  }
  const auto headers = ParseHeaders(*head_result);
  const std::string* accept = FindHeader(headers, "sec-websocket-accept");
  if (!accept || *accept != AcceptKey(key)) {
    return ProtocolError("invalid Sec-WebSocket-Accept");
  }
  return {};
}

Result<void> WebSocketConnection::ServerHandshake(
    std::chrono::milliseconds timeout) {
  auto head_result = socket_.ReadHttpHead(kMaxHandshakeBytes, timeout);
  if (!head_result) {
    return head_result.error();
  }
  return ServerHandshakeFromHead(*head_result, timeout);
}

Result<void> WebSocketConnection::ServerHandshakeFromHead(
    std::string_view head, std::chrono::milliseconds timeout) {
  std::istringstream stream{std::string(head)};
  std::string request_line;
  std::getline(stream, request_line);
  const auto headers = ParseHeaders(std::string(head));
  const std::string* upgrade = FindHeader(headers, "upgrade");
  const std::string* connection = FindHeader(headers, "connection");
  const std::string* key = FindHeader(headers, "sec-websocket-key");
  const std::string* version = FindHeader(headers, "sec-websocket-version");
  if (!upgrade || Lower(*upgrade) != "websocket" || !connection ||
      Lower(*connection).find("upgrade") == std::string::npos || !key ||
      key->empty()) {
    return ProtocolError("invalid websocket upgrade request");
  }
  if (version && *version != "13") {
    return ProtocolError("unsupported websocket version");
  }
  const std::string response =
      "HTTP/1.1 101 Switching Protocols\r\n"
      "Upgrade: websocket\r\n"
      "Connection: Upgrade\r\n"
      "Sec-WebSocket-Accept: " +
      AcceptKey(*key) + "\r\n\r\n";
  return WriteHttp(response, timeout);
}

Result<void> WebSocketConnection::WriteFrame(WebSocketOpcode opcode,
                                             std::string_view payload) {
  if (closed_.load() && opcode != WebSocketOpcode::Close) {
    return Error{ErrorCode::Closed, "websocket is closed"};
  }
  if (payload.size() > kMaxMessageBytes) {
    return InvalidArgument("websocket payload exceeds limit");
  }
  std::string frame;
  frame.reserve(payload.size() + 14);
  frame.push_back(static_cast<char>(0x80 | static_cast<uint8_t>(opcode)));
  const bool mask = is_client_;
  std::uint8_t length_flag = mask ? 0x80 : 0x00;
  const std::size_t length = payload.size();
  if (length < 126) {
    frame.push_back(static_cast<char>(length_flag |
                                      static_cast<std::uint8_t>(length)));
  } else if (length <= 0xFFFF) {
    frame.push_back(static_cast<char>(length_flag | 126));
    AppendU16(&frame, static_cast<std::uint16_t>(length));
  } else {
    frame.push_back(static_cast<char>(length_flag | 127));
    for (int shift = 56; shift >= 0; shift -= 8) {
      frame.push_back(
          static_cast<char>((static_cast<std::uint64_t>(length) >> shift) & 0xFF));
    }
  }
  if (mask) {
    const std::string mask_key = RandomMaskKey();
    frame += mask_key;
    std::size_t start = frame.size();
    frame.resize(start + payload.size());
    for (std::size_t i = 0; i < payload.size(); ++i) {
      frame[start + i] = static_cast<char>(
          static_cast<std::uint8_t>(payload[i]) ^
          static_cast<std::uint8_t>(mask_key[i % 4]));
    }
  } else {
    frame += payload;
  }
  std::lock_guard<std::mutex> lock(write_mutex_);
  auto result =
      socket_.WriteAll(frame, std::chrono::milliseconds{5000});
  if (!result) {
    closed_.store(true);
  }
  return result;
}

Result<void> WebSocketConnection::SendText(std::string_view text) {
  return WriteFrame(WebSocketOpcode::Text, text);
}

Result<void> WebSocketConnection::SendBinary(
    std::span<const std::uint8_t> data) {
  return WriteFrame(
      WebSocketOpcode::Binary,
      std::string_view(reinterpret_cast<const char*>(data.data()), data.size()));
}

Result<void> WebSocketConnection::SendPing(std::string_view payload) {
  return WriteFrame(WebSocketOpcode::Ping, payload);
}

Result<void> WebSocketConnection::SendPong(std::string_view payload) {
  return WriteFrame(WebSocketOpcode::Pong, payload);
}

Result<void> WebSocketConnection::SendClose(std::uint16_t code,
                                            std::string_view reason) {
  if (closed_.load()) {
    return {};
  }
  std::string payload;
  AppendU16(&payload, code);
  payload += reason;
  const bool first_close = !close_sent_.exchange(true);
  auto result = WriteFrame(WebSocketOpcode::Close, payload);
  closed_.store(true);
  if (first_close && socket_.valid()) {
    socket_.Shutdown();
  }
  return result;
}

Result<WebSocketConnection::Frame> WebSocketConnection::ReadFrame(
    std::chrono::milliseconds timeout) {
  auto header = socket_.ReadExact(2, timeout);
  if (!header) {
    return header.error();
  }
  const auto* bytes = header->data();
  Frame frame;
  frame.fin = (bytes[0] & 0x80) != 0;
  frame.opcode = static_cast<WebSocketOpcode>(bytes[0] & 0x0F);
  const bool masked = (bytes[1] & 0x80) != 0;
  std::uint64_t length = bytes[1] & 0x7F;
  if (length == 126) {
    auto extended = socket_.ReadExact(2, timeout);
    if (!extended) {
      return extended.error();
    }
    length = ReadU16(extended->data());
  } else if (length == 127) {
    auto extended = socket_.ReadExact(8, timeout);
    if (!extended) {
      return extended.error();
    }
    length = 0;
    for (std::uint8_t byte : *extended) {
      length = (length << 8) | byte;
    }
  }
  if (length > kMaxMessageBytes) {
    return ProtocolError("websocket frame exceeds limit");
  }
  std::string mask_key;
  if (masked) {
    auto key = socket_.ReadExact(4, timeout);
    if (!key) {
      return key.error();
    }
    mask_key.assign(reinterpret_cast<const char*>(key->data()), key->size());
  }
  if (length > 0) {
    auto payload = socket_.ReadExact(static_cast<std::size_t>(length), timeout);
    if (!payload) {
      return payload.error();
    }
    if (masked) {
      for (std::size_t i = 0; i < payload->size(); ++i) {
        (*payload)[i] ^= static_cast<std::uint8_t>(mask_key[i % 4]);
      }
    }
    frame.payload.assign(reinterpret_cast<const char*>(payload->data()),
                         payload->size());
  }
  return frame;
}

Result<WebSocketMessage> WebSocketConnection::Receive(
    std::chrono::milliseconds timeout) {
  std::string message;
  WebSocketOpcode message_opcode = WebSocketOpcode::Text;
  bool assembling = false;
  for (;;) {
    auto frame_result = ReadFrame(timeout);
    if (!frame_result) {
      return frame_result.error();
    }
    Frame frame = std::move(*frame_result);
    switch (frame.opcode) {
      case WebSocketOpcode::Ping:
        (void)SendPong(frame.payload);
        continue;
      case WebSocketOpcode::Pong:
        continue;
      case WebSocketOpcode::Close: {
        if (!close_sent_.exchange(true)) {
          (void)WriteFrame(WebSocketOpcode::Close, frame.payload);
        }
        closed_.store(true);
        socket_.Shutdown();
        return Error{ErrorCode::Closed, "websocket closed by peer"};
      }
      case WebSocketOpcode::Text:
      case WebSocketOpcode::Binary:
        if (assembling) {
          return ProtocolError("unexpected new data frame during fragment");
        }
        message_opcode = frame.opcode;
        message = std::move(frame.payload);
        assembling = true;
        if (frame.fin) {
          return WebSocketMessage{message_opcode, std::move(message)};
        }
        break;
      case WebSocketOpcode::Continuation:
        if (!assembling) {
          return ProtocolError("unexpected continuation frame");
        }
        if (message.size() + frame.payload.size() > kMaxMessageBytes) {
          return ProtocolError("websocket message exceeds limit");
        }
        message += frame.payload;
        if (frame.fin) {
          return WebSocketMessage{message_opcode, std::move(message)};
        }
        break;
      default:
        return ProtocolError("unsupported websocket opcode");
    }
  }
}

void WebSocketConnection::Close() {
  if (!closed_.exchange(true)) {
    close_sent_.store(true);
  }
  socket_.Close();
}

Result<std::unique_ptr<WebSocketConnection>> ConnectWebSocket(
    std::string_view url, std::chrono::milliseconds timeout) {
  auto parsed = ParseWebSocketUrl(url);
  if (!parsed) {
    return parsed.error();
  }
  if (parsed->tls) {
    return Error{ErrorCode::Unsupported, "wss:// is not implemented"};
  }
  auto socket = TcpSocket::Connect(parsed->host, parsed->port, timeout);
  if (!socket) {
    return socket.error();
  }
  auto connection = std::make_unique<WebSocketConnection>(std::move(*socket),
                                                          /*is_client=*/true);
  auto handshake = connection->ClientHandshake(*parsed, timeout);
  if (!handshake) {
    return handshake.error();
  }
  return connection;
}

}  // namespace neodesk::net
