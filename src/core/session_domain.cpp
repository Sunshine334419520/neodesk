#include "core/session_domain.h"

#include <utility>

namespace neodesk::core {

SessionDomain::SessionDomain(SessionId session_id,
                             std::chrono::milliseconds lease_ttl)
    : session_id_(std::move(session_id)), lease_(lease_ttl) {}

Result<void> SessionDomain::AddParticipant(const Participant& participant) {
  if (participant.id.empty()) {
    return Error{ErrorCode::InvalidArgument,
                 "participant id must not be empty"};
  }
  if (participants_.find(participant.id) != participants_.end()) {
    return Error{ErrorCode::InvalidArgument,
                 "participant already exists in session"};
  }
  participants_.emplace(participant.id, participant);
  return {};
}

Result<void> SessionDomain::RemoveParticipant(
    const ParticipantId& participant_id) {
  auto it = participants_.find(participant_id);
  if (it == participants_.end()) {
    return Error{ErrorCode::NotFound, "participant not found"};
  }
  if (IsLeaseRelated(participant_id)) {
    lease_.Revoke();
  }
  participants_.erase(it);
  return {};
}

Result<void> SessionDomain::SetParticipantConnected(
    const ParticipantId& participant_id, bool connected) {
  Participant* participant = MutableParticipant(participant_id);
  if (!participant) {
    return Error{ErrorCode::NotFound, "participant not found"};
  }
  participant->connected = connected;
  // A disconnected participant loses any pending request or active lease.
  if (!connected && IsLeaseRelated(participant_id)) {
    lease_.Revoke();
  }
  return {};
}

Result<void> SessionDomain::SetCapabilities(
    const ParticipantId& participant_id, CapabilitySet capabilities) {
  Participant* participant = MutableParticipant(participant_id);
  if (!participant) {
    return Error{ErrorCode::NotFound, "participant not found"};
  }
  participant->capabilities = capabilities;
  // Losing Control capability invalidates a pending request or active lease.
  if (!capabilities.Has(Capability::Control) && IsLeaseRelated(participant_id)) {
    lease_.Revoke();
  }
  return {};
}

const Participant* SessionDomain::FindParticipant(
    const ParticipantId& participant_id) const {
  auto it = participants_.find(participant_id);
  return it == participants_.end() ? nullptr : &it->second;
}

std::vector<Participant> SessionDomain::Participants() const {
  std::vector<Participant> result;
  result.reserve(participants_.size());
  for (const auto& [id, participant] : participants_) {
    (void)id;
    result.push_back(participant);
  }
  return result;
}

bool SessionDomain::HasCapability(const ParticipantId& participant_id,
                                  Capability capability) const {
  const Participant* participant = FindParticipant(participant_id);
  return participant && participant->capabilities.Has(capability);
}

Result<void> SessionDomain::RequestControl(const ParticipantId& participant_id,
                                           LeaseTimePoint now) {
  const Participant* participant = FindParticipant(participant_id);
  if (!participant) {
    return Error{ErrorCode::NotFound, "participant not found"};
  }
  if (!participant->connected) {
    return Error{ErrorCode::InvalidState, "participant is not connected"};
  }
  if (!participant->capabilities.Has(Capability::Control)) {
    return Error{ErrorCode::PermissionDenied,
                 "participant lacks Control capability"};
  }
  return lease_.Request(participant_id, now);
}

Result<void> SessionDomain::ApproveControlRequest(LeaseTimePoint now) {
  const LeaseSnapshot snapshot = lease_.snapshot();
  if (snapshot.state != ControlLeaseState::Pending) {
    return Error{ErrorCode::InvalidState, "no pending control request"};
  }
  const Participant* participant = FindParticipant(snapshot.requester);
  if (!participant) {
    lease_.Revoke();
    return Error{ErrorCode::NotFound, "requester no longer in session"};
  }
  if (!participant->connected) {
    lease_.Revoke();
    return Error{ErrorCode::InvalidState, "requester is not connected"};
  }
  if (!participant->capabilities.Has(Capability::Control)) {
    lease_.Revoke();
    return Error{ErrorCode::PermissionDenied,
                 "requester lacks Control capability"};
  }
  return lease_.Approve(now);
}

Result<void> SessionDomain::DenyControlRequest() { return lease_.Deny(); }

Result<void> SessionDomain::RevokeControl() { return lease_.Revoke(); }

Result<void> SessionDomain::RenewControl(const ParticipantId& participant_id,
                                         LeaseTimePoint now) {
  const Participant* participant = FindParticipant(participant_id);
  if (!participant) {
    return Error{ErrorCode::NotFound, "participant not found"};
  }
  if (!participant->connected ||
      !participant->capabilities.Has(Capability::Control)) {
    if (IsLeaseRelated(participant_id)) {
      lease_.Revoke();
    }
    return Error{ErrorCode::PermissionDenied,
                 "participant is not allowed to control"};
  }
  return lease_.Renew(participant_id, now);
}

Result<void> SessionDomain::ReleaseControl(const ParticipantId& participant_id,
                                           LeaseTimePoint now) {
  if (!FindParticipant(participant_id)) {
    return Error{ErrorCode::NotFound, "participant not found"};
  }
  return lease_.Release(participant_id, now);
}

bool SessionDomain::CanSendInput(const ParticipantId& participant_id,
                                 LeaseTimePoint now) const noexcept {
  const Participant* participant = FindParticipant(participant_id);
  if (!participant || !participant->connected) {
    return false;
  }
  if (!participant->capabilities.Has(Capability::Control)) {
    return false;
  }
  return lease_.IsGrantedTo(participant_id, now);
}

Participant* SessionDomain::MutableParticipant(
    const ParticipantId& participant_id) {
  auto it = participants_.find(participant_id);
  return it == participants_.end() ? nullptr : &it->second;
}

bool SessionDomain::IsLeaseRelated(const ParticipantId& participant_id) const {
  const LeaseSnapshot snapshot = lease_.snapshot();
  if (snapshot.state == ControlLeaseState::Pending) {
    return snapshot.requester == participant_id;
  }
  if (snapshot.state == ControlLeaseState::Granted) {
    return snapshot.holder == participant_id;
  }
  return false;
}

}  // namespace neodesk::core
