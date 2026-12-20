#pragma once

#include <functional>
#include <memory>
#include <mutex>
#include <vector>

#include "neortc/error.h"
#include "neortc/session.h"
#include "neortc/signaling.h"
#include "neortc/subscription.h"

namespace neortc::internal {

// Drives the Session's SDP/ICE primitives over a simple symmetric
// SignalingTransport (offer/answer + trickle ICE).
//
// Does not own Session or SignalingTransport; both must outlive the connector.
// Callers keep the connector alive for the duration of the connection
// negotiation; Stop() cancels this connector's event subscriptions.
class SignalingConnector final
    : public std::enable_shared_from_this<SignalingConnector> {
 public:
  using ErrorHandler = std::function<void(const Error&)>;

  static Result<std::shared_ptr<SignalingConnector>> Create(
      Session& session, SignalingTransport& transport, SignalingRole role,
      ErrorHandler on_error = {});

  ~SignalingConnector();
  void Stop();

  SignalingConnector(const SignalingConnector&) = delete;
  SignalingConnector& operator=(const SignalingConnector&) = delete;

 private:
  SignalingConnector(Session& session, SignalingTransport& transport,
                     SignalingRole role, ErrorHandler on_error);

  Result<void> Start();
  void HandleMessage(SignalMessage message);
  void ReportError(Error error);
  bool IsStopped() const;

  Session& session_;
  SignalingTransport& transport_;
  const SignalingRole role_;
  ErrorHandler on_error_;

  mutable std::mutex mutex_;
  std::vector<Subscription> subscriptions_;
  bool stopped_ = false;
  bool got_remote_description_ = false;
};

}  // namespace neortc::internal
