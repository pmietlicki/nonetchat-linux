#ifndef NONET_LINUX_VOICE_MEMO_INPUT_H_
#define NONET_LINUX_VOICE_MEMO_INPUT_H_

#include "native/local_pcm_queue.h"

#include <functional>
#include <memory>

namespace nonet {

enum class VoiceMemoInputFailure {
  none, unavailable, source_changed, interrupted, capture, queue, drain
};

struct VoiceMemoInputState {
  bool started = false, prepared = false, ready = false, stopped = false, released = false;
  int peak = 0;
  VoiceMemoInputFailure failure = VoiceMemoInputFailure::none;
};

// The caller starts one input on the original foreground gesture, with the
// same PCM queue as the memo writer. Run owns the corked Pulse loop. After
// prepared, the caller reconfirms the original indication and foreground
// gesture and calls Admit once. Stop fences copies and wakes the same loop.
// Run and its release proof precede a replacement on Resume.
class VoiceMemoInput final {
 public:
  using Changed = std::function<void()>;

  explicit VoiceMemoInput(std::shared_ptr<LocalPcmQueue> queue,
                          Changed changed = {});
  ~VoiceMemoInput();
  VoiceMemoInput(const VoiceMemoInput&) = delete;
  VoiceMemoInput& operator=(const VoiceMemoInput&) = delete;

  static bool Available() noexcept;
  void Run() noexcept;
  bool Admit() noexcept;
  void Stop() noexcept;
  VoiceMemoInputState State() const noexcept;

 private:
  struct Impl;
  const std::shared_ptr<Impl> impl_;
};

}  // namespace nonet
#endif
