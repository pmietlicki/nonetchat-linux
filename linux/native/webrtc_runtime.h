#ifndef NONET_LINUX_WEBRTC_RUNTIME_H_
#define NONET_LINUX_WEBRTC_RUNTIME_H_

#include "libwebrtc.h"
#include <stdexcept>

namespace nonet {

// The native method bridge reports this recoverable factory refusal to Dart.
// It grants no session/runtime lease and leaves initialization retryable.
class LinuxWebRtcUnavailable final : public std::runtime_error {
 public:
  LinuxWebRtcUnavailable() : std::runtime_error("Native WebRTC audio unavailable") {}
};

// libwebrtc's SSL/field-trial initialization is process-global, but each
// returned factory owns its threads and devices. Serialize initialization
// through factory creation, and clean SSL only after the last drained factory.
// This lease holds no peer, stream, source, identity or application service.
libwebrtc::scoped_refptr<libwebrtc::RTCPeerConnectionFactory> AcquireLinuxWebRtcFactory(
    const libwebrtc::vector<libwebrtc::string>& trials);
void ReleaseLinuxWebRtcRuntime();

}  // namespace nonet
#endif
