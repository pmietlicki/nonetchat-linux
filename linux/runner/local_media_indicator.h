#ifndef NONET_LINUX_LOCAL_MEDIA_INDICATOR_H_
#define NONET_LINUX_LOCAL_MEDIA_INDICATOR_H_

#include "../../native/local_media_async_host.h"
#include "../native/monitor_recording_permission.h"
#include "voice_memo_window.h"
#include <flutter_linux/flutter_linux.h>
#include <thread>

namespace nonet {

// One bridge per engine. OS Stop can only retire the original local purpose.
// The GTK runner defers its ordinary close until this bridge is drained.
class LinuxLocalMediaIndicator final : public std::enable_shared_from_this<LinuxLocalMediaIndicator> {
 public:
  static std::shared_ptr<LinuxLocalMediaIndicator> Create(
      FlBinaryMessenger* messenger, std::shared_ptr<AsyncMediaPresentation> platform,
      MonitorCodecProgram memo_program = {}, LinuxVoiceMemoWindow::Support memo_support = {});
  ~LinuxLocalMediaIndicator();
  std::function<void()> on_close_ready;
  bool RequestClose();
  bool Detach();

 private:
  struct Reply;
  struct Operation;
  explicit LinuxLocalMediaIndicator(std::shared_ptr<AsyncMediaPresentation> platform);
  void Attach(FlBinaryMessenger* messenger);
  void Dispatch(FlMethodCall* call) noexcept;
  void Stop(const AsyncMediaKey& key) noexcept;
  void MaybeClose() noexcept;
  void ClearChannel() noexcept;
  bool RecordingCurrent(const LinuxRecordingDisclosure& value) noexcept;
  void ConfirmRecording(const LinuxRecordingDisclosure& value, LinuxRecordingPermission::Done done);
  void EngineDrained() noexcept;
  void FinishAfterEngine() noexcept;
  bool OnThread() const noexcept;
  std::shared_ptr<AsyncMediaPresentation> platform_;
  std::shared_ptr<LocalMediaAsyncHost> host_;
  std::unique_ptr<LinuxVoiceMemoWindow> memo_;
  std::shared_ptr<LinuxRecordingPermission> recording_permission_;
  std::optional<LinuxRecordingDisclosure> confirmed_recording_;
  std::optional<LinuxRecordingDisclosure> requested_recording_;
  unsigned recording_shows_ = 0;
  FlMethodChannel* channel_ = nullptr;
  FlBinaryMessenger* messenger_ = nullptr;
  const std::thread::id thread_;
  unsigned operations_ = 0, replies_ = 0;
  guint close_source_ = 0;
  bool closing_ = false, detached_ = false, channel_registered_ = false;
  bool engine_drained_ = false, engine_release_pending_ = false;
};

// GTK delete-event may be vetoed by another handler. Detach only on destroy;
// a cancelled close leaves the drained bridge available for a new local gesture.
void BindLinuxMediaWindow(GtkWindow* window, std::shared_ptr<LinuxLocalMediaIndicator> bridge);

}  // namespace nonet
#endif
