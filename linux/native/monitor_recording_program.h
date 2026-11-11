#ifndef NONET_LINUX_MONITOR_RECORDING_PROGRAM_H_
#define NONET_LINUX_MONITOR_RECORDING_PROGRAM_H_
#include "monitor_codec_process.h"
namespace nonet {
// Build provenance only; never resolved from Dart, a peer, PATH or a URI.
MonitorCodecProgram LinuxMonitorCodecProgram() noexcept;
}
#endif
