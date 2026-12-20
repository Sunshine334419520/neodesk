#include <gtest/gtest.h>

#include "internal/state_machine.h"

namespace {

using neortc::DataChannelState;
using neortc::ErrorCode;
using neortc::SessionState;
using neortc::internal::DataChannelStateMachine;
using neortc::internal::SessionStateMachine;

TEST(SessionStateMachineTest, ValidLifecycle) {
  SessionStateMachine machine;
  EXPECT_EQ(machine.state(), SessionState::Created);

  EXPECT_TRUE(machine.TransitionTo(SessionState::Connecting).has_value());
  EXPECT_TRUE(machine.TransitionTo(SessionState::Connected).has_value());
  EXPECT_TRUE(machine.TransitionTo(SessionState::Disconnected).has_value());
  EXPECT_TRUE(machine.TransitionTo(SessionState::Connected).has_value());
  EXPECT_TRUE(machine.TransitionTo(SessionState::Failed).has_value());
  EXPECT_TRUE(machine.TransitionTo(SessionState::Closed).has_value());
  EXPECT_EQ(machine.state(), SessionState::Closed);
}

TEST(SessionStateMachineTest, SameStateIsNoOpSuccess) {
  SessionStateMachine machine(SessionState::Connected);
  EXPECT_TRUE(machine.TransitionTo(SessionState::Connected).has_value());
  EXPECT_EQ(machine.state(), SessionState::Connected);
}

TEST(SessionStateMachineTest, InvalidTransitionsRejected) {
  SessionStateMachine machine;
  auto result = machine.TransitionTo(SessionState::Connected);
  ASSERT_FALSE(result.has_value());
  EXPECT_EQ(result.error().code, ErrorCode::InvalidState);
  EXPECT_EQ(machine.state(), SessionState::Created);

  SessionStateMachine closed(SessionState::Closed);
  EXPECT_FALSE(closed.TransitionTo(SessionState::Connecting).has_value());
  EXPECT_EQ(closed.state(), SessionState::Closed);

  SessionStateMachine failed(SessionState::Failed);
  EXPECT_FALSE(failed.TransitionTo(SessionState::Connected).has_value());
  EXPECT_TRUE(failed.TransitionTo(SessionState::Closed).has_value());
}

TEST(DataChannelStateMachineTest, ValidLifecycle) {
  DataChannelStateMachine machine;
  EXPECT_EQ(machine.state(), DataChannelState::Connecting);
  EXPECT_TRUE(machine.TransitionTo(DataChannelState::Open).has_value());
  EXPECT_TRUE(machine.TransitionTo(DataChannelState::Closing).has_value());
  EXPECT_TRUE(machine.TransitionTo(DataChannelState::Closed).has_value());
  EXPECT_EQ(machine.state(), DataChannelState::Closed);
}

TEST(DataChannelStateMachineTest, InvalidTransitionsRejected) {
  DataChannelStateMachine open(DataChannelState::Open);
  auto result = open.TransitionTo(DataChannelState::Connecting);
  ASSERT_FALSE(result.has_value());
  EXPECT_EQ(result.error().code, ErrorCode::InvalidState);

  DataChannelStateMachine closed(DataChannelState::Closed);
  EXPECT_FALSE(closed.TransitionTo(DataChannelState::Open).has_value());

  // Direct closed from connecting is allowed (failed/aborted setup).
  DataChannelStateMachine connecting;
  EXPECT_TRUE(connecting.TransitionTo(DataChannelState::Closed).has_value());
}

}  // namespace
