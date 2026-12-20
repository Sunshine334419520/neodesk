#include <gtest/gtest.h>

#include <string>

#include "internal/validation.h"

namespace {

using neortc::DataChannelOptions;
using neortc::ErrorCode;
using neortc::IceCandidate;
using neortc::IceServer;
using neortc::Profile;
using neortc::SdpDescription;
using neortc::SessionConfig;
using neortc::SdpType;

TEST(ValidationTest, DataChannelLabel) {
  EXPECT_TRUE(neortc::internal::ValidateDataChannelLabel("control").has_value());
  auto empty = neortc::internal::ValidateDataChannelLabel("");
  ASSERT_FALSE(empty.has_value());
  EXPECT_EQ(empty.error().code, ErrorCode::InvalidArgument);

  const std::string too_long(65536, 'a');
  auto too_long_result =
      neortc::internal::ValidateDataChannelLabel(too_long);
  ASSERT_FALSE(too_long_result.has_value());
  EXPECT_EQ(too_long_result.error().code, ErrorCode::InvalidArgument);
}

TEST(ValidationTest, DataChannelOptions) {
  DataChannelOptions defaults;
  EXPECT_TRUE(neortc::internal::ValidateDataChannelOptions(defaults).has_value());

  DataChannelOptions unreliable;
  unreliable.ordered = false;
  unreliable.max_retransmits = 0;
  EXPECT_TRUE(neortc::internal::ValidateDataChannelOptions(unreliable).has_value());

  DataChannelOptions both;
  both.max_retransmits = 0;
  both.max_packet_life_time = 100;
  auto both_result = neortc::internal::ValidateDataChannelOptions(both);
  ASSERT_FALSE(both_result.has_value());
  EXPECT_EQ(both_result.error().code, ErrorCode::InvalidArgument);

  DataChannelOptions negative;
  negative.max_retransmits = -1;
  auto negative_result = neortc::internal::ValidateDataChannelOptions(negative);
  ASSERT_FALSE(negative_result.has_value());
  EXPECT_EQ(negative_result.error().code, ErrorCode::InvalidArgument);

  DataChannelOptions negative_life;
  negative_life.max_packet_life_time = -5;
  auto negative_life_result =
      neortc::internal::ValidateDataChannelOptions(negative_life);
  ASSERT_FALSE(negative_life_result.has_value());
  EXPECT_EQ(negative_life_result.error().code, ErrorCode::InvalidArgument);
}

TEST(ValidationTest, DataChannelCreation) {
  DataChannelOptions options;
  EXPECT_TRUE(
      neortc::internal::ValidateDataChannelCreation("input", options).has_value());
  auto bad_label = neortc::internal::ValidateDataChannelCreation("", options);
  ASSERT_FALSE(bad_label.has_value());
  EXPECT_EQ(bad_label.error().code, ErrorCode::InvalidArgument);
  auto bad_options = neortc::internal::ValidateDataChannelCreation(
      "input", DataChannelOptions{true, 0, 1});
  ASSERT_FALSE(bad_options.has_value());
  EXPECT_EQ(bad_options.error().code, ErrorCode::InvalidArgument);
}

TEST(ValidationTest, SdpAndCandidate) {
  SdpDescription sdp{SdpType::Offer, "v=0"};
  EXPECT_TRUE(neortc::internal::ValidateSdpDescription(sdp).has_value());
  auto empty_sdp =
      neortc::internal::ValidateSdpDescription(SdpDescription{SdpType::Answer, ""});
  ASSERT_FALSE(empty_sdp.has_value());
  EXPECT_EQ(empty_sdp.error().code, ErrorCode::InvalidArgument);

  IceCandidate candidate{"0", 0, "candidate:1 1 UDP 1 127.0.0.1 3478 typ host"};
  EXPECT_TRUE(neortc::internal::ValidateIceCandidate(candidate).has_value());
  IceCandidate empty_candidate{"0", 0, ""};
  auto empty_candidate_result =
      neortc::internal::ValidateIceCandidate(empty_candidate);
  ASSERT_FALSE(empty_candidate_result.has_value());
  EXPECT_EQ(empty_candidate_result.error().code, ErrorCode::InvalidArgument);
}

TEST(ValidationTest, SessionConfig) {
  SessionConfig config;
  EXPECT_TRUE(neortc::internal::ValidateSessionConfig(config).has_value());

  config.profile = Profile::RemoteDesktop;
  config.ice.servers.push_back(IceServer{"stun:example.org", "", ""});
  EXPECT_TRUE(neortc::internal::ValidateSessionConfig(config).has_value());

  config.ice.servers.push_back(IceServer{"", "user", "pass"});
  auto bad = neortc::internal::ValidateSessionConfig(config);
  ASSERT_FALSE(bad.has_value());
  EXPECT_EQ(bad.error().code, ErrorCode::InvalidArgument);
}

}  // namespace
