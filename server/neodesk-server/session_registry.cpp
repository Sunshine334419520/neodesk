#include "session_registry.h"

#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <string>
#include <string_view>
#include <utility>

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <bcrypt.h>
#else
#include <fcntl.h>
#include <unistd.h>
#endif

namespace neodesk::server {
namespace {

std::string RandomHex(std::size_t bytes) {
  std::vector<std::uint8_t> data(bytes);
  bool filled_ok = false;
#if defined(_WIN32)
  filled_ok = ::BCryptGenRandom(
                  nullptr, data.data(), static_cast<ULONG>(data.size()),
                  BCRYPT_USE_SYSTEM_PREFERRED_RNG) == 0;
#else
  const int fd = ::open("/dev/urandom", O_RDONLY | O_CLOEXEC);
  if (fd >= 0) {
    std::size_t filled = 0;
    while (filled < data.size()) {
      const ssize_t n = ::read(fd, data.data() + filled, data.size() - filled);
      if (n <= 0) {
        break;
      }
      filled += static_cast<std::size_t>(n);
    }
    ::close(fd);
    filled_ok = filled == data.size();
  }
#endif
  if (!filled_ok) {
    for (auto& byte : data) {
      byte = static_cast<std::uint8_t>(std::rand() & 0xFF);
    }
  }
  static constexpr char kHex[] = "0123456789abcdef";
  std::string result;
  result.reserve(data.size() * 2);
  for (std::uint8_t byte : data) {
    result.push_back(kHex[byte >> 4]);
    result.push_back(kHex[byte & 0x0F]);
  }
  return result;
}

std::string GeneratePairingCode() {
  static constexpr char kAlphabet[] = "ABCDEFGHJKLMNPQRSTUVWXYZ23456789";
  std::string code;
  const std::string random = RandomHex(8);
  for (std::size_t i = 0; i < 6; ++i) {
    const int value = std::stoi(random.substr(i * 2, 2), nullptr, 16);
    code.push_back(kAlphabet[value % (sizeof(kAlphabet) - 1)]);
  }
  return code;
}

bool ConstantTimeEquals(const std::string& a, const std::string& b) {
  if (a.size() != b.size()) {
    return false;
  }
  unsigned char diff = 0;
  for (std::size_t i = 0; i < a.size(); ++i) {
    diff |= static_cast<unsigned char>(a[i] ^ b[i]);
  }
  return diff == 0;
}

std::string NormalizeCode(std::string code) {
  for (char& ch : code) {
    ch = static_cast<char>(std::toupper(static_cast<unsigned char>(ch)));
  }
  return code;
}

bool IsValidPairingCode(const std::string& code) {
  static constexpr const char* kAlphabet = "ABCDEFGHJKLMNPQRSTUVWXYZ23456789";
  if (code.size() != 6) {
    return false;
  }
  for (const char ch : code) {
    if (std::string_view(kAlphabet).find(ch) == std::string_view::npos) {
      return false;
    }
  }
  return true;
}

}  // namespace

SessionRegistry::SessionRegistry(std::chrono::milliseconds session_ttl)
    : session_ttl_(session_ttl.count() > 0 ? session_ttl
                                          : std::chrono::milliseconds{600000}) {}

void SessionRegistry::PruneExpiredLocked(
    std::chrono::steady_clock::time_point now) {
  for (auto it = sessions_.begin(); it != sessions_.end();) {
    if (!it->second.host_connected && it->second.expires_at <= now) {
      pairing_code_to_session_.erase(it->second.pairing_code);
      it = sessions_.erase(it);
    } else {
      ++it;
    }
  }
}

Result<SessionCreated> SessionRegistry::CreateSession(
    const std::string& host_id, const std::string& host_name,
    const std::vector<std::string>& capabilities,
    const std::string& pairing_code) {
  if (host_id.empty()) {
    return Error{ErrorCode::InvalidArgument, "host_id must not be empty"};
  }
  std::string requested_code = NormalizeCode(pairing_code);
  if (!requested_code.empty() && !IsValidPairingCode(requested_code)) {
    return Error{ErrorCode::InvalidArgument,
                 "pairing_code must be 6 characters from the supported alphabet"};
  }
  std::lock_guard<std::mutex> lock(mutex_);
  const auto now = std::chrono::steady_clock::now();
  PruneExpiredLocked(now);
  SessionRecord record;
  record.session_id = "sess-" + RandomHex(8);
  record.host_id = host_id;
  record.host_name = host_name.empty() ? host_id : host_name;
  record.host_capabilities = capabilities;
  record.host_token = RandomHex(32);
  if (!requested_code.empty()) {
    if (pairing_code_to_session_.find(requested_code) !=
        pairing_code_to_session_.end()) {
      return Error{ErrorCode::Conflict, "pairing code already in use"};
    }
    record.pairing_code = std::move(requested_code);
  } else {
    do {
      record.pairing_code = GeneratePairingCode();
    } while (pairing_code_to_session_.find(record.pairing_code) !=
             pairing_code_to_session_.end());
  }
  record.expires_at = now + session_ttl_;

  SessionCreated created;
  created.session_id = record.session_id;
  created.pairing_code = record.pairing_code;
  created.host_token = record.host_token;
  created.expires_in_sec = static_cast<std::uint32_t>(
      std::chrono::duration_cast<std::chrono::seconds>(session_ttl_).count());
  pairing_code_to_session_[record.pairing_code] = record.session_id;
  sessions_[record.session_id] = std::move(record);
  return created;
}

Result<SessionJoined> SessionRegistry::JoinByCode(
    const std::string& pairing_code, const std::string& participant_id,
    const std::string& display_name) {
  if (pairing_code.empty()) {
    return Error{ErrorCode::InvalidArgument, "pairing_code must not be empty"};
  }
  const std::string code = NormalizeCode(pairing_code);
  std::lock_guard<std::mutex> lock(mutex_);
  const auto now = std::chrono::steady_clock::now();
  PruneExpiredLocked(now);
  auto mapping = pairing_code_to_session_.find(code);
  if (mapping == pairing_code_to_session_.end()) {
    return Error{ErrorCode::NotFound, "invalid or expired pairing code"};
  }
  auto session_it = sessions_.find(mapping->second);
  if (session_it == sessions_.end()) {
    return Error{ErrorCode::NotFound, "session not found"};
  }
  SessionRecord& record = session_it->second;
  // Pairing codes are reusable by multiple participants while the session is
  // alive; each join gets its own participant identity and token.
  std::string base = participant_id.empty()
                         ? ("participant-" + RandomHex(4))
                         : participant_id;
  std::string participant = base;
  if (participant == record.host_id ||
      record.controllers.find(participant) != record.controllers.end()) {
    do {
      participant = base + "-" + RandomHex(2);
    } while (participant == record.host_id ||
             record.controllers.find(participant) != record.controllers.end());
  }
  ControllerRecord controller;
  controller.participant_id = participant;
  controller.display_name = display_name.empty() ? participant : display_name;
  controller.token = RandomHex(32);
  record.controllers.emplace(participant, controller);

  SessionJoined joined;
  joined.session_id = record.session_id;
  joined.participant_id = controller.participant_id;
  joined.token = controller.token;
  joined.role = "controller";
  joined.host_id = record.host_id;
  joined.host_name = record.host_name;
  return joined;
}

Result<PeerAuth> SessionRegistry::Authenticate(
    const std::string& session_id, const std::string& participant_id,
    const std::string& token, const std::string& role) {
  if (session_id.empty() || participant_id.empty() || token.empty() ||
      role.empty()) {
    return Error{ErrorCode::InvalidArgument,
                 "session, participant, token and role are required"};
  }
  std::lock_guard<std::mutex> lock(mutex_);
  const auto now = std::chrono::steady_clock::now();
  PruneExpiredLocked(now);
  auto it = sessions_.find(session_id);
  if (it == sessions_.end()) {
    return Error{ErrorCode::Unauthorized, "session not found or expired"};
  }
  SessionRecord& record = it->second;
  if (role == "host" && participant_id == record.host_id &&
      ConstantTimeEquals(token, record.host_token)) {
    record.host_connected = true;
    return PeerAuth{record.host_id, "host"};
  }
  if (role == "controller") {
    auto controller_it = record.controllers.find(participant_id);
    if (controller_it != record.controllers.end() &&
        ConstantTimeEquals(token, controller_it->second.token)) {
      return PeerAuth{controller_it->second.participant_id, "controller"};
    }
  }
  return Error{ErrorCode::Unauthorized, "invalid participant credentials"};
}

void SessionRegistry::EndSession(const std::string& session_id) {
  std::lock_guard<std::mutex> lock(mutex_);
  auto it = sessions_.find(session_id);
  if (it == sessions_.end()) {
    return;
  }
  pairing_code_to_session_.erase(it->second.pairing_code);
  sessions_.erase(it);
}

std::size_t SessionRegistry::SessionCount() {
  std::lock_guard<std::mutex> lock(mutex_);
  PruneExpiredLocked(std::chrono::steady_clock::now());
  return sessions_.size();
}

}  // namespace neodesk::server
