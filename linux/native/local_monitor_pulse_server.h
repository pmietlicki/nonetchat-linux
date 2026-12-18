#ifndef NONET_LINUX_LOCAL_MONITOR_PULSE_SERVER_H_
#define NONET_LINUX_LOCAL_MONITOR_PULSE_SERVER_H_

#include <functional>
#include <optional>
#include <sstream>
#include <string>
#include <sys/un.h>

namespace nonet {

// Use exactly one absolute local socket. Pulse must not expand a remote
// fallback or choose another endpoint. The caller disables autospawn.
inline std::optional<std::string> LocalMonitorPulseServer(
    const std::function<std::string(const char*)>& environment) {
  const auto endpoint = [](std::string path) -> std::optional<std::string> {
    if (path.compare(0, 5, "unix:") == 0) path.erase(0, 5);
    if (path.empty() || path.front() != '/' || path.size() >= sizeof(sockaddr_un::sun_path) ||
        path.find_first_of("\t\r\n ") != std::string::npos || path.find('\0') != std::string::npos)
      return {};
    return "unix:" + path;
  };
  const auto configured = environment("PULSE_SERVER");
  if (!configured.empty()) {
    std::istringstream addresses(configured);
    std::string address;
    while (addresses >> address) {
      if (const auto local = endpoint(address)) return local;
    }
    return {};
  }
  const auto pulse = environment("PULSE_RUNTIME_PATH");
  if (!pulse.empty()) return endpoint(pulse + "/native");
  const auto xdg = environment("XDG_RUNTIME_DIR");
  return xdg.empty() ? std::nullopt : endpoint(xdg + "/pulse/native");
}

}  // namespace nonet
#endif
