#include "net/http.h"

#include <algorithm>
#include <cctype>
#include <sstream>
#include <string>
#include <utility>

#include "net/websocket.h"

namespace neodesk::net {
namespace {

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

std::map<std::string, std::string> ParseHeaderLines(
    const std::string& head) {
  std::map<std::string, std::string> headers;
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
    headers[Lower(Trim(line.substr(0, colon)))] = Trim(line.substr(colon + 1));
  }
  return headers;
}

std::string StatusText(int status) {
  switch (status) {
    case 200:
      return "OK";
    case 201:
      return "Created";
    case 400:
      return "Bad Request";
    case 401:
      return "Unauthorized";
    case 404:
      return "Not Found";
    case 405:
      return "Method Not Allowed";
    case 409:
      return "Conflict";
    case 410:
      return "Gone";
    case 426:
      return "Upgrade Required";
    default:
      return "OK";
  }
}

}  // namespace

Result<HttpRequest> ReadHttpRequest(TcpSocket& socket,
                                    std::chrono::milliseconds timeout) {
  auto head = socket.ReadHttpHead(32 * 1024, timeout);
  if (!head) {
    return head.error();
  }
  return ReadHttpRequestFromHead(socket, std::move(*head), timeout);
}

Result<HttpRequest> ReadHttpRequestFromHead(
    TcpSocket& socket, std::string head,
    std::chrono::milliseconds timeout) {
  std::istringstream stream(head);
  HttpRequest request;
  std::string request_line;
  std::getline(stream, request_line);
  if (!request_line.empty() && request_line.back() == '\r') {
    request_line.pop_back();
  }
  std::istringstream request_parts(request_line);
  std::string version;
  if (!(request_parts >> request.method >> request.path >> version)) {
    return Error{ErrorCode::ProtocolError, "malformed HTTP request line"};
  }
  request.headers = ParseHeaderLines(head);
  auto content_length_it = request.headers.find("content-length");
  if (content_length_it != request.headers.end()) {
    std::size_t length = 0;
    try {
      length = static_cast<std::size_t>(std::stoull(content_length_it->second));
    } catch (...) {
      return Error{ErrorCode::ProtocolError, "invalid Content-Length"};
    }
    if (length > 1024 * 1024) {
      return Error{ErrorCode::ProtocolError, "HTTP body exceeds limit"};
    }
    if (length > 0) {
      auto body = socket.ReadExact(length, timeout);
      if (!body) {
        return body.error();
      }
      request.body.assign(reinterpret_cast<const char*>(body->data()),
                          body->size());
    }
  }
  return request;
}

Result<void> WriteHttpResponse(TcpSocket& socket, int status,
                               std::string_view content_type,
                               std::string_view body,
                               std::chrono::milliseconds timeout) {
  std::string response = "HTTP/1.1 " + std::to_string(status) + " " +
                         StatusText(status) + "\r\n";
  response += "Content-Type: " + std::string(content_type) + "\r\n";
  response += "Content-Length: " + std::to_string(body.size()) + "\r\n";
  response += "Connection: close\r\n\r\n";
  response += body;
  return socket.WriteAll(response, timeout);
}

Result<HttpResponse> SendHttpRequest(std::string_view method, std::string_view url,
                                 std::string_view body,
                                 std::string_view content_type,
                                 std::chrono::milliseconds timeout) {
  auto parsed = ParseHttpUrl(url);
  if (!parsed) {
    return parsed.error();
  }
  if (parsed->tls) {
    return Error{ErrorCode::Unsupported, "https:// is not implemented"};
  }
  auto socket = TcpSocket::Connect(parsed->host, parsed->port, timeout);
  if (!socket) {
    return socket.error();
  }
  std::string request;
  request += std::string(method) + " " + parsed->path + " HTTP/1.1\r\n";
  request += "Host: " + parsed->host;
  if (parsed->port != 80) {
    request += ":" + std::to_string(parsed->port);
  }
  request += "\r\n";
  request += "Content-Type: " + std::string(content_type) + "\r\n";
  request += "Content-Length: " + std::to_string(body.size()) + "\r\n";
  request += "Connection: close\r\n\r\n";
  request += body;
  auto written = socket->WriteAll(request, timeout);
  if (!written) {
    return written.error();
  }
  auto head = socket->ReadHttpHead(32 * 1024, timeout);
  if (!head) {
    return head.error();
  }
  std::istringstream status_stream(*head);
  std::string status_line;
  std::getline(status_stream, status_line);
  std::istringstream status_parts(status_line);
  std::string version;
  HttpResponse response;
  if (!(status_parts >> version >> response.status)) {
    return Error{ErrorCode::ProtocolError, "malformed HTTP response"};
  }
  response.headers = ParseHeaderLines(*head);
  auto content_length_it = response.headers.find("content-length");
  if (content_length_it != response.headers.end()) {
    std::size_t length = 0;
    try {
      length = static_cast<std::size_t>(std::stoull(content_length_it->second));
    } catch (...) {
      return Error{ErrorCode::ProtocolError, "invalid Content-Length"};
    }
    if (length > 1024 * 1024) {
      return Error{ErrorCode::ProtocolError, "HTTP response too large"};
    }
    if (length > 0) {
      auto response_body = socket->ReadExact(length, timeout);
      if (!response_body) {
        return response_body.error();
      }
      response.body.assign(
          reinterpret_cast<const char*>(response_body->data()),
          response_body->size());
    }
  } else {
    // Read until EOF for responses without Content-Length.
    for (;;) {
      std::uint8_t buffer[4096];
      auto chunk = socket->ReadSome(buffer, timeout);
      if (!chunk) {
        if (chunk.error().code == ErrorCode::Closed ||
            chunk.error().code == ErrorCode::Timeout) {
          break;
        }
        return chunk.error();
      }
      response.body.append(reinterpret_cast<const char*>(buffer), *chunk);
      if (response.body.size() > 1024 * 1024) {
        return Error{ErrorCode::ProtocolError, "HTTP response too large"};
      }
    }
  }
  return response;
}

}  // namespace neodesk::net
