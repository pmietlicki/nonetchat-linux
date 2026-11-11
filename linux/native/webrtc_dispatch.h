#ifndef NONET_LINUX_WEBRTC_DISPATCH_H_
#define NONET_LINUX_WEBRTC_DISPATCH_H_

#include <flutter/binary_messenger.h>
#include <flutter_linux/flutter_linux.h>
#include "task_runner.h"

#include <functional>
#include <memory>
#include <string>

namespace nonet {

// One engine's Flutter/WebRTC boundary. Construct/control/retire on the original
// platform thread; Send, replies and EnqueueTask may originate on SDK workers.
// Work always crosses an attached GLib source, never g_main_context_invoke's
// possible inline worker execution. Retirement removes queued SDK closures
// before the caller destroys their native dependencies.
//
// Holding the messenger does not hold its FlEngine. Native handler destruction
// observes engine shutdown even while the registrar/messenger remain retained.
// This owns dispatch, not a recorder, a peer or a microphone/camera permission.
class LinuxWebRtcDispatch final : public flutter::BinaryMessenger,
                                 public TaskRunner {
 public:
  explicit LinuxWebRtcDispatch(FlBinaryMessenger* messenger,
                               GMainContext* context = nullptr);
  ~LinuxWebRtcDispatch() override;
  LinuxWebRtcDispatch(const LinuxWebRtcDispatch&) = delete;
  LinuxWebRtcDispatch& operator=(const LinuxWebRtcDispatch&) = delete;

  // Keep the engine's registrar/SDK owner until native shutdown or explicit
  // retirement. Shutdown is called only after dispatch admission has closed.
  // A throwing shutdown retains the original owner and is retryable; a closed
  // dispatch alone is never evidence that native resources have drained.
  // Bind once, before exposing the owner's method channel. No process singleton.
  bool BindOwner(std::shared_ptr<void> owner, std::function<void()> shutdown);
  bool Retire();
  bool active() const;

  void Send(const std::string& channel, const uint8_t* message,
            size_t message_size, flutter::BinaryReply reply = nullptr) const override;
  void SetMessageHandler(const std::string& channel,
                         flutter::BinaryMessageHandler handler) override;
  void EnqueueTask(TaskClosure task) override;

 private:
  struct State;
  std::shared_ptr<State> state_;
};

}  // namespace nonet
#endif
