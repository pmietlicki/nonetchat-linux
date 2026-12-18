#ifndef NONET_LINUX_MONITOR_CODEC_PROCESS_H_
#define NONET_LINUX_MONITOR_CODEC_PROCESS_H_

#include "monitor_media_writer.h"
#include "monitor_media_inspector.h"
#include "monitor_audio_decoder.h"
#include "monitor_media_decoder.h"
#include <cstdint>
#include <memory>
#include <optional>
#include <string>

namespace nonet {

// Locally generated build provenance, never accepted from a peer or user path.
struct MonitorCodecProgram {
  std::string path, sha256;
  std::uint64_t bytes = 0;
};

enum class MonitorCodecProcessFailure {
  none, unavailable, executable, spawn, protocol, interrupted, child
};

struct MonitorCodecFinished {
  MonitorMediaWritten written;
  std::optional<MonitorMediaInspected> inspected;
  struct AudioRead {
    MonitorRecordingFile::Closed file;
    MonitorMediaInspectFailure failure = MonitorMediaInspectFailure::none;
  };
  // Read closure is not a complete inspection or a playback permission.
  std::optional<AudioRead> audio_read;
  std::optional<MonitorMediaReadClosed> media_read;
  MonitorCodecProcessFailure failure = MonitorCodecProcessFailure::none;
  bool received = false;
  bool process_closed = false;
  // File authority is either never passed, or its exact process is dead.
  // This is independent of a valid/inspected/playable file or exit status.
  bool released = false;
  bool exit_observed = false;
  int exit_code = -1;
};

struct MonitorCodecAudioRead {
  bool received = false;
  MonitorAudioDecodeState state;
  std::optional<MonitorDecodedAudio> block;
};

struct MonitorCodecMediaRead {
  bool received = false;
  MonitorMediaDecodeState state;
  std::optional<MonitorDecodedAudio> audio;
  std::optional<MonitorDecodedVideo> video;
};

// Blocking codec-client kernel, only on the recorder's consuming worker.
// It never loads FFmpeg, owns a source or acquires the microphone/camera.
// The caller has already reserved the budget, resolved the support root and
// fenced its exact receiver/indicator. A false Start/Audio/Video is NOT a
// release proof: call Finish and retain the enclosing graph until released.
// Interrupt is the only method allowed concurrently; it wakes IO without
// closing/reusing descriptors and may signal only the child's original PIDFD.
// Normal Stop uses Finish; cancellation cannot turn an unfinished file ready.
// Drain before destruction, off UI/callback threads. An uncertain final drain
// retains the entire native state for process lifetime, never retries close.
class MonitorCodecProcess final {
 public:
  static bool Available() noexcept;
  MonitorCodecProcess();
  ~MonitorCodecProcess();
  MonitorCodecProcess(const MonitorCodecProcess&) = delete;
  MonitorCodecProcess& operator=(const MonitorCodecProcess&) = delete;

  bool Start(const MonitorCodecProgram& program, const MonitorMediaOutput& output) noexcept;
  // Exclusive read-only purpose. No writer or source can be admitted afterward.
  bool Inspect(const MonitorCodecProgram& program, const MonitorMediaInput& input) noexcept;
  // Inspect the admitted, shorter view of this exact owned memo. The reply
  // separately attests its prefix and the complete original file.
  bool InspectMemoPrefix(const MonitorCodecProgram& program,
                         const MonitorMediaInput& input) noexcept;
  // Exclusive, previously inspected local file. Open/seek return no PCM;
  // each pull is one credit for at most 1024 owned mono samples at the
  // admitted rate. A received reply can contain a content error. Only Finish
  // can release the loan.
  MonitorCodecAudioRead OpenAudio(const MonitorCodecProgram& program, const MonitorMediaInput& input) noexcept;
  MonitorCodecAudioRead PullAudio() noexcept;
  MonitorCodecAudioRead SeekAudio(std::int64_t position_us) noexcept;
  // One original inspected AAC/VP8 pair, never interchangeable with audio-only
  // or writer purposes. Independent credits, one seek revision and file clock.
  MonitorCodecMediaRead OpenMedia(const MonitorCodecProgram& program, const MonitorMediaInput& input) noexcept;
  MonitorCodecMediaRead PullMediaAudio() noexcept;
  MonitorCodecMediaRead PullMediaVideo() noexcept;
  MonitorCodecMediaRead SeekMedia(std::int64_t position_us) noexcept;
  bool Audio(const LocalPcmBlock& block, std::int64_t first_local_ns) noexcept;
  bool Video(const LocalVideoBlock& block) noexcept;
  void Interrupt() noexcept;
  MonitorCodecFinished Finish() noexcept;

 private:
  struct Impl;
  std::unique_ptr<Impl> impl_;
};

}  // namespace nonet
#endif
