#pragma once

#include "neortc/data_channel.h"
#include "neortc/error.h"
#include "neortc/types.h"

namespace neortc::internal {

// Session state transitions:
//   Created      -> Connecting | Closed
//   Connecting   -> Connected | Disconnected | Failed | Closed
//   Connected    -> Disconnected | Failed | Closed
//   Disconnected -> Connected | Failed | Closed
//   Failed       -> Closed
//   Closed       -> (terminal)
// Transitioning to the current state is treated as a no-op success.
inline bool CanTransition(SessionState from, SessionState to) noexcept {
  if (from == to) {
    return true;
  }
  switch (from) {
    case SessionState::Created:
      return to == SessionState::Connecting || to == SessionState::Closed;
    case SessionState::Connecting:
      return to == SessionState::Connected || to == SessionState::Disconnected ||
             to == SessionState::Failed || to == SessionState::Closed;
    case SessionState::Connected:
      return to == SessionState::Disconnected || to == SessionState::Failed ||
             to == SessionState::Closed;
    case SessionState::Disconnected:
      return to == SessionState::Connected || to == SessionState::Failed ||
             to == SessionState::Closed;
    case SessionState::Failed:
      return to == SessionState::Closed;
    case SessionState::Closed:
      return false;
  }
  return false;
}

class SessionStateMachine {
 public:
  explicit SessionStateMachine(
      SessionState initial = SessionState::Created) noexcept
      : state_(initial) {}

  SessionState state() const noexcept { return state_; }

  Result<void> TransitionTo(SessionState next) {
    if (!CanTransition(state_, next)) {
      return Error{ErrorCode::InvalidState,
                   "invalid session state transition"};
    }
    state_ = next;
    return {};
  }

 private:
  SessionState state_;
};

// DataChannel state transitions:
//   Connecting -> Open | Closing | Closed
//   Open       -> Closing | Closed
//   Closing    -> Closed
//   Closed     -> (terminal)
// Transitioning to the current state is treated as a no-op success.
inline bool CanTransition(DataChannelState from, DataChannelState to) noexcept {
  if (from == to) {
    return true;
  }
  switch (from) {
    case DataChannelState::Connecting:
      return to == DataChannelState::Open ||
             to == DataChannelState::Closing ||
             to == DataChannelState::Closed;
    case DataChannelState::Open:
      return to == DataChannelState::Closing ||
             to == DataChannelState::Closed;
    case DataChannelState::Closing:
      return to == DataChannelState::Closed;
    case DataChannelState::Closed:
      return false;
  }
  return false;
}

class DataChannelStateMachine {
 public:
  explicit DataChannelStateMachine(
      DataChannelState initial = DataChannelState::Connecting) noexcept
      : state_(initial) {}

  DataChannelState state() const noexcept { return state_; }

  Result<void> TransitionTo(DataChannelState next) {
    if (!CanTransition(state_, next)) {
      return Error{ErrorCode::InvalidState,
                   "invalid data channel state transition"};
    }
    state_ = next;
    return {};
  }

 private:
  DataChannelState state_;
};

}  // namespace neortc::internal
