#ifndef NONET_LINUX_MONITOR_MEDIA_DECODER_H_
#define NONET_LINUX_MONITOR_MEDIA_DECODER_H_

#include "monitor_audio_decoder.h"
#include "monitor_video_decoder.h"
#include <algorithm>
#include <functional>
#include <limits>
#include <utility>

namespace nonet {

struct MonitorMediaDecodeState {
  bool ready = false, audio_eof = false, video_eof = false;
  std::int64_t duration_us = 0, audio_end_us = 0, audio_origin_sample = 0;
  std::int64_t first_video_us = 0, last_video_us = 0;
  std::uint64_t revision = 0;
  MonitorMediaInspectFailure failure = MonitorMediaInspectFailure::none;
};

struct MonitorMediaReadClosed {
  MonitorRecordingFile::Closed audio, video;
  bool released = false, valid = false;
  MonitorMediaInspectFailure failure = MonitorMediaInspectFailure::none;
};

// Helper-only original AAC/VP8 readers, with one serial owner and seek revision.
// Credits never acquire output or playback consent. The common file timeline
// includes the real presentation after audio EOF; it invents no samples/frames.
// A partial seek/open is terminal: neither half may publish more media. Close
// always drains both original readers, retaining either uncertain close result.
class MonitorMediaDecoder final {
 public:
  using Current = std::function<bool()>;
  explicit MonitorMediaDecoder(const std::atomic<bool>& cancelled,
      MonitorMediaInspectionCalls audio = MonitorMediaInspectionCalls(),
      MonitorMediaInspectionCalls video = MonitorMediaInspectionCalls(),
      Current current = [] { return true; })
      : cancelled_(cancelled), current_(std::move(current)),
        audio_(cancelled, std::move(audio)), video_(cancelled, std::move(video)) {}
  MonitorMediaDecoder(const MonitorMediaDecoder&) = delete;
  MonitorMediaDecoder& operator=(const MonitorMediaDecoder&) = delete;

  bool Open(const MonitorMediaInput& input, const MonitorMediaInspected& proof) noexcept {
    if (attempted_ || !Admit()) return Fail(MonitorMediaInspectFailure::input);
    attempted_ = true;
    if (!audio_.Open(input, proof) || !Admit() || !video_.Open(input, proof) || !Admit())
      return DecoderFailure();
    const auto a = audio_.State(); const auto v = video_.State();
    if (!a.ready || !v.ready || a.revision != 1 || v.revision != 1 ||
        v.duration_us != proof.duration_us || a.duration_us > v.duration_us)
      return Fail(MonitorMediaInspectFailure::input);
    state_.duration_us = v.duration_us; state_.audio_end_us = a.duration_us;
    state_.audio_origin_sample = (proof.first_audio_us * 16000 + 500000) / 1000000;
    state_.first_video_us = proof.first_video_us; state_.last_video_us = proof.last_video_us;
    state_.revision = 1; opened_ = true;
    return true;
  }
  MonitorMediaDecodeState State() const noexcept {
    auto state = state_;
    const auto a = audio_.State(); const auto v = video_.State();
    state.ready = opened_ && !closed_ && !cancelled_ &&
        state.failure == MonitorMediaInspectFailure::none && a.ready && v.ready;
    state.audio_eof = state.ready && a.eof; state.video_eof = state.ready && v.eof;
    if (cancelled_ && state.failure == MonitorMediaInspectFailure::none)
      state.failure = MonitorMediaInspectFailure::interrupted;
    return state;
  }
  std::optional<MonitorDecodedAudio> Audio() noexcept {
    if (!Ready()) return {};
    auto value = audio_.Next(); const auto state = audio_.State();
    if (state.failure != MonitorMediaInspectFailure::none || state.revision != state_.revision ||
        (!value && !state.eof) || !Admit()) { DecoderFailure(); return {}; }
    return value;
  }
  std::optional<MonitorDecodedVideo> Video() noexcept {
    if (!Ready()) return {};
    auto value = video_.Next(); const auto state = video_.State();
    if (state.failure != MonitorMediaInspectFailure::none || state.revision != state_.revision ||
        (!value && !state.eof) || !Admit()) { DecoderFailure(); return {}; }
    return value;
  }
  bool Seek(std::int64_t target) noexcept {
    if (!Ready() || target < 0 || target > state_.duration_us ||
        state_.revision == std::numeric_limits<std::uint64_t>::max())
      return Fail(MonitorMediaInspectFailure::input);
    // Keep the last original image for a seek inside its presentation tail.
    // At common EOF neither cursor may manufacture a final credit.
    const auto video_target = target < state_.duration_us ? std::min(target, state_.last_video_us) : target;
    if (!audio_.Seek(std::min(target, state_.audio_end_us)) || !Admit() ||
        !video_.Seek(video_target) || !Admit()) return DecoderFailure();
    if (audio_.State().revision != state_.revision + 1 ||
        video_.State().revision != state_.revision + 1)
      return Fail(MonitorMediaInspectFailure::input);
    ++state_.revision;
    return true;
  }
  MonitorMediaReadClosed Close() noexcept {
    closed_ = true;
    const auto a = audio_.Close(); const auto v = video_.Close();
    DecoderFailureIfAny();
    return {a, v, a.released && v.released,
        opened_ && state_.failure == MonitorMediaInspectFailure::none && !cancelled_ && a.valid && v.valid,
        state_.failure};
  }

 private:
  bool Fail(MonitorMediaInspectFailure reason) noexcept {
    if (state_.failure == MonitorMediaInspectFailure::none) state_.failure = reason;
    return false;
  }
  void DecoderFailureIfAny() noexcept {
    if (audio_.State().failure != MonitorMediaInspectFailure::none) Fail(audio_.State().failure);
    if (video_.State().failure != MonitorMediaInspectFailure::none) Fail(video_.State().failure);
    if (cancelled_) Fail(MonitorMediaInspectFailure::interrupted);
  }
  bool DecoderFailure() noexcept {
    DecoderFailureIfAny();
    return Fail(MonitorMediaInspectFailure::input);
  }
  bool Admit() noexcept {
    if (closed_ || state_.failure != MonitorMediaInspectFailure::none) return false;
    if (cancelled_) return Fail(MonitorMediaInspectFailure::interrupted);
    try { if (current_ && current_()) return true; } catch (...) {}
    return Fail(MonitorMediaInspectFailure::interrupted);
  }
  bool Ready() noexcept { return Admit() && State().ready; }
  const std::atomic<bool>& cancelled_;
  const Current current_;
  MonitorAudioDecoder audio_;
  MonitorVideoDecoder video_;
  MonitorMediaDecodeState state_;
  bool attempted_ = false, opened_ = false, closed_ = false;
};

}  // namespace nonet
#endif
