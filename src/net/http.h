#pragma once

#include <chrono>
#include <cstdint>
#include <map>
#include <string>
#include <string_view>

#include "net/error.h"
#include "net/tcp_socket.h"

namespace neodesk::net {

struct HttpRequest {
  std::string method;
  std::string path;
  std::map<std::string, std::string> headers;
  std::string body;
};

struct HttpResponse {
  int status = 0;
  std::map<std::string, std::string> headers;
  std::string body;
};

// Reads one HTTP/1.1 request (headers + Content-Length body).
Result<HttpRequest> ReadHttpRequest(TcpSocket& socket,
                                    std::chrono::milliseconds timeout);
// Same, using an already-read HTTP request head.
Result<HttpRequest> ReadHttpRequestFromHead(
    TcpSocket& socket, std::string head,
    std::chrono::milliseconds timeout);

Result<void> WriteHttpResponse(TcpSocket& socket, int status,
                               std::string_view content_type,
                               std::string_view body,
                               std::chrono::milliseconds timeout);

// Minimal HTTP/1.1 client (Connection: close) for the control-plane API.
Result<HttpResponse> SendHttpRequest(
    std::string_view method, std::string_view url, std::string_view body,
    std::string_view content_type = "application/json",
    std::chrono::milliseconds timeout = std::chrono::milliseconds{5000});

}  // namespace neodesk::net
