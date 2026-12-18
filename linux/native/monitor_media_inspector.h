#ifndef NONET_LINUX_MONITOR_MEDIA_INSPECTOR_H_
#define NONET_LINUX_MONITOR_MEDIA_INSPECTOR_H_

#include "monitor_media_writer.h"
#include <atomic>
#include <functional>

namespace nonet {

// Local read-only purpose, never a peer path or a capture/playback capability.
// The outer owner keeps its original account lease until process/worker drain.
struct MonitorMediaInput {
  MonitorMediaOutput file;
  std::uint64_t bytes = 0;
  std::string sha256;
};

enum class MonitorMediaInspectFailure {
  none, input, library, memory, allocation, container, codec, io, interrupted
};

struct MonitorMediaInspected {
  MonitorRecordingFile::Closed file;
  MonitorMediaInspectFailure failure = MonitorMediaInspectFailure::none;
  bool valid = false;
  std::uint64_t audio_frames = 0, video_frames = 0;
  std::int64_t duration_us = 0;
  std::int64_t first_audio_us = 0, second_audio_us = 0, last_audio_us = 0;
  std::int64_t first_video_us = 0, second_video_us = 0, last_video_us = 0;
  std::uint32_t sample_rate = 0, channels = 0;
  std::string sha256;
  std::uint64_t recovered_bytes = 0;
  std::string recovered_sha256;
};

struct MonitorMediaInspectionCalls {
  MonitorRecordingFile::Calls file;
  // Native trusted injection for isolated fault/sanitizer tests. Production
  // applies the process-local address-space limit before opening payload IO.
  std::function<bool(unsigned, bool voice_memo)> protect_memory;
  MonitorMediaInspectionCalls();
};

// Blocking, helper-only full inspection. Its .cc must never enter the Flutter
// parent link graph: FFmpeg and process resource limits belong to the child.
// Metadata requires exact bytes/SHA, local-only references, bounded actual
// decoded frames/presentation and positive decoder/file closure. Cancellation
// never grants metadata; unknown closure remains distinct from content failure.
MonitorMediaInspected InspectMonitorMedia(const MonitorMediaInput& input,
    const std::atomic<bool>& cancelled,
    MonitorMediaInspectionCalls calls = MonitorMediaInspectionCalls(),
    bool recover_memo = false) noexcept;

}  // namespace nonet
#endif
