#ifndef NONET_LINUX_MONITOR_RECORDING_BRIDGE_LINUX_H_
#define NONET_LINUX_MONITOR_RECORDING_BRIDGE_LINUX_H_

#include "monitor_received_source.h"
#include "monitor_recording_permission.h"
#include <flutter/method_call.h>
#include <flutter/method_result.h>
#include <flutter/encodable_value.h>

namespace nonet {

// One build-local plugin's recorder. Probe/stop never initialize a factory or
// acquire capture. The engine owner is borrowed only after local admission,
// then retained until source, helper, native lock duplicate and worker drain.
class LinuxMonitorRecordingBridge final {
 public:
  using EngineOwner = std::function<std::shared_ptr<void>()>;
  using Support = std::function<std::string()>;
  LinuxMonitorRecordingBridge(FlBinaryMessenger* messenger,
      MonitorReceivedSource::PeerForId resolver, EngineOwner owner,
      MonitorCodecProgram program, Support support = {});
  ~LinuxMonitorRecordingBridge();
  LinuxMonitorRecordingBridge(const LinuxMonitorRecordingBridge&) = delete;
  LinuxMonitorRecordingBridge& operator=(const LinuxMonitorRecordingBridge&) = delete;

  // Native retirement may need another main-context turn to finish the worker.
  // The plugin must retain its graph and retry rather than close the SDK early.
  std::function<void()> on_retirement_ready;
  bool Handle(const flutter::MethodCall<flutter::EncodableValue>& call,
              std::unique_ptr<flutter::MethodResult<flutter::EncodableValue>>& result) noexcept;
  bool Retire() noexcept;
  void EngineDrained() noexcept;

 private:
  struct Impl;
  std::shared_ptr<Impl> impl_;
};

}  // namespace nonet
#endif
