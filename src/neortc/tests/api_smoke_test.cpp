#include <gtest/gtest.h>

#include <utility>

#include "neortc/neortc.h"
#include "support/fake_signaling_transport.h"

namespace {

TEST(SubscriptionTest, Lifetime) {
  int cancellations = 0;
  {
    auto sub = neortc::detail::SubscriptionAccess::Make(
        [&cancellations] { ++cancellations; });
    EXPECT_TRUE(sub.Active());
  }
  EXPECT_EQ(cancellations, 1);
}

TEST(SubscriptionTest, MoveAndReset) {
  int cancellations = 0;
  {
    auto sub = neortc::detail::SubscriptionAccess::Make(
        [&cancellations] { ++cancellations; });
    auto moved = std::move(sub);
    EXPECT_FALSE(sub.Active());
    EXPECT_TRUE(moved.Active());

    moved.Reset();
    EXPECT_FALSE(moved.Active());
    EXPECT_EQ(cancellations, 1);
    moved.Reset();  // idempotent
    EXPECT_EQ(cancellations, 1);
  }
  EXPECT_EQ(cancellations, 1);  // already cancelled
}

TEST(TypesTest, ConfigAndOptionsCompile) {
  neortc::RuntimeConfig rc;
  (void)rc;
  neortc::SessionConfig sc;
  sc.profile = neortc::Profile::RemoteDesktop;
  sc.ice.servers.push_back(neortc::IceServer{"stun:stun.example.org", "", ""});

  neortc::DataChannelOptions dc;
  dc.ordered = false;
  dc.max_retransmits = 0;

  neortc::VideoPublishOptions vo;
  vo.codec = neortc::Codec::H264;
  vo.max_bitrate_kbps = 8000;

  neortc::SdpDescription desc{neortc::SdpType::Offer, "v=0"};
  EXPECT_EQ(desc.type, neortc::SdpType::Offer);
  EXPECT_EQ(sc.profile, neortc::Profile::RemoteDesktop);
  ASSERT_TRUE(dc.max_retransmits.has_value());
  EXPECT_EQ(*dc.max_retransmits, 0);
}

TEST(ErrorTest, ResultWithError) {
  neortc::Result<int> r =
      neortc::Error{neortc::ErrorCode::InvalidState, "not ready"};
  ASSERT_FALSE(r.has_value());
  EXPECT_EQ(r.error().code, neortc::ErrorCode::InvalidState);
  EXPECT_EQ(r.error().message, "not ready");
}

TEST(TestSupportTest, FakeSignalingTransportRoundTrip) {
  neortc::test_support::FakeSignalingTransport transport;
  neortc::SignalMessage received;
  bool got_message = false;
  transport.Start([&](neortc::SignalMessage message) {
    received = std::move(message);
    got_message = true;
  });

  neortc::SignalMessage offer;
  offer.kind = neortc::SignalMessage::Kind::Offer;
  offer.sdp = "v=0";
  transport.Send(offer);
  ASSERT_EQ(transport.sent().size(), 1u);
  EXPECT_EQ(transport.sent()[0].sdp, "v=0");

  offer.sdp = "incoming";
  transport.Deliver(offer);
  EXPECT_TRUE(got_message);
  EXPECT_EQ(received.sdp, "incoming");
}

}  // namespace
