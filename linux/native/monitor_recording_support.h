#ifndef NONET_LINUX_MONITOR_RECORDING_SUPPORT_H_
#define NONET_LINUX_MONITOR_RECORDING_SUPPORT_H_

#include <string>

namespace nonet {
// Resolve from this running GApplication and XDG, independently of Dart paths.
// Does not create/chmod/adopt a legacy executable-name or another app's folder.
// Call in the parent process before starting a private codec helper.
std::string MonitorRecordingSupportDirectory() noexcept;
}  // namespace nonet
#endif
