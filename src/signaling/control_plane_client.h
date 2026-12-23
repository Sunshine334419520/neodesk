#pragma once

#include <chrono>
#include <cstdint>
#include <string>
#include <vector>

#include "signaling/error.h"

namespace neodesk::signaling {

struct CreateSessionResult {
  std::string session_id;
  std::string pairing_code;
  std::string host_token;
  std::uint32_t expires_in_sec = 0;
};

struct JoinSessionResult {
  std::string session_id;
  std::string participant_id;
  std::string token;
  std::string role;
  std::string host_id;
  std::string host_name;
};

// Control-plane HTTP client (POST /api/v1/sessions and /join).
class ControlPlaneClient {
 public:
  // base_url examples: "http://127.0.0.1:8080"
  explicit ControlPlaneClient(std::string base_url);

  // Converts a ws://server:port URL to the corresponding http:// base URL.
  static Result<ControlPlaneClient> FromServerUrl(const std::string& server_url);

  Result<CreateSessionResult> CreateSession(
      const std::string& host_id, const std::string& host_name,
      const std::vector<std::string>& capabilities = {"view", "control"},
      std::chrono::milliseconds timeout = std::chrono::milliseconds{5000},
      const std::string& pairing_code = "") const;

  Result<JoinSessionResult> JoinSession(
      const std::string& pairing_code, const std::string& participant_id,
      const std::string& display_name,
      std::chrono::milliseconds timeout = std::chrono::milliseconds{5000}) const;

  const std::string& base_url() const { return base_url_; }

 private:
  std::string base_url_;
};

}  // namespace neodesk::signaling
