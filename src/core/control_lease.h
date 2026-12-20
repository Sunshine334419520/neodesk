#pragma once

#include <chrono>
#include <cstdint>
#include <string>

#include "core/error.h"
#include "core/types.h"

namespace neodesk::core {

using LeaseTimePoint = std::chrono::steady_clock::time_point;

enum class ControlLeaseState {
  Idle,
  Pending,
  Granted,
};

struct LeaseSnapshot {
  ControlLeaseState state = ControlLeaseState::Idle;
  ParticipantId requester;  // valid while Pending
  ParticipantId holder;     // valid while Granted
  LeaseTimePoint granted_at{};
  LeaseTimePoint expires_at{};
  std::uint64_t epoch = 0;
};

// Authoritative control lease state machine (lives on the Host side).
//
//   Idle --Request--> Pending --Approve--> Granted(holder, ttl)
//                         \--Deny--> Idle
//   Granted --Renew(holder)--> Granted (expires_at extended)
//   Granted --Release(holder)/Revoke()/ExpireIfDue(now)--> Idle
//
// Every state-changing transition increments epoch so stale lease messages can
// be detected. Same-state/no-op operations are documented per method.
class ControlLease {
 public:
  explicit ControlLease(
      std::chrono::milliseconds ttl = std::chrono::milliseconds{30000}) noexcept;

  Result<void> Request(const ParticipantId& requester, LeaseTimePoint now);
  Result<void> Approve(LeaseTimePoint now);
  Result<void> Deny();
  Result<void> Renew(const ParticipantId& holder, LeaseTimePoint now);
  Result<void> Release(const ParticipantId& holder, LeaseTimePoint now);
  Result<void> Revoke();

  // If a granted lease is due at now, transitions to Idle and increments epoch.
  // Returns true when the state changed.
  bool ExpireIfDue(LeaseTimePoint now) noexcept;

  // True only when holder currently owns an unexpired lease.
  bool IsGrantedTo(const ParticipantId& participant,
                   LeaseTimePoint now) const noexcept;

  ControlLeaseState state() const noexcept { return state_; }
  LeaseSnapshot snapshot() const;
  std::chrono::milliseconds ttl() const noexcept { return ttl_; }

 private:
  std::chrono::milliseconds ttl_;
  ControlLeaseState state_ = ControlLeaseState::Idle;
  ParticipantId requester_;
  ParticipantId holder_;
  LeaseTimePoint granted_at_{};
  LeaseTimePoint expires_at_{};
  std::uint64_t epoch_ = 0;
};

}  // namespace neodesk::core
