#include "monitor_codec_worker.h"
#include <cstring>
#include <sys/stat.h>
#include <unistd.h>
int main(int argc, char** argv) {
  if (argc != 2 || std::strcmp(argv[1], "--nonet-codec-v1")) return 64;
  // Parent executes a size/SHA-checked open file through /proc/self/fd/4.
  // Close that pin before accepting any account capability; never confuse
  // another inherited descriptor with the actual running executable.
  struct stat pinned{}, running{};
  if (::fstat(4, &pinned) || ::stat("/proc/self/exe", &running) ||
      !S_ISREG(pinned.st_mode) || pinned.st_dev != running.st_dev ||
      pinned.st_ino != running.st_ino) return 65;
  if (::close(4)) return 66;
  return nonet::RunMonitorCodecWorker(3);
}
