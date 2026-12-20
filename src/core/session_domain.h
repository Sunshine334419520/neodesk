#pragma once

#include <chrono>
#include <map>
#include <vector>

#include "core/control_lease.h"
#include "core/error.h"
#include "core/types.h"

namespace neodesk::core {

// Host-side domain model for one session: participant roster, capabilities and
// the authoritative control lease / input permission gate.
//
// Pure logic (no I/O, no threads, time injected via LeaseTimePoint).
class SessionDomain {
 public:
  explicit SessionDomain(
      SessionId session_id,
      std::chrono::milliseconds lease_ttl = std::chrono::milliseconds{30000});

  const SessionId& id() const noexcept { return session_id_; }

  Result<void> AddParticipant(const Participant& participant);
  Result<void> RemoveParticipant(const ParticipantId& participant_id);
  Result<void> SetParticipantConnected(const ParticipantId& participant_id,
                                       bool connected);
  Result<void> SetCapabilities(const ParticipantId& participant_id,
                               CapabilitySet capabilities);

  const Participant* FindParticipant(
      const ParticipantId& participant_id) const;
  std::vector<Participant> Participants() const;

  // True when the participant exists and has the capability (connected state
  // is checked separately by CanSendInput / callers as appropriate).
  bool HasCapability(const ParticipantId& participant_id,
                     Capability capability) const;

  // Control lease operations with participant validation. Only a connected
  // participant with the Control capability can request/renew.
  Result<void> RequestControl(const ParticipantId& participant_id,
                              LeaseTimePoint now);
  Result<void> ApproveControlRequest(LeaseTimePoint now);
  Result<void> DenyControlRequest();
  Result<void> RevokeControl();
  Result<void> RenewControl(const ParticipantId& participant_id,
                            LeaseTimePoint now);
  Result<void> ReleaseControl(const ParticipantId& participant_id,
                              LeaseTimePoint now);
  bool ExpireLeaseIfDue(LeaseTimePoint now) noexcept { return lease_.ExpireIfDue(now); }

  // Authoritative input gate: participant must exist, be connected, hold the
  // Control capability and currently own an unexpired lease.
  bool CanSendInput(const ParticipantId& participant_id,
                    LeaseTimePoint now) const noexcept;

  LeaseSnapshot Lease() const { return lease_.snapshot(); }
  std::chrono::milliseconds LeaseTtl() const noexcept { return lease_.ttl(); }

 private:
  Participant* MutableParticipant(const ParticipantId& participant_id);
  bool IsLeaseRelated(const ParticipantId& participant_id) const;

  SessionId session_id_;
  std::map<ParticipantId, Participant> participants_;
  ControlLease lease_;
};

}  // namespace neodesk::core
