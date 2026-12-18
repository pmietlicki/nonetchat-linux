#include "monitor_codec_process.h"
#include "monitor_recording_ipc.h"

#include <glib.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <poll.h>
#include <spawn.h>
#include <fcntl.h>
#include <unistd.h>
#include <dlfcn.h>
#include <signal.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cerrno>
#include <climits>
#include <cstdio>
#include <fstream>
#include <limits>
#include <cstring>
#include <cstdlib>
#include <mutex>
#include <stdexcept>
#include <utility>
#include <vector>

namespace nonet {
namespace {
namespace ipc = recording_ipc;
using CloseFrom = int (*)(posix_spawn_file_actions_t*, int);
CloseFrom CloseFromApi() {
  return reinterpret_cast<CloseFrom>(::dlsym(RTLD_DEFAULT, "posix_spawn_file_actions_addclosefrom_np"));
}
int OpenPidFd() {
#ifdef SYS_pidfd_open
  return static_cast<int>(::syscall(SYS_pidfd_open, ::getpid(), 0));
#else
  errno = ENOSYS;
  return -1;
#endif
}
int SignalPidFd(int identity, int signal) {
#ifdef SYS_pidfd_send_signal
  return static_cast<int>(::syscall(SYS_pidfd_send_signal, identity, signal, nullptr, 0));
#else
  errno = ENOSYS;
  return -1;
#endif
}
bool SameExecutable(const struct stat& a, const struct stat& b) {
  return a.st_dev == b.st_dev && a.st_ino == b.st_ino && a.st_uid == b.st_uid &&
      a.st_mode == b.st_mode && a.st_size == b.st_size &&
      a.st_mtim.tv_sec == b.st_mtim.tv_sec && a.st_mtim.tv_nsec == b.st_mtim.tv_nsec &&
      a.st_ctim.tv_sec == b.st_ctim.tv_sec && a.st_ctim.tv_nsec == b.st_ctim.tv_nsec;
}
ipc::Descriptor Pin(const MonitorCodecProgram& program, struct stat& identity,
                    const std::atomic<bool>& cancelled) {
  if (program.path.empty() || program.path.front() != '/' ||
      program.path.find('\0') != std::string::npos || !program.bytes ||
      program.sha256.size() != 64 ||
      program.sha256.find_first_not_of("0123456789abcdef") != std::string::npos) return ipc::Descriptor();
  ipc::Descriptor input(::open(program.path.c_str(), O_RDONLY | O_NOFOLLOW | O_CLOEXEC | O_NONBLOCK));
  if (input.get() < 0 || ::fstat(input.get(), &identity) || !S_ISREG(identity.st_mode) ||
      identity.st_nlink != 1 || (identity.st_uid != ::geteuid() && identity.st_uid != 0) ||
      !(identity.st_mode & 0111) || (identity.st_mode & 06022) ||
      identity.st_size <= 0 || static_cast<std::uint64_t>(identity.st_size) != program.bytes) return ipc::Descriptor();
  std::unique_ptr<GChecksum, decltype(&g_checksum_free)> digest(
      g_checksum_new(G_CHECKSUM_SHA256), g_checksum_free);
  if (!digest) return ipc::Descriptor();
  std::array<std::uint8_t, BUFSIZ> bytes{};
  std::uint64_t offset = 0;
  while (offset < program.bytes) {
    if (cancelled) return ipc::Descriptor();
    const auto count = std::min<std::uint64_t>(bytes.size(), program.bytes - offset);
    ssize_t read;
    do { read = ::pread(input.get(), bytes.data(), count, static_cast<off_t>(offset)); }
    while (read < 0 && errno == EINTR);
    if (read <= 0 || static_cast<std::uint64_t>(read) > count) return ipc::Descriptor();
    g_checksum_update(digest.get(), bytes.data(), read);
    offset += static_cast<std::uint64_t>(read);
  }
  struct stat after{};
  if (::fstat(input.get(), &after) || !SameExecutable(identity, after) ||
      program.sha256 != g_checksum_get_string(digest.get())) return ipc::Descriptor();
  // All sources of dup2 are above the two fixed child descriptors.
  return ipc::Descriptor(::fcntl(input.get(), F_DUPFD_CLOEXEC, 5));
}
bool OriginalChild(int descriptor, pid_t child) {
  // Kernel validation before publication: Interrupt must never signal a plain
  // file or another process, even if a malformed hello carries its descriptor.
  if (descriptor < 0 || child <= 0 || SignalPidFd(descriptor, 0) != 0) return false;
  std::ifstream information("/proc/self/fdinfo/" + std::to_string(descriptor));
  std::string line;
  while (std::getline(information, line)) {
    if (line.rfind("Pid:", 0) != 0) continue;
    const auto value = line.substr(4);
    char* after = nullptr;
    errno = 0;
    const auto parsed = std::strtol(value.c_str(), &after, 10);
    if (errno || after == value.c_str() || parsed != child) return false;
    while (*after == ' ' || *after == '\t' || *after == '\r') ++after;
    return !*after && SignalPidFd(descriptor, 0) == 0;
  }
  return false;
}
void Append32(std::vector<std::uint8_t>& out, std::uint32_t value) {
  for (int shift = 24; shift >= 0; shift -= 8) out.push_back(value >> shift & 255);
}
void Append64(std::vector<std::uint8_t>& out, std::uint64_t value) {
  Append32(out, value >> 32); Append32(out, value & 0xffffffffU);
}
void Text(std::vector<std::uint8_t>& out, const std::string& value, std::size_t maximum) {
  if (value.empty() || value.size() > maximum || value.find('\0') != std::string::npos) {
    throw std::invalid_argument("Invalid local codec binding");
  }
  Append32(out, static_cast<std::uint32_t>(value.size()));
  out.insert(out.end(), value.begin(), value.end());
}
struct Bytes {
  const std::vector<std::uint8_t>& input;
  std::size_t at = 0;
  std::uint32_t U32() {
    if (input.size() - at < 4) throw std::invalid_argument("Incomplete codec result");
    std::uint32_t value = 0;
    for (int i = 0; i < 4; ++i) value = value << 8 | input[at++];
    return value;
  }
  std::uint64_t U64() { const auto hi = U32(); return std::uint64_t(hi) << 32 | U32(); }
  std::int64_t I64() {
    const auto value = U64();
    if (value > INT64_MAX) throw std::invalid_argument("Invalid codec counter");
    return static_cast<std::int64_t>(value);
  }
  bool Bool() {
    const auto value = U32();
    if (value > 1) throw std::invalid_argument("Invalid codec boolean");
    return value == 1;
  }
  std::string Text(std::size_t maximum) {
    const auto size = U32();
    if (size > maximum || size > input.size() - at) throw std::invalid_argument("Invalid codec text");
    std::string result(input.begin() + at, input.begin() + at + size);
    at += size;
    return result;
  }
};
}  // namespace

struct MonitorCodecProcess::Impl {
  // Only Interrupt takes state_mutex without worker_mutex. Neither operation
  // closes a descriptor which another admitted operation can still use.
  std::mutex worker_mutex, state_mutex;
  std::atomic<bool> cancelled{false};
  ipc::Descriptor control, identity, executable;
  struct stat executable_identity{};
  bool attempted = false, spawned = false, passed_authority = false, accepting = false;
  bool ended = false;
  bool inspecting = false, recovering = false, reading_audio = false, reading_media = false;
  MonitorMediaDecodeState media_state;
  std::int64_t next_media_audio = 0, next_media_video = 0, previous_media_video = -1;
  MonitorAudioDecodeState audio_state;
  std::int64_t next_audio_sample = 0;
  std::uint64_t expected_bytes = 0;
  std::string expected_hash;
  pid_t child = -1;
  std::uint32_t sequence = 3;
  std::uint64_t budget = 0;
  MonitorRecordingContainer container = MonitorRecordingContainer::audio_m4a;
  MonitorCodecFinished result;

  bool Fail(MonitorCodecProcessFailure failure) {
    if (result.failure == MonitorCodecProcessFailure::none) result.failure = failure;
    accepting = false;
    return false;
  }
  void Interrupt() noexcept {
    std::lock_guard<std::mutex> held(state_mutex);
    if (ended) return;
    cancelled = true;
    if (control.get() >= 0) ::shutdown(control.get(), SHUT_RDWR);
    if (identity.get() >= 0) SignalPidFd(identity.get(), SIGKILL);
  }
  bool Drain() noexcept {
    if (identity.get() >= 0) {
      pollfd proof{identity.get(), POLLIN, 0};
      int observed;
      do { observed = ::poll(&proof, 1, -1); } while (observed < 0 && errno == EINTR);
      if (observed != 1 || !(proof.revents & (POLLIN | POLLHUP))) {
        Fail(MonitorCodecProcessFailure::child);
        return false; // Retain every descriptor and graph barrier for retry.
      }
      result.process_closed = true;
      // No raw-PID wait or signal: a Dart/GLib reaper may already have run.
      // P_PIDFD (Linux wait.h value 3) still names only this original child.
      siginfo_t status{};
      int observed_status;
      do { observed_status = ::waitid(static_cast<idtype_t>(3),
                                     static_cast<id_t>(identity.get()), &status,
                                     WEXITED | WNOHANG); }
      while (observed_status < 0 && errno == EINTR);
      if (observed_status == 0 && status.si_pid) {
        result.exit_observed = true;
        result.exit_code = status.si_code == CLD_EXITED ? status.si_status : -status.si_status;
        if (result.exit_code != 0 && !cancelled) Fail(MonitorCodecProcessFailure::child);
      }
      // ECHILD is not proof of zero exit; the native reply and PIDFD closure
      // remain separate witnesses. Unexpected wait errors never grant validity.
      if (observed_status < 0 && errno != ECHILD) Fail(MonitorCodecProcessFailure::child);
    } else if (!spawned) {
      result.process_closed = true;
    }
    result.released = !passed_authority || result.process_closed;
    if (!result.released) return false;
    {
      std::lock_guard<std::mutex> held(state_mutex);
      control = ipc::Descriptor();
      identity = ipc::Descriptor();
      executable = ipc::Descriptor();
      ended = true;
    }
    return true;
  }
  bool Exchange(const std::vector<std::uint8_t>& request, ipc::Frame& reply) {
    if (cancelled || !sequence || control.get() < 0) return Fail(
        cancelled ? MonitorCodecProcessFailure::interrupted : MonitorCodecProcessFailure::protocol);
    const auto serial = sequence++;
    if (!ipc::Write(control.get(), serial, ipc::Kind::data, request) ||
        !ipc::Read(control.get(), serial, reply) || reply.kind != ipc::Kind::data) {
      return Fail(cancelled ? MonitorCodecProcessFailure::interrupted : MonitorCodecProcessFailure::protocol);
    }
    return true;
  }
  bool Roundtrip(const std::vector<std::uint8_t>& request) {
    ipc::Frame reply;
    if (!Exchange(request, reply)) return false;
    Bytes bytes{reply.bytes};
    const bool admitted = bytes.Bool();
    if (bytes.at != reply.bytes.size()) return Fail(MonitorCodecProcessFailure::protocol);
    accepting = admitted;
    return admitted;
  }
  MonitorCodecAudioRead AudioRoundtrip(const std::vector<std::uint8_t>& request,
                                      std::uint32_t operation, std::int64_t target = 0) {
    ipc::Frame reply;
    if (!Exchange(request, reply)) return {};
    Bytes bytes{reply.bytes};
    if (bytes.U32() != 1 || bytes.U32() != operation) throw std::invalid_argument("Invalid audio read reply ABI");
    const auto failure = bytes.U32();
    if (failure > static_cast<unsigned>(MonitorMediaInspectFailure::interrupted)) {
      throw std::invalid_argument("Invalid audio read failure");
    }
    MonitorCodecAudioRead value;
    auto& state = value.state;
    state.failure = static_cast<MonitorMediaInspectFailure>(failure);
    state.ready = bytes.Bool(); state.eof = bytes.Bool();
    state.duration_us = bytes.I64(); state.revision = bytes.U64();
    const bool block = bytes.Bool();
    const bool initial = operation == 5, seeking = operation == 7;
    if (failure) {
      if (state.ready || state.eof || block ||
          state.duration_us != (initial ? 0 : audio_state.duration_us) ||
          state.revision != (initial ? 0 : audio_state.revision)) {
        throw std::invalid_argument("Unbound failed audio read");
      }
    } else {
      constexpr auto maximum_us = MonitorMediaWriter::max_duration_ns / 1000;
      if (!state.ready || state.duration_us <= 0 || state.duration_us > maximum_us ||
          state.revision != (initial ? 1 : audio_state.revision + (seeking ? 1 : 0)) ||
          (!initial && state.duration_us != audio_state.duration_us)) {
        throw std::invalid_argument("Unbound audio read state");
      }
      // The original file purpose fixes the sample clock. Reconstruct the
      // exact sample count from the rounded microsecond presentation.
      const std::uint32_t rate = container == MonitorRecordingContainer::voice_memo_m4a ? 44100 : 16000;
      const auto end_sample = (state.duration_us * rate + 500000) / 1000000;
      if (end_sample <= 0 || (end_sample * 1000000 + rate / 2) / rate != state.duration_us) {
        throw std::invalid_argument("Invalid sample presentation");
      }
      auto next = initial ? 0 : seeking ? (target == state.duration_us ? end_sample :
          (target * rate + 999999) / 1000000) : next_audio_sample;
      if (next < 0 || next > end_sample || ((initial || seeking) &&
          (block || state.eof != (seeking && target == state.duration_us)))) {
        throw std::invalid_argument("Unbound audio seek reply");
      }
      if (block) {
        const auto first = bytes.I64(); const auto frames = bytes.U32();
        if (operation != 6 || state.eof || audio_state.eof || first != next || !frames ||
            frames > 1024 || frames > static_cast<std::uint64_t>(end_sample - next) ||
            reply.bytes.size() - bytes.at != frames * 2U) {
          throw std::invalid_argument("Invalid credited PCM block");
        }
        MonitorDecodedAudio decoded;
        decoded.first_sample = first; decoded.revision = state.revision;
        decoded.pcm = {rate, 1, frames, {}};
        decoded.pcm.samples.resize(frames);
        for (auto& sample : decoded.pcm.samples) {
          const auto bits = static_cast<std::uint16_t>(std::uint16_t(reply.bytes[bytes.at]) << 8 |
                                                      reply.bytes[bytes.at + 1]);
          std::memcpy(&sample, &bits, sizeof(bits)); bytes.at += 2;
        }
        next += frames; value.block = std::move(decoded);
      } else if (operation == 6 && (!state.eof || next != end_sample)) {
        throw std::invalid_argument("Premature audio EOF");
      }
      next_audio_sample = next;
    }
    if (bytes.at != reply.bytes.size()) throw std::invalid_argument("Trailing audio read bytes");
    if (cancelled) { Fail(MonitorCodecProcessFailure::interrupted); return {}; }
    audio_state = state; value.received = true;
    return value;
  }
  MonitorCodecMediaRead MediaRoundtrip(const std::vector<std::uint8_t>& request,
      std::uint32_t operation, std::int64_t target = 0) {
    ipc::Frame reply;
    if (!Exchange(request, reply)) return {};
    Bytes bytes{reply.bytes};
    if (bytes.U32() != 1 || bytes.U32() != operation) throw std::invalid_argument("Invalid media read ABI");
    const auto failure = bytes.U32();
    if (failure > static_cast<unsigned>(MonitorMediaInspectFailure::interrupted))
      throw std::invalid_argument("Invalid media failure");
    MonitorCodecMediaRead value;
    auto& state = value.state;
    state.failure = static_cast<MonitorMediaInspectFailure>(failure);
    state.ready = bytes.Bool(); state.audio_eof = bytes.Bool(); state.video_eof = bytes.Bool();
    state.duration_us = bytes.I64(); state.audio_end_us = bytes.I64(); state.audio_origin_sample = bytes.I64();
    state.first_video_us = bytes.I64(); state.last_video_us = bytes.I64(); state.revision = bytes.U64();
    const bool initial = operation == 9, seeking = operation == 12;
    const auto& old = media_state;
    const bool same_clock = state.duration_us == old.duration_us && state.audio_end_us == old.audio_end_us &&
        state.audio_origin_sample == old.audio_origin_sample && state.first_video_us == old.first_video_us &&
        state.last_video_us == old.last_video_us;
    const bool has_audio = bytes.Bool();
    if (failure) {
      if (state.ready || state.audio_eof || state.video_eof || has_audio || !same_clock || state.revision != old.revision)
        throw std::invalid_argument("Unbound failed media read");
    } else {
      constexpr auto maximum_us = MonitorMediaWriter::max_duration_ns / 1000;
      if (!state.ready || state.duration_us <= 0 || state.duration_us > maximum_us ||
          state.audio_end_us <= 0 || state.audio_end_us > state.duration_us ||
          state.first_video_us < 0 || state.last_video_us <= state.first_video_us ||
          state.last_video_us >= state.duration_us ||
          state.revision != (initial ? 1 : old.revision + (seeking ? 1 : 0)) || (!initial && !same_clock))
        throw std::invalid_argument("Unbound media clock");
      const auto end = (state.audio_end_us * 16000 + 500000) / 1000000;
      if (state.audio_origin_sample < 0 || state.audio_origin_sample >= end ||
          (end * 1000000 + 8000) / 16000 != state.audio_end_us)
        throw std::invalid_argument("Invalid media sample clock");
      auto next = initial ? state.audio_origin_sample : seeking ?
          std::max(state.audio_origin_sample, std::min(end, (target * 16000 + 999999) / 1000000)) : next_media_audio;
      if (initial || seeking) {
        if (has_audio || state.audio_eof != (seeking && target >= state.audio_end_us) ||
            state.video_eof != (seeking && target == state.duration_us))
          throw std::invalid_argument("Media seek returned bytes or stale EOF");
      } else if (operation == 10) {
        if (state.video_eof != old.video_eof) throw std::invalid_argument("Audio credit changed video cursor");
      } else if (operation == 11) {
        if (has_audio || state.audio_eof != old.audio_eof) throw std::invalid_argument("Video credit changed audio cursor");
      }
      if (has_audio) {
        const auto first = bytes.I64(); const auto frames = bytes.U32();
        if (operation != 10 || state.audio_eof || old.audio_eof || first != next || frames == 0 || frames > 1024 ||
            frames > static_cast<std::uint64_t>(end - next) || reply.bytes.size() - bytes.at < frames * 2U + 4U)
          throw std::invalid_argument("Invalid media PCM credit");
        MonitorDecodedAudio pcm;
        pcm.first_sample = first; pcm.revision = state.revision; pcm.pcm = {16000, 1, frames, {}};
        pcm.pcm.samples.resize(frames);
        for (auto& sample : pcm.pcm.samples) {
          const auto bits = static_cast<std::uint16_t>(std::uint16_t(reply.bytes[bytes.at]) << 8 | reply.bytes[bytes.at + 1]);
          std::memcpy(&sample, &bits, sizeof(bits)); bytes.at += 2;
        }
        next += frames; value.audio = std::move(pcm);
      } else if (operation == 10 && (!state.audio_eof || next != end)) {
        throw std::invalid_argument("Premature media audio EOF");
      }
      next_media_audio = next;
    }
    const bool has_video = bytes.Bool();
    if (has_video) {
      if (failure || operation != 11 || state.video_eof || old.video_eof ||
          reply.bytes.size() - bytes.at != MonitorDecodedVideo::rgba_bytes + 16)
        throw std::invalid_argument("Unbound media pixel credit");
      MonitorDecodedVideo pixels;
      pixels.presentation_us = bytes.I64(); pixels.duration_us = bytes.I64(); pixels.revision = state.revision;
      if (pixels.presentation_us < next_media_video || pixels.presentation_us <= previous_media_video ||
          (previous_media_video < 0 && next_media_video == state.first_video_us && pixels.presentation_us != state.first_video_us) ||
          pixels.presentation_us > state.last_video_us || pixels.duration_us <= 0 ||
          pixels.duration_us > state.duration_us - pixels.presentation_us)
        throw std::invalid_argument("Invalid media image presentation");
      pixels.rgba.assign(reply.bytes.begin() + bytes.at, reply.bytes.end()); bytes.at = reply.bytes.size();
      previous_media_video = pixels.presentation_us; value.video = std::move(pixels);
    } else if (!failure && operation == 11 && (!state.video_eof ||
        (!old.video_eof && previous_media_video != state.last_video_us))) {
      throw std::invalid_argument("Premature media video EOF");
    }
    if (bytes.at != reply.bytes.size()) throw std::invalid_argument("Trailing media credit bytes");
    if (initial || seeking) {
      next_media_video = initial ? state.first_video_us : std::max(state.first_video_us, std::min(target, state.last_video_us));
      previous_media_video = -1;
    }
    if (cancelled) { Fail(MonitorCodecProcessFailure::interrupted); return {}; }
    media_state = state; value.received = true;
    return value;
  }
  void DecodeMediaClose(const ipc::Frame& reply) {
    Bytes bytes{reply.bytes};
    if (bytes.U32() != 1 || bytes.U32() != 13) throw std::invalid_argument("Invalid media close ABI");
    const auto failure = bytes.U32();
    if (failure > static_cast<unsigned>(MonitorMediaInspectFailure::interrupted) ||
        (media_state.failure != MonitorMediaInspectFailure::none && failure != static_cast<unsigned>(media_state.failure)))
      throw std::invalid_argument("Unbound media close failure");
    MonitorMediaReadClosed closed;
    closed.failure = static_cast<MonitorMediaInspectFailure>(failure);
    closed.valid = bytes.Bool();
    for (auto* file : {&closed.audio, &closed.video}) {
      file->released = bytes.Bool(); file->valid = bytes.Bool(); file->bytes = bytes.U64();
      if (file->bytes > budget || (file->valid && (!file->released || file->bytes != expected_bytes)))
        throw std::invalid_argument("Unbound original media close");
    }
    closed.released = closed.audio.released && closed.video.released;
    if (bytes.at != reply.bytes.size() || (closed.valid ?
        (failure || !closed.released || !closed.audio.valid || !closed.video.valid) : !failure))
      throw std::invalid_argument("Invalid paired media close");
    result.media_read = closed; result.received = true;
  }
  bool Spawn(const MonitorCodecProgram& program, const MonitorMediaOutput& output) {
    if (!MonitorCodecProcess::Available()) return Fail(MonitorCodecProcessFailure::unavailable);
    auto pin = Pin(program, executable_identity, cancelled);
    if (pin.get() < 0) return Fail(
        cancelled ? MonitorCodecProcessFailure::interrupted : MonitorCodecProcessFailure::executable);
    int endpoints[2];
    if (::socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, endpoints)) {
      return Fail(MonitorCodecProcessFailure::spawn);
    }
    ipc::Descriptor parent(endpoints[0]), child_endpoint(endpoints[1]);
    ipc::Descriptor outgoing(::fcntl(child_endpoint.get(), F_DUPFD_CLOEXEC, 5));
    if (outgoing.get() < 0) return Fail(MonitorCodecProcessFailure::spawn);
    {
      std::lock_guard<std::mutex> held(state_mutex);
      executable = std::move(pin);
      control = std::move(parent);
      if (cancelled) return Fail(MonitorCodecProcessFailure::interrupted);
    }
    posix_spawn_file_actions_t actions;
    if (::posix_spawn_file_actions_init(&actions)) return Fail(MonitorCodecProcessFailure::spawn);
    int error = 0;
    for (int fd = 0; fd < 3; ++fd) {
      error |= ::posix_spawn_file_actions_addopen(&actions, fd, "/dev/null", O_RDWR, 0);
    }
    error |= ::posix_spawn_file_actions_adddup2(&actions, outgoing.get(), 3);
    error |= ::posix_spawn_file_actions_adddup2(&actions, executable.get(), 4);
    error |= CloseFromApi()(&actions, 5);
    char mode[] = "--nonet-codec-v1";
    char* arguments[] = {const_cast<char*>(program.path.c_str()), mode, nullptr};
    char* environment[] = {nullptr};
    if (!error) error = ::posix_spawn(&child, "/proc/self/fd/4", &actions, nullptr, arguments, environment);
    ::posix_spawn_file_actions_destroy(&actions);
    if (error) return Fail(MonitorCodecProcessFailure::spawn);
    spawned = true;
    // Parent must close its own child endpoint before any EOF can be observed.
    child_endpoint = ipc::Descriptor();
    outgoing = ipc::Descriptor();
    ipc::Frame hello;
    if (!ipc::Read(control.get(), 1, hello) || hello.kind != ipc::Kind::hello) {
      return Fail(cancelled ? MonitorCodecProcessFailure::interrupted : MonitorCodecProcessFailure::protocol);
    }
    Bytes bytes{hello.bytes};
    const auto pid = bytes.U32();
    struct stat after{};
    if (pid != static_cast<std::uint32_t>(child) || bytes.at != hello.bytes.size() ||
        !OriginalChild(hello.descriptor.get(), child) ||
        ::fstat(executable.get(), &after) || !SameExecutable(executable_identity, after)) {
      return Fail(MonitorCodecProcessFailure::protocol);
    }
    {
      std::lock_guard<std::mutex> held(state_mutex);
      identity = std::move(hello.descriptor);
      if (cancelled) {
        SignalPidFd(identity.get(), SIGKILL);
        return Fail(MonitorCodecProcessFailure::interrupted);
      }
    }
    // Conservatively mark before sendmsg: even a failed/partial write may
    // already have transferred the account's open-file-description lock.
    passed_authority = true;
    if (!ipc::Write(control.get(), 2, ipc::Kind::ownership, {}, output.borrowed_ownership)) {
      return Fail(cancelled ? MonitorCodecProcessFailure::interrupted : MonitorCodecProcessFailure::protocol);
    }
    return true;
  }
  void Decode(const ipc::Frame& reply) {
    if (reply.kind != ipc::Kind::data) throw std::invalid_argument("Invalid final codec reply");
    if (reading_media) { DecodeMediaClose(reply); return; }
    if (reading_audio) { DecodeAudioClose(reply); return; }
    if (inspecting) { DecodeInspection(reply); return; }
    Bytes bytes{reply.bytes};
    const auto failure = bytes.U32();
    if (failure > static_cast<unsigned>(MonitorMediaWriteFailure::duration)) {
      throw std::invalid_argument("Invalid codec failure");
    }
    MonitorMediaWritten written;
    written.failure = static_cast<MonitorMediaWriteFailure>(failure);
    written.file.released = bytes.Bool();
    written.file.valid = bytes.Bool();
    const auto stops = bytes.U32();
    if (stops > 7) throw std::invalid_argument("Invalid codec stop flags");
    written.byte_limit_reached = stops & 1;
    written.duration_limit_reached = stops & 2;
    written.queue_limit_reached = stops & 4;
    written.input_frames = bytes.I64();
    written.audio_frames = bytes.I64();
    written.video_frames = bytes.I64();
    written.file.bytes = bytes.U64();
    written.end_ns = bytes.I64();
    if (bytes.at != reply.bytes.size() || written.file.bytes > budget ||
        (written.file.valid && (!written.file.released || failure ||
          !written.file.bytes || written.audio_frames <= 0 || written.end_ns <= 0 ||
          (container == MonitorRecordingContainer::audio_video_matroska && written.video_frames <= 0)))) {
      throw std::invalid_argument("Unbound codec result");
    }
    result.written = written;
    result.received = true;
  }
  void DecodeAudioClose(const ipc::Frame& reply) {
    Bytes bytes{reply.bytes};
    if (bytes.U32() != 1 || bytes.U32() != 8) throw std::invalid_argument("Invalid audio close reply ABI");
    const auto failure = bytes.U32();
    if (failure > static_cast<unsigned>(MonitorMediaInspectFailure::interrupted)) {
      throw std::invalid_argument("Invalid audio close failure");
    }
    MonitorCodecFinished::AudioRead value;
    value.failure = static_cast<MonitorMediaInspectFailure>(failure);
    value.file.released = bytes.Bool(); value.file.valid = bytes.Bool(); value.file.bytes = bytes.U64();
    if (bytes.at != reply.bytes.size() || value.file.bytes > budget ||
        (audio_state.failure != MonitorMediaInspectFailure::none && value.failure != audio_state.failure) ||
        (value.file.valid ? (!value.file.released || failure || value.file.bytes != expected_bytes) : !failure)) {
      throw std::invalid_argument("Unbound audio read closure");
    }
    result.audio_read = value; result.received = true;
  }
  void DecodeInspection(const ipc::Frame& reply) {
    Bytes bytes{reply.bytes};
    if (bytes.U32() != 1 || bytes.U32() != (recovering ? 14U : 4U))
      throw std::invalid_argument("Invalid inspection reply ABI");
    const auto failure = bytes.U32();
    if (failure > static_cast<unsigned>(MonitorMediaInspectFailure::interrupted)) {
      throw std::invalid_argument("Invalid inspection failure");
    }
    MonitorMediaInspected value;
    value.failure = static_cast<MonitorMediaInspectFailure>(failure);
    value.file.released = bytes.Bool(); value.file.valid = bytes.Bool(); value.valid = bytes.Bool();
    value.file.bytes = bytes.U64(); value.audio_frames = bytes.U64(); value.video_frames = bytes.U64();
    value.duration_us = bytes.I64();
    value.first_audio_us = bytes.I64(); value.second_audio_us = bytes.I64(); value.last_audio_us = bytes.I64();
    value.first_video_us = bytes.I64(); value.second_video_us = bytes.I64(); value.last_video_us = bytes.I64();
    value.sample_rate = bytes.U32(); value.channels = bytes.U32(); value.sha256 = bytes.Text(64);
    if (recovering) {
      value.recovered_bytes = bytes.U64();
      value.recovered_sha256 = bytes.Text(64);
    }
    const bool recovered = recovering && value.recovered_bytes &&
        value.recovered_bytes < expected_bytes && value.recovered_sha256.size() == 64 &&
        value.recovered_sha256.find_first_not_of("0123456789abcdef") == std::string::npos;
    const bool no_recovery = !value.recovered_bytes && value.recovered_sha256.empty();
    constexpr auto maximum_us = MonitorMediaWriter::max_duration_ns / 1000;
    const bool video = container == MonitorRecordingContainer::audio_video_matroska;
    const unsigned rate = container == MonitorRecordingContainer::voice_memo_m4a ? 44100 : 16000;
    const bool audio_progress = value.first_audio_us < value.second_audio_us &&
        value.second_audio_us <= value.last_audio_us && value.last_audio_us < value.duration_us;
    const bool video_progress = value.video_frames > 1 && value.video_frames <= static_cast<std::uint64_t>(maximum_us) &&
        value.first_video_us < value.second_video_us && value.second_video_us <= value.last_video_us &&
        value.last_video_us < value.duration_us;
    const bool no_video = !value.video_frames && !value.first_video_us && !value.second_video_us && !value.last_video_us;
    const bool empty = !value.audio_frames && no_video && !value.duration_us && !value.first_audio_us &&
        !value.second_audio_us && !value.last_audio_us && !value.sample_rate && !value.channels &&
        value.sha256.empty() && no_recovery;
    if (bytes.at != reply.bytes.size() || value.file.bytes > budget ||
        (value.valid ? (failure || !value.file.released || !value.file.valid || value.file.bytes != expected_bytes ||
          value.sha256 != expected_hash || value.sample_rate != rate || value.channels != 1 ||
          !(recovering ? recovered : no_recovery) ||
          value.audio_frames == 0 || value.audio_frames > static_cast<std::uint64_t>(maximum_us / 1000000 * rate) ||
          value.duration_us <= 0 || value.duration_us > maximum_us || !audio_progress ||
          (video ? !video_progress : !no_video)) : (!failure || !empty))) {
      throw std::invalid_argument("Unbound inspection result");
    }
    result.inspected = std::move(value);
    result.received = true;
  }
  bool Begin(const MonitorCodecProgram& program, const MonitorMediaOutput& output,
             const MonitorMediaInput* input = nullptr, bool audio = false, bool media = false,
             bool recover = false) {
    if (attempted || ended) return false;
    attempted = true;
    if (cancelled) return Fail(MonitorCodecProcessFailure::interrupted);
    const bool memo = output.container == MonitorRecordingContainer::voice_memo_m4a;
    if ((recover && (!memo || !input || audio || media)) || (memo && media) ||
        output.borrowed_ownership < 0 || !output.byte_budget ||
        output.byte_budget > MonitorRecordingFile::max_bytes ||
        (output.container != MonitorRecordingContainer::audio_m4a &&
         output.container != MonitorRecordingContainer::audio_video_matroska &&
         !memo)) {
      return Fail(MonitorCodecProcessFailure::protocol);
    }
    budget = output.byte_budget; container = output.container;
    reading_audio = audio; reading_media = media;
    inspecting = input != nullptr && !audio && !media;
    recovering = recover;
    if (media && container != MonitorRecordingContainer::audio_video_matroska)
      return Fail(MonitorCodecProcessFailure::protocol);
    if (input) {
      if (!input->bytes || input->bytes > budget || input->sha256.size() != 64 ||
          input->sha256.find_first_not_of("0123456789abcdef") != std::string::npos) {
        return Fail(MonitorCodecProcessFailure::protocol);
      }
      expected_bytes = input->bytes; expected_hash = input->sha256;
    }
    std::vector<std::uint8_t> body;
    Append32(body, recover ? 14 : media ? 9 : audio ? 5 : input ? 4 : 1);
    Text(body, output.support, PATH_MAX); Text(body, output.account_hash, 64);
    Text(body, output.id, 24); Text(body, output.binding, 64); Text(body, output.requested_path, PATH_MAX);
    Append32(body, static_cast<std::uint32_t>(output.container));
    Append64(body, output.byte_budget);
    if (input) { Append64(body, input->bytes); Text(body, input->sha256, 64); }
    const bool admitted = Spawn(program, output) &&
        (media ? MediaRoundtrip(body, 9).received : audio ? AudioRoundtrip(body, 5).received : Roundtrip(body));
    if (input) accepting = false;
    return admitted;
  }
  MonitorCodecFinished Finish() noexcept {
    if (ended) return result;
    accepting = false;
    if (cancelled) Fail(MonitorCodecProcessFailure::interrupted);
    if (spawned && result.failure == MonitorCodecProcessFailure::none) {
      try {
        ipc::Frame reply;
        if (!sequence || !ipc::Write(control.get(), sequence, ipc::Kind::finish) ||
            !ipc::Read(control.get(), sequence, reply)) {
          Fail(cancelled ? MonitorCodecProcessFailure::interrupted : MonitorCodecProcessFailure::protocol);
        } else {
          Decode(reply);
        }
      } catch (...) { Fail(MonitorCodecProcessFailure::protocol); }
    }
    if (result.failure != MonitorCodecProcessFailure::none) Interrupt();
    Drain();
    return result;
  }
};

bool MonitorCodecProcess::Available() noexcept {
  if (!CloseFromApi()) return false;
  ipc::Descriptor self(OpenPidFd());
  if (self.get() < 0 || SignalPidFd(self.get(), 0) != 0) return false;
  // pidfd_open appeared before waitid(P_PIDFD). A self descriptor cannot name
  // a child: ECHILD proves the option is recognized without reaping anything.
  siginfo_t status{};
  int observed;
  do { observed = ::waitid(static_cast<idtype_t>(3), static_cast<id_t>(self.get()),
                           &status, WEXITED | WNOHANG); }
  while (observed < 0 && errno == EINTR);
  return observed < 0 && errno == ECHILD;
}
MonitorCodecProcess::MonitorCodecProcess() : impl_(std::make_unique<Impl>()) {}
MonitorCodecProcess::~MonitorCodecProcess() {
  impl_->Interrupt();
  if (!Finish().released) {
    // An uncertain owner cannot be destroyed into an apparently free slot.
    // Normal graph retirement retains this object and retries Finish instead.
    impl_.release();
  }
}
bool MonitorCodecProcess::Start(const MonitorCodecProgram& program,
                               const MonitorMediaOutput& output) noexcept {
  std::lock_guard<std::mutex> held(impl_->worker_mutex);
  try {
    return impl_->Begin(program, output);
  } catch (...) { return impl_->Fail(MonitorCodecProcessFailure::protocol); }
}
bool MonitorCodecProcess::Inspect(const MonitorCodecProgram& program, const MonitorMediaInput& input) noexcept {
  std::lock_guard<std::mutex> held(impl_->worker_mutex);
  try { return impl_->Begin(program, input.file, &input); }
  catch (...) { return impl_->Fail(MonitorCodecProcessFailure::protocol); }
}
bool MonitorCodecProcess::InspectMemoPrefix(const MonitorCodecProgram& program,
                                            const MonitorMediaInput& input) noexcept {
  std::lock_guard<std::mutex> held(impl_->worker_mutex);
  try { return impl_->Begin(program, input.file, &input, false, false, true); }
  catch (...) { return impl_->Fail(MonitorCodecProcessFailure::protocol); }
}
MonitorCodecAudioRead MonitorCodecProcess::OpenAudio(const MonitorCodecProgram& program,
                                                    const MonitorMediaInput& input) noexcept {
  std::lock_guard<std::mutex> held(impl_->worker_mutex);
  if (impl_->attempted || impl_->ended) return {};
  try {
    if (!impl_->Begin(program, input.file, &input, true)) return {};
    return {true, impl_->audio_state, std::nullopt};
  } catch (...) { impl_->Fail(MonitorCodecProcessFailure::protocol); return {}; }
}
MonitorCodecAudioRead MonitorCodecProcess::PullAudio() noexcept {
  std::lock_guard<std::mutex> held(impl_->worker_mutex);
  if (!impl_->reading_audio || !impl_->audio_state.ready || impl_->ended ||
      impl_->result.failure != MonitorCodecProcessFailure::none) return {};
  try {
    std::vector<std::uint8_t> body; Append32(body, 6);
    return impl_->AudioRoundtrip(body, 6);
  } catch (...) { impl_->Fail(MonitorCodecProcessFailure::protocol); return {}; }
}
MonitorCodecAudioRead MonitorCodecProcess::SeekAudio(std::int64_t position_us) noexcept {
  std::lock_guard<std::mutex> held(impl_->worker_mutex);
  if (!impl_->reading_audio || !impl_->audio_state.ready || impl_->ended ||
      impl_->result.failure != MonitorCodecProcessFailure::none) return {};
  try {
    if (position_us < 0 || position_us > impl_->audio_state.duration_us ||
        impl_->audio_state.revision == std::numeric_limits<std::uint64_t>::max()) {
      impl_->Fail(MonitorCodecProcessFailure::protocol); return {};
    }
    std::vector<std::uint8_t> body; Append32(body, 7); Append64(body, position_us);
    return impl_->AudioRoundtrip(body, 7, position_us);
  } catch (...) { impl_->Fail(MonitorCodecProcessFailure::protocol); return {}; }
}
MonitorCodecMediaRead MonitorCodecProcess::OpenMedia(const MonitorCodecProgram& program,
                                                    const MonitorMediaInput& input) noexcept {
  std::lock_guard<std::mutex> held(impl_->worker_mutex);
  if (impl_->attempted || impl_->ended) return {};
  try {
    if (!impl_->Begin(program, input.file, &input, false, true)) return {};
    return {true, impl_->media_state, std::nullopt, std::nullopt};
  } catch (...) { impl_->Fail(MonitorCodecProcessFailure::protocol); return {}; }
}
MonitorCodecMediaRead MonitorCodecProcess::PullMediaAudio() noexcept {
  std::lock_guard<std::mutex> held(impl_->worker_mutex);
  if (!impl_->reading_media || !impl_->media_state.ready || impl_->ended ||
      impl_->result.failure != MonitorCodecProcessFailure::none) return {};
  try {
    std::vector<std::uint8_t> body; Append32(body, 10);
    return impl_->MediaRoundtrip(body, 10);
  } catch (...) { impl_->Fail(MonitorCodecProcessFailure::protocol); return {}; }
}
MonitorCodecMediaRead MonitorCodecProcess::PullMediaVideo() noexcept {
  std::lock_guard<std::mutex> held(impl_->worker_mutex);
  if (!impl_->reading_media || !impl_->media_state.ready || impl_->ended ||
      impl_->result.failure != MonitorCodecProcessFailure::none) return {};
  try {
    std::vector<std::uint8_t> body; Append32(body, 11);
    return impl_->MediaRoundtrip(body, 11);
  } catch (...) { impl_->Fail(MonitorCodecProcessFailure::protocol); return {}; }
}
MonitorCodecMediaRead MonitorCodecProcess::SeekMedia(std::int64_t position_us) noexcept {
  std::lock_guard<std::mutex> held(impl_->worker_mutex);
  if (!impl_->reading_media || !impl_->media_state.ready || impl_->ended ||
      impl_->result.failure != MonitorCodecProcessFailure::none) return {};
  try {
    if (position_us < 0 || position_us > impl_->media_state.duration_us ||
        impl_->media_state.revision == std::numeric_limits<std::uint64_t>::max()) {
      impl_->Fail(MonitorCodecProcessFailure::protocol); return {};
    }
    std::vector<std::uint8_t> body; Append32(body, 12); Append64(body, position_us);
    return impl_->MediaRoundtrip(body, 12, position_us);
  } catch (...) { impl_->Fail(MonitorCodecProcessFailure::protocol); return {}; }
}
bool MonitorCodecProcess::Audio(const LocalPcmBlock& block, std::int64_t first) noexcept {
  std::lock_guard<std::mutex> held(impl_->worker_mutex);
  if (!impl_->accepting || impl_->ended) return false;
  try {
    if (first < 0 || block.rate < 8000 || block.rate > 48000 ||
        (block.channels != 1 && block.channels != 2) || !block.frames ||
        block.frames > block.rate || block.samples.size() != block.frames * block.channels) {
      return impl_->Fail(MonitorCodecProcessFailure::protocol);
    }
    std::vector<std::uint8_t> body;
    Append32(body, 2); Append64(body, static_cast<std::uint64_t>(first));
    Append32(body, block.rate); Append32(body, block.channels);
    Append32(body, static_cast<std::uint32_t>(block.frames));
    for (const auto sample : block.samples) {
      std::uint16_t bits;
      std::memcpy(&bits, &sample, sizeof(bits));
      body.push_back(bits >> 8); body.push_back(bits & 255);
    }
    return impl_->Roundtrip(body);
  } catch (...) { return impl_->Fail(MonitorCodecProcessFailure::protocol); }
}
bool MonitorCodecProcess::Video(const LocalVideoBlock& block) noexcept {
  std::lock_guard<std::mutex> held(impl_->worker_mutex);
  if (!impl_->accepting || impl_->ended) return false;
  try {
    if (!block.valid()) return impl_->Fail(MonitorCodecProcessFailure::protocol);
    std::vector<std::uint8_t> body;
    Append32(body, 3); Append32(body, block.width); Append32(body, block.height);
    Append32(body, block.rotation); Append64(body, static_cast<std::uint64_t>(block.local_ns));
    body.insert(body.end(), block.bytes.begin(), block.bytes.end());
    return impl_->Roundtrip(body);
  } catch (...) { return impl_->Fail(MonitorCodecProcessFailure::protocol); }
}
void MonitorCodecProcess::Interrupt() noexcept { impl_->Interrupt(); }
MonitorCodecFinished MonitorCodecProcess::Finish() noexcept {
  std::lock_guard<std::mutex> held(impl_->worker_mutex);
  return impl_->Finish();
}

}  // namespace nonet
