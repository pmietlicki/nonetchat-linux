#include "voice_memo_take.h"

#include "voice_memo_input.h"

#include <atomic>
#include <condition_variable>
#include <fcntl.h>
#include <limits>
#include <mutex>
#include <pthread.h>
#include <thread>
#include <unistd.h>
#include <utility>

namespace nonet {
namespace {
class Worker final {
 public:
  template <typename Run> bool Launch(Run run) noexcept {
    if (launched_ || join_failed_) return false;
    try {
      auto work = std::make_unique<Run>(std::move(run));
      if (::pthread_create(&thread_, nullptr, [](void* data) -> void* {
            std::unique_ptr<Run> owned(static_cast<Run*>(data));
            (*owned)();
            return nullptr;
          }, work.get())) return false;
      work.release();
      launched_ = true;
      return true;
    } catch (...) { return false; }
  }
  bool Join() noexcept {
    if (join_failed_) return false;
    if (!launched_) return true;
    if (::pthread_join(thread_, nullptr)) { join_failed_ = true; return false; }
    launched_ = false;
    return true;
  }

 private:
  pthread_t thread_{};
  bool launched_ = false, join_failed_ = false;
};
}  // namespace

struct LinuxVoiceMemoTake::Impl : std::enable_shared_from_this<Impl> {
  struct Input {
    Input(std::shared_ptr<LocalPcmQueue> queue, const Wake& wake)
        : device(std::move(queue), wake) {}
    VoiceMemoInput device;
    Worker worker;
    std::atomic<bool> done{false};
  };

  const MonitorCodecProgram program;
  MonitorMediaOutput output;
  const Wake wake;
  const std::shared_ptr<LocalPcmQueue> queue = std::make_shared<LocalPcmQueue>();
  const std::thread::id ui = std::this_thread::get_id();
  std::shared_ptr<Input> input;
  MonitorCodecProcess encoder;
  Worker encoder_thread;
  std::mutex finish_mutex;
  std::condition_variable finish_changed;
  std::atomic<bool> opened{false}, ending{false}, closing{false}, done{false};
  bool finish_allowed = false, attempted = false;
  int descriptor = -1;
  bool fd_closed = true;
  MonitorCodecFinished result;
  State state;

  Impl(MonitorCodecProgram program, MonitorMediaOutput output, Wake wake)
      : program(std::move(program)), output(std::move(output)), wake(std::move(wake)) {}

  bool OnUi() const noexcept { return std::this_thread::get_id() == ui; }
  void Notify() noexcept { try { if (wake) wake(); } catch (...) {} }
  void CloseDescriptor() noexcept {
    const auto fd = std::exchange(descriptor, -1);
    if (fd >= 0) fd_closed = ::close(fd) == 0;
  }
  void RunEncoder(bool retry) noexcept {
    if (!retry) {
      try {
        if (!closing.load() && encoder.Start(program, output)) {
          opened.store(true);
          Notify();
          while (auto block = queue->WaitTake()) {
            // The one writer advances by PCM samples. Paused wall time never
            // enters the memo, including after a replacement microphone.
            if (!encoder.Audio(*block, 0)) break;
          }
        }
      } catch (...) { encoder.Interrupt(); }
      ending.store(true);
      Notify();
      std::unique_lock<std::mutex> held(finish_mutex);
      finish_changed.wait(held, [this] { return finish_allowed; });
    }
    result = encoder.Finish();
    if (result.released) CloseDescriptor();
    done.store(true);
    Notify();
  }
  bool Start() noexcept {
    if (!OnUi() || attempted || state.stage != Stage::preparing) return false;
    attempted = true;
    const int fd = output.borrowed_ownership;
    const auto flags = fd < 0 ? -1 : ::fcntl(fd, F_GETFD);
    if (output.container == MonitorRecordingContainer::voice_memo_m4a &&
        flags >= 0 && (flags & FD_CLOEXEC)) {
      descriptor = ::fcntl(fd, F_DUPFD_CLOEXEC, 5);
      fd_closed = descriptor < 0;
      if (descriptor >= 0) {
        output.borrowed_ownership = descriptor;
        if (encoder_thread.Launch([self = shared_from_this()] { self->RunEncoder(false); }))
          return true;
        CloseDescriptor();
      }
    }
    state.failed = true;
    result.released = true; // No process received the loan.
    done.store(true);
    state.stage = Stage::stopping;
    return false;
  }
  bool PrepareInput() noexcept {
    if (!OnUi() || input || ending.load() ||
        (state.stage != Stage::ready && state.stage != Stage::paused) ||
        state.source == std::numeric_limits<std::uint64_t>::max()) return false;
    try {
      auto selected = std::make_shared<Input>(queue, wake);
      if (!selected->worker.Launch([self = shared_from_this(), selected] {
            selected->device.Run();
            selected->done.store(true);
            self->Notify();
          })) return false;
      input = std::move(selected);
      ++state.source;
      state.stage = Stage::attaching;
      state.prepared = false;
      state.interrupted = false;
      return true;
    } catch (...) { return false; }
  }
  bool AdmitInput(std::uint64_t source) noexcept {
    return OnUi() && !ending.load() && state.stage == Stage::attaching &&
        state.source == source && input && input->device.Admit();
  }
  bool Pause() noexcept {
    if (!OnUi() || (state.stage != Stage::attaching && state.stage != Stage::recording && state.stage != Stage::pausing &&
                   state.stage != Stage::paused)) return false;
    if (input) {
      state.stage = Stage::pausing;
      input->device.Stop();
    }
    return true;
  }
  void BeginStop() noexcept {
    if (state.stage == Stage::closed) return;
    closing.store(true);
    state.stage = Stage::stopping;
    state.prepared = false;
    if (input) input->device.Stop();
    else PermitEncoderFinish();
  }
  void PermitEncoderFinish() noexcept {
    const std::lock_guard<std::mutex> held(finish_mutex);
    if (finish_allowed) return;
    queue->Seal();
    finish_allowed = true;
    finish_changed.notify_all();
  }
  void Stop() noexcept {
    if (!OnUi() || state.stage == Stage::closed) return;
    BeginStop();
    if (!attempted) {
      result.released = true;
      done.store(true);
    } else if (done.load() && !result.released && encoder_thread.Join()) {
      done.store(false);
      if (!encoder_thread.Launch([self = shared_from_this()] { self->RunEncoder(true); }))
        done.store(true);
    }
  }
  void PollInput() noexcept {
    if (!input) return;
    const auto source = input->device.State();
    if (state.stage == Stage::attaching) {
      state.prepared = source.prepared && !source.ready;
      if (source.ready) state.stage = Stage::recording;
    }
    state.peak = state.stage == Stage::recording ? source.peak : 0;
    if (!input->done.load()) return;
    // Sample the terminal state after observing that this worker left Run.
    const auto ended = input->device.State();
    if (!input->worker.Join() || !ended.released) {
      state.cleanup_failed = true;
      return;
    }
    input.reset();
    state.prepared = false;
    state.peak = 0;
    if (state.stage == Stage::stopping) PermitEncoderFinish();
    else {
      state.interrupted = ended.failure != VoiceMemoInputFailure::none;
      state.stage = Stage::paused;
    }
  }
  State Poll() noexcept {
    if (!OnUi() || state.stage == Stage::closed) return state;
    if (ending.load()) BeginStop();
    else if (state.stage == Stage::preparing && opened.load()) state.stage = Stage::ready;
    PollInput();
    if (input || !done.load()) return state;
    if (!encoder_thread.Join() || !result.released || !fd_closed) {
      state.cleanup_failed = true;
      return state;
    }
    const auto& written = result.written;
    state.bytes = written.file.bytes;
    state.valid = result.received && result.failure == MonitorCodecProcessFailure::none &&
        written.file.released && written.file.valid && written.failure == MonitorMediaWriteFailure::none;
    state.limited = state.valid &&
        (written.byte_limit_reached || written.duration_limit_reached || written.queue_limit_reached);
    state.failed = state.failed || (!state.valid && attempted);
    state.cleanup_failed = false;
    state.stage = Stage::closed;
    return state;
  }
};

LinuxVoiceMemoTake::LinuxVoiceMemoTake(MonitorCodecProgram program, MonitorMediaOutput output, Wake wake)
    : impl_(std::make_shared<Impl>(std::move(program), std::move(output), std::move(wake))) {}
LinuxVoiceMemoTake::~LinuxVoiceMemoTake() { impl_->Stop(); }
bool LinuxVoiceMemoTake::Start() noexcept { return impl_->Start(); }
bool LinuxVoiceMemoTake::PrepareInput() noexcept { return impl_->PrepareInput(); }
bool LinuxVoiceMemoTake::AdmitInput(std::uint64_t source) noexcept { return impl_->AdmitInput(source); }
bool LinuxVoiceMemoTake::Pause() noexcept { return impl_->Pause(); }
void LinuxVoiceMemoTake::Stop() noexcept { impl_->Stop(); }
LinuxVoiceMemoTake::State LinuxVoiceMemoTake::Poll() noexcept { return impl_->Poll(); }

}  // namespace nonet
