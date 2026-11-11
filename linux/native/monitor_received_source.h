#ifndef NONET_LINUX_MONITOR_RECEIVED_SOURCE_H_
#define NONET_LINUX_MONITOR_RECEIVED_SOURCE_H_

#include "monitor_received_media.h"
#include "rtc_peerconnection.h"

#include <functional>
#include <memory>
#include <string>
#include <vector>

namespace nonet {

namespace monitor_internal {
// Pinned SDK adapter, not an authorization/source lease. The provider returns
// an owned new[] array but portable::vector destroys only its elements. Transfer
// that public array to RAII before making the local snapshot; never apply this
// to an arbitrary portable vector or a borrowed caller array.
std::vector<libwebrtc::scoped_refptr<libwebrtc::RTCRtpReceiver>> ReadReceiverSnapshot(
    const libwebrtc::scoped_refptr<libwebrtc::RTCPeerConnection>& peer);
}

struct MonitorReceivedTarget {
  std::string peer, audio_receiver, audio_track, video_receiver, video_track;
};

// One selected RECEIVED source in one engine. Its resolver must borrow only
// from that engine, which keepalive retains through sink removal. Selection,
// Current, Attach and Close run on its original platform thread. No singleton,
// track mutation, volume change, microphone/camera acquisition or network IO.
// The local permit checks current consent AND the confirmed native indicator;
// a source identity alone never grants recording permission.
class MonitorReceivedSource final {
 public:
  using PeerForId = std::function<libwebrtc::scoped_refptr<libwebrtc::RTCPeerConnection>(const std::string&)>;
  using Permit = std::function<bool()>;
  static std::unique_ptr<MonitorReceivedSource> Select(
      MonitorReceivedTarget target, PeerForId resolver, Permit permit,
      std::shared_ptr<void> keepalive, std::shared_ptr<MonitorReceivedMedia> media) noexcept;
  ~MonitorReceivedSource();
  MonitorReceivedSource(const MonitorReceivedSource&) = delete;
  MonitorReceivedSource& operator=(const MonitorReceivedSource&) = delete;

  bool Current() noexcept;
  bool Attach() noexcept;
  // Permanent retirement. False retains original handles and the engine;
  // retry Close after a failed removal, never reselect a fresh track wrapper.
  // An uncertain Add cannot prove safe release by a later no-op Remove.
  bool Close() noexcept;

 private:
  struct Impl;
  explicit MonitorReceivedSource(std::unique_ptr<Impl> impl);
  std::unique_ptr<Impl> impl_;
};

}  // namespace nonet
#endif
