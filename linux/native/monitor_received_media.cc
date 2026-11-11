#include "monitor_received_media.h"

#include <cerrno>
#include <limits>
#include <time.h>

namespace nonet {

MonitorReceivedMedia::MonitorReceivedMedia(Clock clock)
    : ui_thread_(std::this_thread::get_id()),
      clock_(clock ? std::move(clock) : Clock(ContinuousNow)) {
  semaphore_ready_ = ::sem_init(&changed_, 0, 0) == 0;
  if (!semaphore_ready_) failure_.store(MonitorReceivedFailure::wake);
}
MonitorReceivedMedia::~MonitorReceivedMedia() {
  // The shared owner must retain this object through source and worker drain.
  // No descriptor or thread is closed from a real-time callback.
  if (semaphore_ready_) ::sem_destroy(&changed_);
}
std::int64_t MonitorReceivedMedia::ContinuousNow() noexcept {
  timespec value{};
  constexpr auto billion = 1000000000LL;
  if (::clock_gettime(CLOCK_BOOTTIME, &value) || value.tv_sec < 0 ||
      value.tv_nsec < 0 || value.tv_nsec >= billion ||
      value.tv_sec > (std::numeric_limits<std::int64_t>::max() - value.tv_nsec) / billion) return -1;
  return value.tv_sec * billion + value.tv_nsec;
}
bool MonitorReceivedMedia::Activate() noexcept {
  if (std::this_thread::get_id() != ui_thread_ || gate_.load() != Gate::prepared ||
      !semaphore_ready_ || activated_.exchange(true)) return false;
  try { epoch_ns_ = clock_(); } catch (...) { epoch_ns_ = -1; }
  if (epoch_ns_ < 0) { Fail(MonitorReceivedFailure::clock); return false; }
  auto prepared = Gate::prepared;
  return gate_.compare_exchange_strong(prepared, Gate::active);
}
std::int64_t MonitorReceivedMedia::Elapsed() noexcept {
  try {
    const auto now = clock_();
    if (epoch_ns_ >= 0 && now >= epoch_ns_) return now - epoch_ns_;
  } catch (...) {}
  Fail(MonitorReceivedFailure::clock);
  return -1;
}
void MonitorReceivedMedia::Wake() noexcept {
  // Coalesce to one pending token; sem_post is nonblocking. Reset only after
  // consuming the token, BEFORE inspecting the queues, so no wake is lost.
  if (semaphore_ready_ && !pending_wake_.exchange(true) && ::sem_post(&changed_)) {
    auto expected = MonitorReceivedFailure::none;
    failure_.compare_exchange_strong(expected, MonitorReceivedFailure::wake);
  }
}
void MonitorReceivedMedia::Seal() noexcept {
  gate_.store(Gate::retired);
  audio_.Seal();
  video_.Seal();
  sealed_.store(true); // Publish only AFTER both queues refuse new copies.
  Wake();
}
void MonitorReceivedMedia::Fail(MonitorReceivedFailure reason) noexcept {
  auto expected = MonitorReceivedFailure::none;
  failure_.compare_exchange_strong(expected, reason);
  Seal();
}
void MonitorReceivedMedia::Audio(const void* pcm, int bits, int rate,
                                std::size_t channels, std::size_t frames) noexcept {
  if (gate_.load() != Gate::active) return;
  try {
    if (first_audio_ns_.load() < 0) {
      const auto now = Elapsed();
      if (now < 0) return;
      std::int64_t empty = -1;
      first_audio_ns_.compare_exchange_strong(empty, now);
    }
    const auto admitted = audio_.Push(pcm, bits, rate, channels, frames);
    if (admitted != LocalPcmAdmission::accepted && admitted != LocalPcmAdmission::retired) {
      Fail(MonitorReceivedFailure::audio);
    } else { Wake(); }
  } catch (...) { Fail(MonitorReceivedFailure::audio); }
}
void MonitorReceivedMedia::Video(const LocalI420View& input) noexcept {
  if (gate_.load() != Gate::active) return;
  try {
    auto frame = input;
    frame.local_ns = Elapsed(); // Never accept a sender's timestamp.
    if (frame.local_ns < 0) return;
    const auto admitted = video_.Push(frame);
    if (admitted != LocalVideoAdmission::accepted && admitted != LocalVideoAdmission::retired) {
      Fail(MonitorReceivedFailure::video);
    } else { Wake(); }
  } catch (...) { Fail(MonitorReceivedFailure::video); }
}
bool MonitorReceivedMedia::Drain(MonitorCodecProcess& process) noexcept {
  if (std::this_thread::get_id() == ui_thread_ || !activated_.load() ||
      !semaphore_ready_ || claimed_.exchange(true)) return false;
  draining_.store(true);
  try {
    bool done = false;
    while (!done) {
      int waited;
      do { waited = ::sem_wait(&changed_); } while (waited && errno == EINTR);
      if (waited) { Fail(MonitorReceivedFailure::wake); break; }
      pending_wake_.store(false);
      for (;;) {
        // This is the only consumer. A positive count cannot disappear before
        // WaitTake, even during Seal; no polling or second queue waiter.
        const bool audio = audio_.state().blocks != 0;
        const bool video = video_.state().blocks != 0;
        if (!audio && !video) {
          if (!sealed_.load()) break;
          // A producer may have copied between the first count reads and
          // Seal. Published sealing makes these second reads stable.
          if (audio_.state().blocks || video_.state().blocks) continue;
          done = true;
          break;
        }
        if (audio) {
          auto block = audio_.WaitTake();
          if (!block || !process.Audio(*block, first_audio_ns_.load())) {
            codec_stopped_.store(true);
            Seal(); done = true; break;
          }
          ++audio_blocks_;
        }
        if (video) {
          auto block = video_.WaitTake();
          if (!block || !process.Video(*block)) {
            codec_stopped_.store(true);
            Seal(); done = true; break;
          }
          ++video_blocks_;
        }
      }
    }
  } catch (...) { Fail(MonitorReceivedFailure::worker); }
  draining_.store(false);
  drained_.store(true);
  return failure_.load() == MonitorReceivedFailure::none;
}
MonitorReceivedState MonitorReceivedMedia::state() const noexcept {
  return {activated_.load(), gate_.load() == Gate::active, draining_.load(), drained_.load(), codec_stopped_.load(),
          failure_.load(), audio_blocks_.load(), video_blocks_.load()};
}

}  // namespace nonet
