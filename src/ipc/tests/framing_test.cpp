#include <gtest/gtest.h>

#include <cstdint>
#include <string>
#include <vector>

#include "ipc/framing.h"

namespace {

using neodesk::ipc::EncodeFrame;
using neodesk::ipc::ErrorCode;
using neodesk::ipc::FrameDecoder;
using neodesk::ipc::kMaxFramePayloadBytes;

TEST(FramingTest, EncodesLittleEndianLengthPrefix) {
  auto frame = EncodeFrame("hello");
  ASSERT_TRUE(frame.has_value());
  const std::vector<std::uint8_t> expected = {5, 0, 0, 0, 'h', 'e', 'l',
                                              'l', 'o'};
  EXPECT_EQ(*frame, expected);
}

TEST(FramingTest, RejectsOversizedPayload) {
  std::string payload(kMaxFramePayloadBytes + 1, 'x');
  auto frame = EncodeFrame(payload);
  ASSERT_FALSE(frame.has_value());
  EXPECT_EQ(frame.error().code, ErrorCode::InvalidArgument);
}

TEST(FramingTest, DecodesMultipleFramesFromSingleChunk) {
  auto f1 = EncodeFrame("first");
  auto f2 = EncodeFrame("second");
  ASSERT_TRUE(f1.has_value() && f2.has_value());
  std::vector<std::uint8_t> bytes = *f1;
  bytes.insert(bytes.end(), f2->begin(), f2->end());

  FrameDecoder decoder;
  auto frames = decoder.Append(bytes);
  ASSERT_TRUE(frames.has_value());
  ASSERT_EQ(frames->size(), 2u);
  EXPECT_EQ((*frames)[0], "first");
  EXPECT_EQ((*frames)[1], "second");
  EXPECT_EQ(decoder.BufferedBytes(), 0u);
}

TEST(FramingTest, DecodesPartialChunksAcrossAppends) {
  auto frame = EncodeFrame("streamed");
  ASSERT_TRUE(frame.has_value());
  FrameDecoder decoder;
  for (std::size_t i = 0; i < frame->size(); ++i) {
    auto frames = decoder.Append(std::span<const std::uint8_t>(&(*frame)[i], 1));
    ASSERT_TRUE(frames.has_value());
    if (i + 1 < frame->size()) {
      EXPECT_TRUE(frames->empty());
    } else {
      ASSERT_EQ(frames->size(), 1u);
      EXPECT_EQ((*frames)[0], "streamed");
    }
  }
  EXPECT_EQ(decoder.BufferedBytes(), 0u);
}

TEST(FramingTest, RejectsInvalidLength) {
  std::vector<std::uint8_t> bytes = {0xFF, 0xFF, 0xFF, 0x7F};
  FrameDecoder decoder;
  auto frames = decoder.Append(bytes);
  ASSERT_FALSE(frames.has_value());
  EXPECT_EQ(frames.error().code, ErrorCode::InvalidMessage);
}

TEST(FramingTest, AllowsEmptyPayload) {
  auto frame = EncodeFrame("");
  ASSERT_TRUE(frame.has_value());
  EXPECT_EQ(frame->size(), 4u);
  FrameDecoder decoder;
  auto frames = decoder.Append(*frame);
  ASSERT_TRUE(frames.has_value());
  ASSERT_EQ(frames->size(), 1u);
  EXPECT_TRUE(frames->at(0).empty());
}

}  // namespace
