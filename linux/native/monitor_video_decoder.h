#ifndef NONET_LINUX_MONITOR_VIDEO_DECODER_H_
#define NONET_LINUX_MONITOR_VIDEO_DECODER_H_

#include "monitor_media_inspector.h"
#include "monitor_video_normalizer.h"
#include <memory>
#include <optional>

namespace nonet {

struct MonitorDecodedVideo {
  static constexpr int width = NormalizedMonitorVideo::width;
  static constexpr int height = NormalizedMonitorVideo::height;
  static constexpr std::size_t rgba_bytes = width * height * 4;
  // Packed RGBA, without native row padding. A later decode never changes it.
  std::vector<std::uint8_t> rgba;
  std::int64_t presentation_us = 0, duration_us = 0;
  std::uint64_t revision = 0;
};

struct MonitorVideoDecodeState {
  bool ready = false, eof = false;
  std::int64_t duration_us = 0;
  std::uint64_t revision = 0;
  MonitorMediaInspectFailure failure = MonitorMediaInspectFailure::none;
};

// Helper-only read of an already inspected, owned local Matroska recording.
// Open receives its original native inspection, never remote metadata. Each
// explicit Next credit owns one fixed canvas with its file PTS and revision.
// This reader opens no output, captures nothing and grants no playback consent.
// One serial worker owns it, except the lifetime-owned cancellation atomic.
// Seek retires previous output revisions; its caller must flush those images.
// Keep the original file/account loan until positive Close. A failed close is
// terminal for its descriptor integers and retains the native ownership barrier.
// No FFmpeg symbols or process memory limits may enter the Flutter parent.
class MonitorVideoDecoder final {
 public:
  explicit MonitorVideoDecoder(const std::atomic<bool>& cancelled,
      MonitorMediaInspectionCalls calls = MonitorMediaInspectionCalls());
  ~MonitorVideoDecoder();
  MonitorVideoDecoder(const MonitorVideoDecoder&) = delete;
  MonitorVideoDecoder& operator=(const MonitorVideoDecoder&) = delete;
  bool Open(const MonitorMediaInput& input, const MonitorMediaInspected& inspected) noexcept;
  std::optional<MonitorDecodedVideo> Next() noexcept;
  bool Seek(std::int64_t position_us) noexcept;
  MonitorVideoDecodeState State() const noexcept;
  MonitorRecordingFile::Closed Close() noexcept;

 private:
  struct Impl;
  std::unique_ptr<Impl> impl_;
};

}  // namespace nonet
#endif
