#ifndef NONET_LINUX_MONITOR_AUDIO_DECODER_H_
#define NONET_LINUX_MONITOR_AUDIO_DECODER_H_

#include "monitor_media_inspector.h"
#include <memory>
#include <optional>

namespace nonet {

struct MonitorDecodedAudio {
  LocalPcmBlock pcm;
  std::int64_t first_sample = 0;
  std::uint64_t revision = 0;
};

struct MonitorAudioDecodeState {
  bool ready = false, eof = false;
  std::int64_t duration_us = 0;
  std::uint64_t revision = 0;
  MonitorMediaInspectFailure failure = MonitorMediaInspectFailure::none;
};

// Helper-only pull decoder of an already inspected local recording. Open never
// starts output/capture or grants playable metadata. Each Next owns at most one
// AAC-LC frame. The caller controls credits and keeps the account read loan.
// Single serial worker, except its lifetime-owned cancellation atomic. After a
// seek, the output owner must flush old audio and reject old block revisions.
// No FFmpeg symbols or process memory limits may enter the Flutter parent.
class MonitorAudioDecoder final {
 public:
  explicit MonitorAudioDecoder(const std::atomic<bool>& cancelled,
      MonitorMediaInspectionCalls calls = MonitorMediaInspectionCalls());
  ~MonitorAudioDecoder();
  MonitorAudioDecoder(const MonitorAudioDecoder&) = delete;
  MonitorAudioDecoder& operator=(const MonitorAudioDecoder&) = delete;
  bool Open(const MonitorMediaInput& input) noexcept;
  bool Open(const MonitorMediaInput& input,
            const MonitorMediaInspected& inspected) noexcept;
  std::optional<MonitorDecodedAudio> Next() noexcept;
  bool Seek(std::int64_t position_us) noexcept;
  MonitorAudioDecodeState State() const noexcept;
  MonitorRecordingFile::Closed Close() noexcept;

 private:
  bool OpenOwned(const MonitorMediaInput& input,
                 const MonitorMediaInspected* inspected) noexcept;
  struct Impl;
  std::unique_ptr<Impl> impl_;
};

}  // namespace nonet
#endif
