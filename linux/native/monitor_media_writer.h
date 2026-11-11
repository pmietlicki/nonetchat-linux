#ifndef NONET_LINUX_MONITOR_MEDIA_WRITER_H_
#define NONET_LINUX_MONITOR_MEDIA_WRITER_H_

#include "monitor_recording_file.h"
#include "native/local_pcm_queue.h"
#include "native/local_video_queue.h"

#include <memory>

namespace nonet {

// Local native input only, never deserialized from a peer or supplied as a URL.
// The helper receives the independently resolved root and inherited account lock
// from its parent. The parent still checks current source/consent before start.
struct MonitorMediaOutput {
  std::string support, account_hash, id, binding, requested_path;
  MonitorRecordingContainer container = MonitorRecordingContainer::audio_m4a;
  std::uint64_t byte_budget = 0;  // Already reserved from the account-wide budget.
  int borrowed_ownership = -1;
};

enum class MonitorMediaWriteFailure { none, input, library, allocation, codec, io, queue, duration };

struct MonitorMediaWritten {
  MonitorRecordingFile::Closed file;
  MonitorMediaWriteFailure failure = MonitorMediaWriteFailure::none;
  bool duration_limit_reached = false; // Normal stop; earlier admitted media can finalize.
  bool byte_limit_reached = false; // Same normal stop, before consuming another raw block.
  bool queue_limit_reached = false; // Reserve delayed packets/tails before queue pressure.
  std::int64_t input_frames = 0, audio_frames = 0, video_frames = 0;
  std::int64_t first_audio_ns = -1, first_video_ns = -1, end_ns = 0;
  std::size_t peak_pending_packets = 0, peak_pending_bytes = 0;
  std::uint64_t peak_reserved_bytes = 0;
};

// Consuming-worker kernel for the private Linux helper. No WebRTC handle,
// microphone/camera, network, Flutter callback or playback capability is owned.
// All operations serialize; real-time callbacks must use the copy-only queues.
class MonitorMediaWriter final {
 public:
  // Google Pixel Recorder's documented per-recording maximum. The byte budget
  // can stop this writer sooner. Neither limit stops listening or parent alarms.
  static constexpr std::int64_t max_duration_ns = 18LL * 60 * 60 * 1000000000;
  MonitorMediaWriter();
  ~MonitorMediaWriter();
  MonitorMediaWriter(const MonitorMediaWriter&) = delete;
  MonitorMediaWriter& operator=(const MonitorMediaWriter&) = delete;

  bool Start(const MonitorMediaOutput& output,
             MonitorRecordingFile::Calls calls = MonitorRecordingFile::Calls()) noexcept;
  // first_local_ns is sampled at the first native audio callback, in the same
  // continuous recording epoch as LocalVideoBlock.local_ns. Later blocks keep
  // that first value; sample counts, not callback jitter, advance the audio.
  bool Audio(const LocalPcmBlock& block, std::int64_t first_local_ns) noexcept;
  bool Video(const LocalVideoBlock& block) noexcept;
  MonitorMediaWritten Finish() noexcept;

 private:
  struct Impl;
  std::unique_ptr<Impl> impl_;
};

}  // namespace nonet
#endif
