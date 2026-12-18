#ifndef NONET_LINUX_VOICE_MEMO_WINDOW_H_
#define NONET_LINUX_VOICE_MEMO_WINDOW_H_

#include "../../native/local_media_async_host.h"
#include "../native/voice_memo_take.h"
#include <flutter_linux/flutter_linux.h>

namespace nonet {

// One Flutter engine and its original GTK media presentation.
class LinuxVoiceMemoWindow final {
 public:
  using Support = std::function<std::string()>;
  LinuxVoiceMemoWindow(FlBinaryMessenger* messenger,
                       std::shared_ptr<LocalMediaAsyncHost> host,
                       std::shared_ptr<AsyncMediaPresentation> platform,
                       MonitorCodecProgram program, Support support = {});
  ~LinuxVoiceMemoWindow();
  bool Stop(const AsyncMediaKey& key) noexcept;
  void Retire() noexcept;
  void Detach() noexcept;

 private:
  struct Impl;
  std::shared_ptr<Impl> impl_;
};

}  // namespace nonet
#endif
