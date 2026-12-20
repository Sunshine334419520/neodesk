#include <gtest/gtest.h>

#include "core/session_domain.h"

namespace {

using neodesk::core::Capability;
using neodesk::core::CapabilitySet;
using neodesk::core::ControlLeaseState;
using neodesk::core::ErrorCode;
using neodesk::core::LeaseTimePoint;
using neodesk::core::Participant;
using neodesk::core::Role;
using neodesk::core::SessionDomain;
using std::chrono::milliseconds;

LeaseTimePoint At(int ms) { return LeaseTimePoint{} + milliseconds{ms}; }

Participant MakeParticipant(std::string id, Role role,
                            CapabilitySet capabilities) {
  Participant participant;
  participant.id = std::move(id);
  participant.display_name = participant.id;
  participant.role = role;
  participant.capabilities = capabilities;
  participant.connected = true;
  return participant;
}

CapabilitySet ControllerCaps() {
  CapabilitySet caps;
  caps.Add(Capability::View).Add(Capability::Audio).Add(Capability::Control);
  return caps;
}

CapabilitySet ViewerCaps() {
  CapabilitySet caps;
  caps.Add(Capability::View);
  return caps;
}

TEST(SessionDomainTest, ParticipantRosterAndCapabilities) {
  SessionDomain session("session-1");
  ASSERT_TRUE(session
                  .AddParticipant(MakeParticipant("host", Role::Host,
                                                  CapabilitySet{}))
                  .has_value());
  ASSERT_TRUE(session
                  .AddParticipant(MakeParticipant("controller", Role::Controller,
                                                  ControllerCaps()))
                  .has_value());
  ASSERT_TRUE(session
                  .AddParticipant(MakeParticipant("viewer", Role::Viewer,
                                                  ViewerCaps()))
                  .has_value());

  EXPECT_EQ(session.Participants().size(), 3u);
  EXPECT_TRUE(session.HasCapability("controller", Capability::Control));
  EXPECT_FALSE(session.HasCapability("viewer", Capability::Control));
  EXPECT_FALSE(session.HasCapability("missing", Capability::View));

  auto duplicate = session.AddParticipant(
      MakeParticipant("viewer", Role::Viewer, ViewerCaps()));
  ASSERT_FALSE(duplicate.has_value());
  EXPECT_EQ(duplicate.error().code, ErrorCode::InvalidArgument);

  auto empty = session.AddParticipant(
      MakeParticipant("", Role::Viewer, ViewerCaps()));
  ASSERT_FALSE(empty.has_value());
  EXPECT_EQ(empty.error().code, ErrorCode::InvalidArgument);
}

TEST(SessionDomainTest, ControlRequestPermissionChecks) {
  SessionDomain session("session-1");
  ASSERT_TRUE(session
                  .AddParticipant(MakeParticipant("controller", Role::Controller,
                                                  ControllerCaps()))
                  .has_value());
  ASSERT_TRUE(session
                  .AddParticipant(MakeParticipant("viewer", Role::Viewer,
                                                  ViewerCaps()))
                  .has_value());

  auto viewer_request = session.RequestControl("viewer", At(0));
  ASSERT_FALSE(viewer_request.has_value());
  EXPECT_EQ(viewer_request.error().code, ErrorCode::PermissionDenied);

  auto missing_request = session.RequestControl("missing", At(0));
  ASSERT_FALSE(missing_request.has_value());
  EXPECT_EQ(missing_request.error().code, ErrorCode::NotFound);

  ASSERT_TRUE(session.SetParticipantConnected("controller", false).has_value());
  auto disconnected = session.RequestControl("controller", At(0));
  ASSERT_FALSE(disconnected.has_value());
  EXPECT_EQ(disconnected.error().code, ErrorCode::InvalidState);

  ASSERT_TRUE(session.SetParticipantConnected("controller", true).has_value());
  EXPECT_TRUE(session.RequestControl("controller", At(0)).has_value());
  EXPECT_EQ(session.Lease().state, ControlLeaseState::Pending);
}

TEST(SessionDomainTest, GrantAndInputGate) {
  SessionDomain session("session-1", std::chrono::seconds{30});
  ASSERT_TRUE(session
                  .AddParticipant(MakeParticipant("controller", Role::Controller,
                                                  ControllerCaps()))
                  .has_value());
  ASSERT_TRUE(session
                  .AddParticipant(MakeParticipant("viewer", Role::Viewer,
                                                  ViewerCaps()))
                  .has_value());

  EXPECT_FALSE(session.CanSendInput("controller", At(0)));
  ASSERT_TRUE(session.RequestControl("controller", At(0)).has_value());
  EXPECT_FALSE(session.CanSendInput("controller", At(0)));  // still pending
  ASSERT_TRUE(session.ApproveControlRequest(At(100)).has_value());
  EXPECT_EQ(session.Lease().state, ControlLeaseState::Granted);
  EXPECT_EQ(session.Lease().holder, "controller");

  EXPECT_TRUE(session.CanSendInput("controller", At(100)));
  EXPECT_TRUE(session.CanSendInput("controller", At(30000)));
  EXPECT_FALSE(session.CanSendInput("controller", At(30101)));  // expired
  EXPECT_FALSE(session.CanSendInput("viewer", At(100)));

  ASSERT_TRUE(session.RenewControl("controller", At(20000)).has_value());
  EXPECT_TRUE(session.CanSendInput("controller", At(40000)));

  ASSERT_TRUE(session.ReleaseControl("controller", At(25000)).has_value());
  EXPECT_FALSE(session.CanSendInput("controller", At(25000)));
  EXPECT_EQ(session.Lease().state, ControlLeaseState::Idle);
}

TEST(SessionDomainTest, DisconnectHolderRevokesLease) {
  SessionDomain session("session-1");
  ASSERT_TRUE(session
                  .AddParticipant(MakeParticipant("controller", Role::Controller,
                                                  ControllerCaps()))
                  .has_value());
  ASSERT_TRUE(session.RequestControl("controller", At(0)).has_value());
  ASSERT_TRUE(session.ApproveControlRequest(At(0)).has_value());
  ASSERT_TRUE(session.CanSendInput("controller", At(10)));

  ASSERT_TRUE(session.SetParticipantConnected("controller", false).has_value());
  EXPECT_FALSE(session.CanSendInput("controller", At(10)));
  EXPECT_EQ(session.Lease().state, ControlLeaseState::Idle);

  ASSERT_TRUE(session.SetParticipantConnected("controller", true).has_value());
  EXPECT_FALSE(session.CanSendInput("controller", At(10)));  // lease revoked
}

TEST(SessionDomainTest, DisconnectPendingRequesterClearsRequest) {
  SessionDomain session("session-1");
  ASSERT_TRUE(session
                  .AddParticipant(MakeParticipant("controller", Role::Controller,
                                                  ControllerCaps()))
                  .has_value());
  ASSERT_TRUE(session.RequestControl("controller", At(0)).has_value());
  ASSERT_TRUE(session.DenyControlRequest().has_value());
  ASSERT_TRUE(session.RequestControl("controller", At(10)).has_value());

  ASSERT_TRUE(session.SetParticipantConnected("controller", false).has_value());
  EXPECT_EQ(session.Lease().state, ControlLeaseState::Idle);
  auto approve = session.ApproveControlRequest(At(20));
  ASSERT_FALSE(approve.has_value());
  EXPECT_EQ(approve.error().code, ErrorCode::InvalidState);
}

TEST(SessionDomainTest, LosingControlCapabilityRevokesLease) {
  SessionDomain session("session-1");
  ASSERT_TRUE(session
                  .AddParticipant(MakeParticipant("controller", Role::Controller,
                                                  ControllerCaps()))
                  .has_value());
  ASSERT_TRUE(session.RequestControl("controller", At(0)).has_value());
  ASSERT_TRUE(session.ApproveControlRequest(At(0)).has_value());

  CapabilitySet viewer_only;
  viewer_only.Add(Capability::View);
  ASSERT_TRUE(session.SetCapabilities("controller", viewer_only).has_value());
  EXPECT_EQ(session.Lease().state, ControlLeaseState::Idle);
  EXPECT_FALSE(session.CanSendInput("controller", At(10)));
}

TEST(SessionDomainTest, RemoveParticipantRevokesRelatedLease) {
  SessionDomain session("session-1");
  ASSERT_TRUE(session
                  .AddParticipant(MakeParticipant("controller", Role::Controller,
                                                  ControllerCaps()))
                  .has_value());
  ASSERT_TRUE(session.RequestControl("controller", At(0)).has_value());
  ASSERT_TRUE(session.ApproveControlRequest(At(0)).has_value());

  ASSERT_TRUE(session.RemoveParticipant("controller").has_value());
  EXPECT_EQ(session.Lease().state, ControlLeaseState::Idle);
  EXPECT_EQ(session.FindParticipant("controller"), nullptr);
  auto remove_again = session.RemoveParticipant("controller");
  ASSERT_FALSE(remove_again.has_value());
  EXPECT_EQ(remove_again.error().code, ErrorCode::NotFound);
}

TEST(SessionDomainTest, ApproveFailsIfRequesterRemovedOrDerogated) {
  SessionDomain a("session-a");
  ASSERT_TRUE(a.AddParticipant(MakeParticipant(
                    "controller", Role::Controller, ControllerCaps()))
                  .has_value());
  ASSERT_TRUE(a.RequestControl("controller", At(0)).has_value());
  ASSERT_TRUE(a.RemoveParticipant("controller").has_value());
  auto approve_removed = a.ApproveControlRequest(At(1));
  ASSERT_FALSE(approve_removed.has_value());
  EXPECT_EQ(approve_removed.error().code, ErrorCode::InvalidState);
  EXPECT_EQ(a.Lease().state, ControlLeaseState::Idle);

  SessionDomain b("session-b");
  ASSERT_TRUE(b.AddParticipant(MakeParticipant(
                    "controller", Role::Controller, ControllerCaps()))
                  .has_value());
  ASSERT_TRUE(b.RequestControl("controller", At(0)).has_value());
  // Removing capability revokes the pending request immediately.
  ASSERT_TRUE(b.SetCapabilities("controller", ViewerCaps()).has_value());
  EXPECT_EQ(b.Lease().state, ControlLeaseState::Idle);
  auto approve_derogated = b.ApproveControlRequest(At(1));
  ASSERT_FALSE(approve_derogated.has_value());
  EXPECT_EQ(approve_derogated.error().code, ErrorCode::InvalidState);
}

}  // namespace
