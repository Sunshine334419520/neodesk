#include "core/control_lease.h"

#include <utility>

namespace neodesk::core {

ControlLease::ControlLease(std::chrono::milliseconds ttl) noexcept
    : ttl_(ttl.count() > 0 ? ttl : std::chrono::milliseconds{30000}) {}

Result<void> ControlLease::Request(const ParticipantId& requester,
                                   LeaseTimePoint now) {
  if (requester.empty()) {
    return Error{ErrorCode::InvalidArgument, "requester must not be empty"};
  }
  ExpireIfDue(now);
  if (state_ != ControlLeaseState::Idle) {
    return Error{ErrorCode::InvalidState,
                 "control lease is not idle"};
  }
  state_ = ControlLeaseState::Pending;
  requester_ = requester;
  holder_.clear();
  granted_at_ = {};
  expires_at_ = {};
  ++epoch_;
  return {};
}

Result<void> ControlLease::Approve(LeaseTimePoint now) {
  if (state_ != ControlLeaseState::Pending) {
    return Error{ErrorCode::InvalidState, "no pending control request"};
  }
  state_ = ControlLeaseState::Granted;
  holder_ = std::move(requester_);
  requester_.clear();
  granted_at_ = now;
  expires_at_ = now + ttl_;
  ++epoch_;
  return {};
}

Result<void> ControlLease::Deny() {
  if (state_ != ControlLeaseState::Pending) {
    return Error{ErrorCode::InvalidState, "no pending control request"};
  }
  state_ = ControlLeaseState::Idle;
  requester_.clear();
  ++epoch_;
  return {};
}

Result<void> ControlLease::Renew(const ParticipantId& holder,
                                 LeaseTimePoint now) {
  if (state_ != ControlLeaseState::Granted || holder_ != holder) {
    return Error{ErrorCode::PermissionDenied,
                 "participant does not hold the control lease"};
  }
  if (now >= expires_at_) {
    ExpireIfDue(now);
    return Error{ErrorCode::InvalidState, "control lease has expired"};
  }
  expires_at_ = now + ttl_;
  return {};
}

Result<void> ControlLease::Release(const ParticipantId& holder,
                                   LeaseTimePoint now) {
  if (state_ != ControlLeaseState::Granted || holder_ != holder) {
    return Error{ErrorCode::PermissionDenied,
                 "participant does not hold the control lease"};
  }
  if (now >= expires_at_) {
    ExpireIfDue(now);
    return Error{ErrorCode::InvalidState, "control lease has expired"};
  }
  state_ = ControlLeaseState::Idle;
  holder_.clear();
  granted_at_ = {};
  expires_at_ = {};
  ++epoch_;
  return {};
}

Result<void> ControlLease::Revoke() {
  if (state_ == ControlLeaseState::Idle) {
    return {};
  }
  state_ = ControlLeaseState::Idle;
  requester_.clear();
  holder_.clear();
  granted_at_ = {};
  expires_at_ = {};
  ++epoch_;
  return {};
}

bool ControlLease::ExpireIfDue(LeaseTimePoint now) noexcept {
  if (state_ != ControlLeaseState::Granted || now < expires_at_) {
    return false;
  }
  state_ = ControlLeaseState::Idle;
  holder_.clear();
  granted_at_ = {};
  expires_at_ = {};
  ++epoch_;
  return true;
}

bool ControlLease::IsGrantedTo(const ParticipantId& participant,
                               LeaseTimePoint now) const noexcept {
  return state_ == ControlLeaseState::Granted && holder_ == participant &&
         now < expires_at_;
}

LeaseSnapshot ControlLease::snapshot() const {
  LeaseSnapshot snapshot;
  snapshot.state = state_;
  snapshot.requester = requester_;
  snapshot.holder = holder_;
  snapshot.granted_at = granted_at_;
  snapshot.expires_at = expires_at_;
  snapshot.epoch = epoch_;
  return snapshot;
}

}  // namespace neodesk::core
