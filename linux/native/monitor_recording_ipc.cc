#include "monitor_recording_ipc.h"

#include "native/local_pcm_queue.h"

#include <sys/socket.h>
#include <fcntl.h>
#include <unistd.h>

#include <array>
#include <cerrno>
#include <cstring>
#include <utility>

namespace nonet::recording_ipc {
namespace {
constexpr std::uint32_t magic = 0x4e4d5231, version = 1;
using Header = std::array<std::uint8_t, 20>;

std::uint32_t Word(const std::uint8_t* source) noexcept {
  return std::uint32_t(source[0]) << 24 | std::uint32_t(source[1]) << 16 |
      std::uint32_t(source[2]) << 8 | source[3];
}
void Word(std::uint8_t* target, std::uint32_t value) noexcept {
  for (int at = 3; at >= 0; --at) {
    target[at] = value & 255;
    value >>= 8;
  }
}
bool Layout(Kind kind, std::size_t size, bool descriptor) noexcept {
  if (size > LocalPcmQueue::max_bytes) return false;
  switch (kind) {
    case Kind::hello: return size == 4 && descriptor;
    case Kind::ownership: return size == 0 && descriptor;
    case Kind::data: return size > 0 && !descriptor;
    case Kind::finish: return size == 0 && !descriptor;
  }
  return false;
}

struct Rights {
  std::array<Descriptor, 2> values;
  std::size_t count = 0;
};

bool ReadBytes(int socket, std::uint8_t* output, std::size_t bytes,
               Rights& rights) noexcept {
  while (bytes) {
    alignas(cmsghdr) std::array<char, CMSG_SPACE(sizeof(int) * 2)> ancillary{};
    iovec data{output, bytes};
    msghdr message{};
    message.msg_iov = &data;
    message.msg_iovlen = 1;
    message.msg_control = ancillary.data();
    message.msg_controllen = ancillary.size();
    ssize_t count;
    do { count = ::recvmsg(socket, &message, MSG_CMSG_CLOEXEC); }
    while (count < 0 && errno == EINTR);
    if (count < 0) return false;
    bool valid = !(message.msg_flags & (MSG_CTRUNC | MSG_TRUNC));
    for (auto* control = CMSG_FIRSTHDR(&message); control;
         control = CMSG_NXTHDR(&message, control)) {
      if (control->cmsg_level != SOL_SOCKET || control->cmsg_type != SCM_RIGHTS ||
          control->cmsg_len < CMSG_LEN(0)) {
        valid = false;
        continue;
      }
      const auto size = control->cmsg_len - CMSG_LEN(0);
      if (size % sizeof(int)) valid = false;
      for (std::size_t at = 0; at + sizeof(int) <= size; at += sizeof(int)) {
        int value = -1;
        std::memcpy(&value, CMSG_DATA(control) + at, sizeof(value));
        Descriptor owned(value);  // Own it even on rejection or CTRUNC.
        const int flags = value < 0 ? -1 : ::fcntl(value, F_GETFD);
        if (flags < 0 || !(flags & FD_CLOEXEC)) valid = false;
        if (rights.count < rights.values.size()) {
          rights.values[rights.count++] = std::move(owned);
        } else {
          valid = false;
        }
      }
    }
    if (count <= 0 || !valid || static_cast<std::size_t>(count) > bytes) return false;
    output += count;
    bytes -= static_cast<std::size_t>(count);
  }
  return true;
}

bool WriteBytes(int socket, const std::uint8_t* source, std::size_t bytes,
                int descriptor) noexcept {
  alignas(cmsghdr) std::array<char, CMSG_SPACE(sizeof(int))> ancillary{};
  bool first = true;
  while (bytes) {
    iovec data{const_cast<std::uint8_t*>(source), bytes};
    msghdr message{};
    message.msg_iov = &data;
    message.msg_iovlen = 1;
    if (first && descriptor >= 0) {
      message.msg_control = ancillary.data();
      message.msg_controllen = ancillary.size();
      auto* control = CMSG_FIRSTHDR(&message);
      control->cmsg_level = SOL_SOCKET;
      control->cmsg_type = SCM_RIGHTS;
      control->cmsg_len = CMSG_LEN(sizeof(int));
      std::memcpy(CMSG_DATA(control), &descriptor, sizeof(descriptor));
    }
    ssize_t count;
    do { count = ::sendmsg(socket, &message, MSG_NOSIGNAL); }
    while (count < 0 && errno == EINTR);
    if (count <= 0 || static_cast<std::size_t>(count) > bytes) return false;
    first = false;  // A descriptor is transferred once, with the first byte.
    source += count;
    bytes -= static_cast<std::size_t>(count);
  }
  return true;
}
}  // namespace

Descriptor::~Descriptor() {
  // An uncertain close must never target an integer which may be reused.
  if (value_ >= 0) ::close(value_);
}
Descriptor::Descriptor(Descriptor&& other) noexcept : value_(other.release()) {}
Descriptor& Descriptor::operator=(Descriptor&& other) noexcept {
  if (this != &other) {
    if (value_ >= 0) ::close(value_);
    value_ = other.release();
  }
  return *this;
}
int Descriptor::release() noexcept { return std::exchange(value_, -1); }

bool Read(int socket, std::uint32_t sequence, Frame& output) noexcept {
  try {
    Rights rights;
    Header header{};
    if (!ReadBytes(socket, header.data(), header.size(), rights) || !sequence ||
        Word(header.data()) != magic || Word(header.data() + 4) != version ||
        Word(header.data() + 16) != sequence) return false;
    const auto kind = static_cast<Kind>(Word(header.data() + 8));
    const auto size = Word(header.data() + 12);
    const bool descriptor = kind == Kind::hello || kind == Kind::ownership;
    if (!Layout(kind, size, descriptor)) return false;
    Frame next;
    next.kind = kind;
    next.bytes.resize(size);
    if (!ReadBytes(socket, next.bytes.data(), size, rights) ||
        rights.count != (descriptor ? 1U : 0U)) return false;
    if (descriptor) next.descriptor = std::move(rights.values[0]);
    output = std::move(next);
    return true;
  } catch (...) {
    return false;
  }
}

bool Write(int socket, std::uint32_t sequence, Kind kind,
           const std::vector<std::uint8_t>& bytes, int descriptor) noexcept {
  if (!sequence || !Layout(kind, bytes.size(), descriptor >= 0)) return false;
  Header header{};
  Word(header.data(), magic);
  Word(header.data() + 4, version);
  Word(header.data() + 8, static_cast<std::uint32_t>(kind));
  Word(header.data() + 12, static_cast<std::uint32_t>(bytes.size()));
  Word(header.data() + 16, sequence);
  return WriteBytes(socket, header.data(), header.size(), descriptor) &&
      WriteBytes(socket, bytes.data(), bytes.size(), -1);
}
}  // namespace nonet::recording_ipc
