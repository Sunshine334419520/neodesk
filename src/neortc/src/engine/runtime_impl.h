#pragma once

#include <memory>
#include <mutex>
#include <vector>

#include "api/peer_connection_interface.h"
#include "neortc/runtime.h"
#include "rtc_base/thread.h"

namespace neortc::internal {

class InternalExecutor;
class SessionCore;

class RuntimeImpl final : public Runtime {
 public:
  static Result<std::unique_ptr<Runtime>> Create(RuntimeConfig config);
  ~RuntimeImpl() override;

  RuntimeImpl(const RuntimeImpl&) = delete;
  RuntimeImpl& operator=(const RuntimeImpl&) = delete;

  Result<std::unique_ptr<Session>> CreateSession(
      SessionConfig config) override;

  webrtc::Thread* signaling_thread() const {
    return signaling_thread_.get();
  }
  webrtc::Thread* network_thread() const { return network_thread_.get(); }
  webrtc::PeerConnectionFactoryInterface* factory() const {
    return factory_.get();
  }
  Executor& executor() const { return *executor_; }
  Logger* logger() const { return logger_; }

  void RegisterSession(const std::shared_ptr<SessionCore>& session);

 private:
  explicit RuntimeImpl(RuntimeConfig config);
  Result<void> Initialize();

  std::unique_ptr<InternalExecutor> owned_executor_;
  Executor* executor_ = nullptr;
  Logger* logger_ = nullptr;
  VideoCodecConfig video_config_;
  NativeDevice gpu_device_;
  std::unique_ptr<webrtc::Thread> network_thread_;
  std::unique_ptr<webrtc::Thread> signaling_thread_;
  webrtc::scoped_refptr<webrtc::PeerConnectionFactoryInterface> factory_;

  std::mutex sessions_mutex_;
  std::vector<std::weak_ptr<SessionCore>> sessions_;
};

}  // namespace neortc::internal
