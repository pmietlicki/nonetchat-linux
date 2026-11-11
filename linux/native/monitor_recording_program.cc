#include "monitor_recording_program.h"
#include "nonet_monitor_codec_program.h"
#include <glib.h>

namespace nonet {
MonitorCodecProgram LinuxMonitorCodecProgram() noexcept {
  try {
    g_autofree auto* executable = g_file_read_link("/proc/self/exe", nullptr);
    if (!executable || !g_path_is_absolute(executable)) return {};
    g_autofree auto* root = g_path_get_dirname(executable);
    g_autofree auto* path = g_build_filename(root, "lib", "nonet_recording", kMonitorCodecExecutableName, nullptr);
    return path ? MonitorCodecProgram{path, kMonitorCodecExecutableSha256, kMonitorCodecExecutableBytes} : MonitorCodecProgram{};
  } catch (...) { return {}; }
}
}  // namespace nonet
