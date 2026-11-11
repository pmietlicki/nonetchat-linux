#include "webrtc_runtime.h"

#include <cstdint>
#include <mutex>
#include <stdexcept>

namespace nonet {
namespace {
std::mutex runtime_mutex;
std::uint64_t runtime_leases = 0;
}

libwebrtc::scoped_refptr<libwebrtc::RTCPeerConnectionFactory> AcquireLinuxWebRtcFactory(
    const libwebrtc::vector<libwebrtc::string>& trials) {
  std::lock_guard<std::mutex> lock(runtime_mutex);
  // The pinned SDK copies these trials in both the constructor and Initialize.
  // Keep the lock across both, including an explicitly empty trial dictionary.
  libwebrtc::scoped_refptr<libwebrtc::RTCPeerConnectionFactory> factory;
  try {
    libwebrtc::LibWebRTC::InitializeWithFieldTrials(trials);
    factory = libwebrtc::LibWebRTC::CreateRTCPeerConnectionFactory();
    if (!factory || !factory->Initialize())
      throw LinuxWebRtcUnavailable();
  } catch (...) {
    factory = nullptr;
    if (!runtime_leases) libwebrtc::LibWebRTC::Terminate();
    throw;
  }
  ++runtime_leases;
  return factory;
}

void ReleaseLinuxWebRtcRuntime() {
  std::lock_guard<std::mutex> lock(runtime_mutex);
  if (runtime_leases && --runtime_leases == 0) libwebrtc::LibWebRTC::Terminate();
}

}  // namespace nonet
