#ifndef NONET_LINUX_MONITOR_RECORDING_IPC_H_
#define NONET_LINUX_MONITOR_RECORDING_IPC_H_

#include <cstdint>
#include <vector>

namespace nonet::recording_ipc {

// Private parent/codec-helper ABI. Never carried on a NoNetChat peer link.
enum class Kind : std::uint32_t { hello = 1, ownership = 2, data = 3, finish = 4 };

class Descriptor final {
 public:
  explicit Descriptor(int value = -1) noexcept : value_(value) {}
  ~Descriptor();
  Descriptor(const Descriptor&) = delete;
  Descriptor& operator=(const Descriptor&) = delete;
  Descriptor(Descriptor&& other) noexcept;
  Descriptor& operator=(Descriptor&& other) noexcept;
  int get() const noexcept { return value_; }
  int release() noexcept;
 private:
  int value_;
};

struct Frame {
  Kind kind = Kind::finish;
  std::vector<std::uint8_t> bytes;
  Descriptor descriptor;
};

// Exactly one serial reader and one serial writer per endpoint. The session
// retains the socket through their drain; shutdown wakes blocked IO, close
// never races their use of the descriptor. No process-global signal changes.
// Output is replaced only on success. Every delivered descriptor is adopted
// before a malformed/truncated frame is rejected, including ancillary data
// arriving in a body. Stream framing tolerates ordinary partial reads/writes.
bool Read(int socket, std::uint32_t sequence, Frame& output) noexcept;
bool Write(int socket, std::uint32_t sequence, Kind kind,
           const std::vector<std::uint8_t>& bytes = {}, int descriptor = -1) noexcept;

}  // namespace nonet::recording_ipc
#endif
