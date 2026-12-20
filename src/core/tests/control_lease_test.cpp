#include <gtest/gtest.h>

#include "core/control_lease.h"
#include "core/types.h"

namespace {

using neodesk::core::Capability;
using neodesk::core::CapabilitySet;
using neodesk::core::ControlLease;
using neodesk::core::ControlLeaseState;
using neodesk::core::ErrorCode;
using neodesk::core::LeaseTimePoint;
using std::chrono::milliseconds;
using std::chrono::seconds;

LeaseTimePoint At(int milliseconds_after_epoch) {
  return LeaseTimePoint{} + milliseconds{milliseconds_after_epoch};
}

TEST(CapabilitySetTest, BasicOperations) {
  CapabilitySet set;
  EXPECT_TRUE(set.Empty());
  set.Add(Capability::View).Add(Capability::Control);
  EXPECT_TRUE(set.Has(Capability::View));
  EXPECT_TRUE(set.Has(Capability::Control));
  EXPECT_FALSE(set.Has(Capability::Audio));
  EXPECT_TRUE(set.ContainsAll(CapabilitySet::Of(Capability::View)));
  set.Remove(Capability::Control);
  EXPECT_FALSE(set.Has(Capability::Control));
  EXPECT_EQ(set, CapabilitySet::Of(Capability::View));
}

TEST(ControlLeaseTest, RequestApproveRenewReleaseLifecycle) {
  ControlLease lease(seconds{30});
  EXPECT_EQ(lease.state(), ControlLeaseState::Idle);

  EXPECT_TRUE(lease.Request("controller-a", At(0)).has_value());
  EXPECT_EQ(lease.state(), ControlLeaseState::Pending);
  auto pending = lease.snapshot();
  EXPECT_EQ(pending.requester, "controller-a");
  EXPECT_TRUE(pending.holder.empty());
  EXPECT_EQ(pending.epoch, 1u);

  EXPECT_TRUE(lease.Approve(At(1000)).has_value());
  EXPECT_EQ(lease.state(), ControlLeaseState::Granted);
  auto granted = lease.snapshot();
  EXPECT_EQ(granted.holder, "controller-a");
  EXPECT_TRUE(granted.requester.empty());
  EXPECT_EQ(granted.epoch, 2u);

  EXPECT_TRUE(lease.IsGrantedTo("controller-a", At(5000)));
  EXPECT_FALSE(lease.IsGrantedTo("controller-b", At(5000)));
  EXPECT_FALSE(lease.IsGrantedTo("controller-a", At(31000)));

  EXPECT_TRUE(lease.Renew("controller-a", At(20000)).has_value());
  auto renewed = lease.snapshot();
  EXPECT_EQ(renewed.epoch, 2u);  // renewal keeps the same grant epoch
  EXPECT_TRUE(lease.IsGrantedTo("controller-a", At(45000)));

  EXPECT_TRUE(lease.Release("controller-a", At(30000)).has_value());
  EXPECT_EQ(lease.state(), ControlLeaseState::Idle);
  EXPECT_EQ(lease.snapshot().epoch, 3u);
}

TEST(ControlLeaseTest, DenyReturnsToIdle) {
  ControlLease lease;
  ASSERT_TRUE(lease.Request("viewer-a", At(0)).has_value());
  ASSERT_TRUE(lease.Deny().has_value());
  EXPECT_EQ(lease.state(), ControlLeaseState::Idle);
  EXPECT_TRUE(lease.snapshot().requester.empty());
  EXPECT_EQ(lease.snapshot().epoch, 2u);

  auto deny_again = lease.Deny();
  ASSERT_FALSE(deny_again.has_value());
  EXPECT_EQ(deny_again.error().code, ErrorCode::InvalidState);
}

TEST(ControlLeaseTest, InvalidTransitionsRejected) {
  ControlLease lease;
  auto approve_idle = lease.Approve(At(0));
  ASSERT_FALSE(approve_idle.has_value());
  EXPECT_EQ(approve_idle.error().code, ErrorCode::InvalidState);

  auto renew_idle = lease.Renew("a", At(0));
  ASSERT_FALSE(renew_idle.has_value());
  EXPECT_EQ(renew_idle.error().code, ErrorCode::PermissionDenied);

  auto empty_request = lease.Request("", At(0));
  ASSERT_FALSE(empty_request.has_value());
  EXPECT_EQ(empty_request.error().code, ErrorCode::InvalidArgument);

  ASSERT_TRUE(lease.Request("a", At(0)).has_value());
  auto second_request = lease.Request("b", At(1));
  ASSERT_FALSE(second_request.has_value());
  EXPECT_EQ(second_request.error().code, ErrorCode::InvalidState);
}

TEST(ControlLeaseTest, WrongHolderRenewAndReleaseAreRejected) {
  ControlLease lease;
  ASSERT_TRUE(lease.Request("a", At(0)).has_value());
  ASSERT_TRUE(lease.Approve(At(0)).has_value());

  auto renew = lease.Renew("b", At(1000));
  ASSERT_FALSE(renew.has_value());
  EXPECT_EQ(renew.error().code, ErrorCode::PermissionDenied);

  auto release = lease.Release("b", At(1000));
  ASSERT_FALSE(release.has_value());
  EXPECT_EQ(release.error().code, ErrorCode::PermissionDenied);

  EXPECT_TRUE(lease.IsGrantedTo("a", At(1000)));
}

TEST(ControlLeaseTest, ExpiryAndAutoReleaseOnRequest) {
  ControlLease lease(seconds{10});
  ASSERT_TRUE(lease.Request("a", At(0)).has_value());
  ASSERT_TRUE(lease.Approve(At(0)).has_value());
  EXPECT_EQ(lease.snapshot().epoch, 2u);

  EXPECT_FALSE(lease.ExpireIfDue(At(9999)));
  EXPECT_TRUE(lease.ExpireIfDue(At(10000)));
  EXPECT_EQ(lease.state(), ControlLeaseState::Idle);
  EXPECT_EQ(lease.snapshot().epoch, 3u);
  EXPECT_FALSE(lease.ExpireIfDue(At(20000)));

  // Expired grant no longer blocks a new request and is cleaned up.
  ASSERT_TRUE(lease.Request("b", At(0)).has_value());
  ASSERT_TRUE(lease.Approve(At(0)).has_value());
  EXPECT_TRUE(lease.Request("a", At(10000)).has_value());
  EXPECT_EQ(lease.state(), ControlLeaseState::Pending);
  EXPECT_EQ(lease.snapshot().requester, "a");
  EXPECT_EQ(lease.snapshot().epoch, 7u);
}

TEST(ControlLeaseTest, RenewAndReleaseAfterExpiryFail) {
  ControlLease lease(seconds{10});
  ASSERT_TRUE(lease.Request("a", At(0)).has_value());
  ASSERT_TRUE(lease.Approve(At(0)).has_value());

  auto renew = lease.Renew("a", At(10000));
  ASSERT_FALSE(renew.has_value());
  EXPECT_EQ(renew.error().code, ErrorCode::InvalidState);
  EXPECT_EQ(lease.state(), ControlLeaseState::Idle);

  ASSERT_TRUE(lease.Request("a", At(20000)).has_value());
  ASSERT_TRUE(lease.Approve(At(20000)).has_value());
  auto release = lease.Release("a", At(30000));
  ASSERT_FALSE(release.has_value());
  EXPECT_EQ(release.error().code, ErrorCode::InvalidState);
  EXPECT_EQ(lease.state(), ControlLeaseState::Idle);
}

TEST(ControlLeaseTest, RevokeClearsPendingAndGranted) {
  ControlLease lease;
  ASSERT_TRUE(lease.Request("a", At(0)).has_value());
  EXPECT_TRUE(lease.Revoke().has_value());
  EXPECT_EQ(lease.state(), ControlLeaseState::Idle);
  EXPECT_TRUE(lease.snapshot().requester.empty());
  EXPECT_EQ(lease.snapshot().epoch, 2u);

  EXPECT_TRUE(lease.Revoke().has_value());  // idempotent on Idle
  EXPECT_EQ(lease.snapshot().epoch, 2u);

  ASSERT_TRUE(lease.Request("a", At(0)).has_value());
  ASSERT_TRUE(lease.Approve(At(0)).has_value());
  EXPECT_TRUE(lease.Revoke().has_value());
  EXPECT_EQ(lease.state(), ControlLeaseState::Idle);
  EXPECT_TRUE(lease.snapshot().holder.empty());
  EXPECT_EQ(lease.snapshot().epoch, 5u);
}

}  // namespace
