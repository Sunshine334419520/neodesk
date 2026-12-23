#pragma once

#include <chrono>
#include <cstdint>
#include <map>
#include <mutex>
#include <string>
#include <vector>

#include "server_error.h"

namespace neodesk::server {

struct SessionCreated {
  std::string session_id;
  std::string pairing_code;
  std::string host_token;
  std::uint32_t expires_in_sec = 0;
};

struct SessionJoined {
  std::string session_id;
  std::string participant_id;
  std::string token;
  std::string role = "controller";
  std::string host_id;
  std::string host_name;
};

struct PeerAuth {
  std::string participant_id;
  std::string role;
};

class SessionRegistry {
 public:
  explicit SessionRegistry(
      std::chrono::milliseconds session_ttl = std::chrono::milliseconds{600000});

  // Optional pairing_code lets the Host own code generation. When empty the
  // registry generates one for backwards compatibility.
  Result<SessionCreated> CreateSession(
      const std::string& host_id, const std::string& host_name,
      const std::vector<std::string>& capabilities,
      const std::string& pairing_code = "");
  Result<SessionJoined> JoinByCode(const std::string& pairing_code,
                                   const std::string& participant_id,
                                   const std::string& display_name);
  Result<PeerAuth> Authenticate(const std::string& session_id,
                                const std::string& participant_id,
                                const std::string& token,
                                const std::string& role);

  // Ends a session (used when the host leaves). Invalidates its pairing code.
  void EndSession(const std::string& session_id);

  std::size_t SessionCount();

 private:
  struct ControllerRecord {
    std::string participant_id;
    std::string display_name;
    std::string token;
  };

  struct SessionRecord {
    std::string session_id;
    std::string host_id;
    std::string host_name;
    std::vector<std::string> host_capabilities;
    std::string host_token;
    std::string pairing_code;
    std::map<std::string, ControllerRecord> controllers;
    bool host_connected = false;
    std::chrono::steady_clock::time_point expires_at;
  };

  void PruneExpiredLocked(std::chrono::steady_clock::time_point now);

  std::chrono::milliseconds session_ttl_;
  std::mutex mutex_;
  std::map<std::string, SessionRecord> sessions_;
  std::map<std::string, std::string> pairing_code_to_session_;
};

}  // namespace neodesk::server
