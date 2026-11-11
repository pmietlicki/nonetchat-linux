#ifndef NONET_LINUX_MONITOR_PREVIEW_BRIDGE_LINUX_H_
#define NONET_LINUX_MONITOR_PREVIEW_BRIDGE_LINUX_H_

#include "monitor_preview_output.h"
#include <flutter_linux/flutter_linux.h>
#include <flutter/method_call.h>
#include <flutter/method_result.h>
#include <flutter/encodable_value.h>

namespace nonet {

// One engine's manual playback of an already inspected catalogue read. No
// microphone, camera, receiver, SDK factory or global media object is acquired.
// Index the original loan before asynchronous work; retire/join before engine
// dependencies, retaining an uncertain graph until explicit drain retry.
class LinuxMonitorPreviewBridge final {
 public:
  using EngineOwner = std::function<std::shared_ptr<void>()>;
  using Support = std::function<std::string()>;
  LinuxMonitorPreviewBridge(FlBinaryMessenger* messenger, EngineOwner owner,
      MonitorCodecProgram program, Support support = {}, FlTextureRegistrar* textures = nullptr);
  ~LinuxMonitorPreviewBridge();
  LinuxMonitorPreviewBridge(const LinuxMonitorPreviewBridge&) = delete;
  LinuxMonitorPreviewBridge& operator=(const LinuxMonitorPreviewBridge&) = delete;

  std::function<void()> on_retirement_ready;
  bool Handle(const flutter::MethodCall<flutter::EncodableValue>& call,
              std::unique_ptr<flutter::MethodResult<flutter::EncodableValue>>& result) noexcept;
  bool Retire() noexcept;

 private:
  struct Impl;
  std::shared_ptr<Impl> impl_;
};

}  // namespace nonet
#endif
