// Build-time proof using the actual public SDK, without a microphone, peer,
// personal audio server or invented device. The integration tests cover peers
// and the application's independent factories with a private audio fixture.
#include "libwebrtc.h"
#include "rtc_audio_device.h"

#include <sys/stat.h>
#include <unistd.h>

#include <cstdlib>
#include <filesystem>
#include <iostream>
#include <stdexcept>
#include <string>

namespace {
std::size_t Count(const char* directory) {
  std::size_t count = 0;
  for (const auto& entry : std::filesystem::directory_iterator(directory)) {
    (void)entry;
    ++count;
  }
  return count;
}
void Check(bool condition, const char* reason) {
  if (!condition) throw std::runtime_error(reason);
}
}  // namespace

int main() {
  try {
    const char* server = std::getenv("PULSE_SERVER");
    Check(server && std::string(server).rfind("unix:", 0) == 0,
          "Use an explicitly isolated absent audio server");
    const std::filesystem::path socket(server + 5);
    struct stat parent {};
    Check(socket.is_absolute() && !std::filesystem::exists(socket) &&
              ::lstat(socket.parent_path().c_str(), &parent) == 0 &&
              S_ISDIR(parent.st_mode) && parent.st_uid == ::getuid() &&
              (parent.st_mode & 0777) == 0700,
          "Private audio fixture ownership unavailable");
    const auto threads = Count("/proc/self/task");
    const auto descriptors = Count("/proc/self/fd");
    libwebrtc::LibWebRTC::Initialize();
    for (int attempt = 0; attempt < 2; ++attempt) {
      auto factory = libwebrtc::LibWebRTC::CreateRTCPeerConnectionFactory();
      Check(static_cast<bool>(factory), "Factory allocation failed");
      Check(!factory->Initialize(), "An unavailable audio module was accepted");
      Check(!factory->GetAudioDevice(), "A refused audio module was exposed");
      Check(factory->Terminate(), "Partial native factory did not terminate");
      factory = nullptr;
      Check(Count("/proc/self/task") == threads, "Refused factory retained threads");
      Check(Count("/proc/self/fd") == descriptors, "Refused factory retained descriptors");
    }
    libwebrtc::LibWebRTC::Terminate();
    Check(Count("/proc/self/task") == threads &&
              Count("/proc/self/fd") == descriptors,
          "Native runtime resources remain owned");
    std::cout << "{\"version\":1,\"unavailableRefused\":true,"
                 "\"threadsClosed\":true,\"descriptorsClosed\":true}"
              << std::endl;
    return 0;
  } catch (const std::exception& error) {
    std::cerr << error.what() << std::endl;
    return 1;
  }
}
