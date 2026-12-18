#ifndef NONET_LINUX_VOICE_MEMO_TAKE_H_
#define NONET_LINUX_VOICE_MEMO_TAKE_H_

#include "monitor_codec_process.h"

#include <functional>
#include <memory>

namespace nonet {

// The UI owns all commands and polls this take on the wake it supplies.
// Retain the take until Poll proves both native workers and the loan closed.
class LinuxVoiceMemoTake final {
 public:
  enum class Stage { preparing, ready, attaching, recording, pausing, paused,
                     stopping, closed };
  struct State {
    Stage stage = Stage::preparing;
    std::uint64_t source = 0, bytes = 0;
    bool prepared = false, interrupted = false, cleanup_failed = false;
    bool valid = false, limited = false, failed = false;
    int peak = 0;
  };
  using Wake = std::function<void()>;

  LinuxVoiceMemoTake(MonitorCodecProgram program, MonitorMediaOutput output, Wake wake);
  ~LinuxVoiceMemoTake();
  LinuxVoiceMemoTake(const LinuxVoiceMemoTake&) = delete;
  LinuxVoiceMemoTake& operator=(const LinuxVoiceMemoTake&) = delete;

  bool Start() noexcept;
  bool PrepareInput() noexcept;
  bool AdmitInput(std::uint64_t source) noexcept;
  bool Pause() noexcept;
  void Stop() noexcept;
  State Poll() noexcept;

 private:
  struct Impl;
  std::shared_ptr<Impl> impl_;
};

}  // namespace nonet
#endif
