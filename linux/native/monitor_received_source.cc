#include "monitor_received_source.h"
#include "rtc_rtp_receiver.h"

#include <glib.h>
#include <algorithm>
#include <new>

namespace nonet {
namespace monitor_internal {
std::vector<libwebrtc::scoped_refptr<libwebrtc::RTCRtpReceiver>> ReadReceiverSnapshot(
    const libwebrtc::scoped_refptr<libwebrtc::RTCPeerConnection>& peer) {
  if (!peer) return {};
  using Receiver = libwebrtc::scoped_refptr<libwebrtc::RTCRtpReceiver>;
  auto returned = peer->receivers();
  const auto count = returned.size();
  auto* array = count ? const_cast<Receiver*>(returned.data()) : nullptr;
  // libwebrtc.m150.7871.03 rtc_peerconnection_impl.cc:receivers returns its
  // std::vector through portable.h's new T[size] constructor; its destructor
  // omits delete[]. Replace the wrapper with an empty SAME-TYPE object without
  // first destroying the transferred elements. No private fields, offsets,
  // allocation cookie arithmetic, cache edits or leak suppressions.
  new (&returned) decltype(returned)();
  const std::unique_ptr<Receiver[]> owned(array);
  if (!count) return {};
  return std::vector<Receiver>(owned.get(), owned.get() + count);
}
}  // namespace monitor_internal
namespace {
using libwebrtc::scoped_refptr;
bool Identifier(const std::string& value) {
  if (value.empty() || std::any_of(value.begin(), value.end(), [](unsigned char c) {
        return c <= 0x20 || c == 0x7f;
      }) || !g_utf8_validate(value.data(), value.size(), nullptr)) return false;
  // Same UTF-16 limit as LocalAudioPeer._targetFrom and the Windows bridge.
  glong length = 0;
  auto* wide = g_utf8_to_utf16(value.data(), value.size(), nullptr, &length, nullptr);
  const bool valid = wide && length > 0 && length <= 256;
  g_free(wide);
  return valid;
}
bool Live(const scoped_refptr<libwebrtc::RTCMediaTrack>& track,
          const std::string& id, const char* kind) {
  return track && track->id().std_string() == id && track->kind().std_string() == kind &&
      track->state() == libwebrtc::RTCMediaTrack::kLive && track->enabled();
}
struct Selected {
  scoped_refptr<libwebrtc::RTCRtpReceiver> receiver;
  scoped_refptr<libwebrtc::RTCMediaTrack> track;
};
std::optional<Selected> Find(const scoped_refptr<libwebrtc::RTCPeerConnection>& peer,
    const std::string& receiver_id, const std::string& track_id, bool video) {
  std::optional<Selected> result;
  for (const auto& receiver : monitor_internal::ReadReceiverSnapshot(peer)) {
    if (!receiver || receiver->id().std_string() != receiver_id) continue;
    if (result || receiver->media_type() != (video ? libwebrtc::RTCMediaType::VIDEO :
        libwebrtc::RTCMediaType::AUDIO)) return std::nullopt;
    const auto track = receiver->track();
    if (!Live(track, track_id, video ? "video" : "audio")) return std::nullopt;
    result = Selected{receiver, track};
  }
  return result;
}
}  // namespace

struct MonitorReceivedSource::Impl {
  struct Audio final : libwebrtc::AudioTrackSink {
    std::shared_ptr<MonitorReceivedMedia> media;
    explicit Audio(std::shared_ptr<MonitorReceivedMedia> value) : media(std::move(value)) {}
    void OnData(const void* pcm, int bits, int rate, std::size_t channels,
                std::size_t frames) override { media->Audio(pcm, bits, rate, channels, frames); }
  };
  struct Video final : libwebrtc::RTCVideoRenderer<scoped_refptr<libwebrtc::RTCVideoFrame>> {
    std::shared_ptr<MonitorReceivedMedia> media;
    explicit Video(std::shared_ptr<MonitorReceivedMedia> value) : media(std::move(value)) {}
    void OnFrame(scoped_refptr<libwebrtc::RTCVideoFrame> frame) override {
      // Getters describe this borrowed frame only; all owned copies are made
      // before returning. No SDK/policy queries, encoding, file IO or wait.
      try {
        if (frame) media->Video({frame->width(), frame->height(),
            static_cast<int>(frame->rotation()), frame->DataY(), frame->DataU(), frame->DataV(),
            frame->StrideY(), frame->StrideU(), frame->StrideV(), 0});
        else media->Video({0, 0, 0, nullptr, nullptr, nullptr, 0, 0, 0, 0});
      } catch (...) { media->Video({0, 0, 0, nullptr, nullptr, nullptr, 0, 0, 0, 0}); }
    }
  };
  const std::thread::id thread = std::this_thread::get_id();
  MonitorReceivedTarget target;
  PeerForId resolver;
  Permit permit;
  std::shared_ptr<void> keepalive;
  std::shared_ptr<MonitorReceivedMedia> media;
  scoped_refptr<libwebrtc::RTCPeerConnection> peer;
  Selected audio, video;
  Audio audio_sink;
  Video video_sink;
  bool retired = false, attempted = false, audio_attached = false, video_attached = false;
  bool audio_admitting = false, video_admitting = false;
  bool uncertain_add = false;
  Impl(MonitorReceivedTarget selection, PeerForId lookup, Permit permission,
       std::shared_ptr<void> owner, std::shared_ptr<MonitorReceivedMedia> ingress)
      : target(std::move(selection)), resolver(std::move(lookup)), permit(std::move(permission)),
        keepalive(std::move(owner)), media(std::move(ingress)), audio_sink(media), video_sink(media) {}

  bool Current() {
    if (std::this_thread::get_id() != thread || retired || !permit || !permit() || retired) return false;
    const auto current = resolver(target.peer);
    if (!current || current.get() != peer.get() ||
        current->peer_connection_state() != libwebrtc::RTCPeerConnectionStateConnected ||
        !Live(audio.track, target.audio_track, "audio") ||
        !Find(current, target.audio_receiver, target.audio_track, false)) return false;
    return target.video_receiver.empty() || (Live(video.track, target.video_track, "video") &&
        Find(current, target.video_receiver, target.video_track, true).has_value());
  }
  bool Close() noexcept {
    media->Seal(); // Even a wrong-thread disposal permanently stops copying.
    if (std::this_thread::get_id() != thread) return false;
    retired = true;
    // AddSink/AddRenderer may reenter local stop before the SDK wrapper has
    // indexed its own sink table. Removing through that incomplete wrapper
    // could do nothing and falsely clear our ownership. The outer admission
    // finishes the exact wrapper first, then retries its terminal removal.
    if (video_attached && !video_admitting) {
      try {
        static_cast<libwebrtc::RTCVideoTrack*>(video.track.get())->RemoveRenderer(&video_sink);
        video_attached = false;
      } catch (...) {}
    }
    if (audio_attached && !audio_admitting) {
      try {
        static_cast<libwebrtc::RTCAudioTrack*>(audio.track.get())->RemoveSink(&audio_sink);
        audio_attached = false;
      } catch (...) {}
    }
    // The pinned SDK serializes original-wrapper removal with delivery (see
    // remote_audio_source sink_lock_ and VideoSinkAdapter::crt_sec_).
    // Thus successful removals, not a timer/queue count, drain admitted calls.
    return !audio_attached && !video_attached && !uncertain_add;
  }
};

MonitorReceivedSource::MonitorReceivedSource(std::unique_ptr<Impl> impl) : impl_(std::move(impl)) {}
MonitorReceivedSource::~MonitorReceivedSource() {
  if (impl_ && !impl_->Close()) {
    // Retain the exact source, sink, media and engine for process lifetime.
    // A failed removal must never free a callback target or select a successor.
    (void)impl_.release();
  }
}
std::unique_ptr<MonitorReceivedSource> MonitorReceivedSource::Select(
    MonitorReceivedTarget target, PeerForId resolver, Permit permit,
    std::shared_ptr<void> keepalive, std::shared_ptr<MonitorReceivedMedia> media) noexcept {
  try {
    const bool video = !target.video_receiver.empty() || !target.video_track.empty();
    if (!resolver || !permit || !keepalive || !media || !Identifier(target.peer) ||
        !Identifier(target.audio_receiver) || !Identifier(target.audio_track) ||
        (video && (!Identifier(target.video_receiver) || !Identifier(target.video_track) ||
                   target.video_receiver == target.audio_receiver)) || !permit()) return {};
    auto state = std::make_unique<Impl>(std::move(target), std::move(resolver), std::move(permit),
                                      std::move(keepalive), std::move(media));
    state->peer = state->resolver(state->target.peer);
    if (!state->peer || state->peer->peer_connection_state() != libwebrtc::RTCPeerConnectionStateConnected) return {};
    const auto audio = Find(state->peer, state->target.audio_receiver, state->target.audio_track, false);
    if (!audio) return {};
    state->audio = *audio;
    if (video) {
      const auto selected = Find(state->peer, state->target.video_receiver, state->target.video_track, true);
      if (!selected) return {};
      state->video = *selected;
    }
    if (!state->Current()) return {};
    return std::unique_ptr<MonitorReceivedSource>(new MonitorReceivedSource(std::move(state)));
  } catch (...) { return {}; }
}
bool MonitorReceivedSource::Current() noexcept {
  try { return impl_ && impl_->Current(); } catch (...) { return false; }
}
bool MonitorReceivedSource::Attach() noexcept {
  try {
    if (!impl_ || impl_->attempted || !impl_->Current()) return false;
    impl_->attempted = true;
    if (!impl_->media->Activate()) return false;
    // Index each attempt before entering SDK code, which can callback inline.
    impl_->audio_attached = impl_->audio_admitting = true;
    try {
      static_cast<libwebrtc::RTCAudioTrack*>(impl_->audio.track.get())->AddSink(&impl_->audio_sink);
    } catch (...) { impl_->audio_admitting = false; impl_->uncertain_add = true; throw; }
    impl_->audio_admitting = false;
    if (!impl_->Current() || !impl_->media->state().accepting) { impl_->Close(); return false; }
    if (!impl_->target.video_receiver.empty()) {
      impl_->video_attached = impl_->video_admitting = true;
      try {
        static_cast<libwebrtc::RTCVideoTrack*>(impl_->video.track.get())->AddRenderer(&impl_->video_sink);
      } catch (...) { impl_->video_admitting = false; impl_->uncertain_add = true; throw; }
      impl_->video_admitting = false;
    }
    if (impl_->Current() && impl_->media->state().accepting) return true;
  } catch (...) {}
  if (impl_) impl_->Close();
  return false;
}
bool MonitorReceivedSource::Close() noexcept { return !impl_ || impl_->Close(); }

}  // namespace nonet
