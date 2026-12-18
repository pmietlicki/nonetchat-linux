#include "monitor_codec_worker.h"
#include "monitor_media_decoder.h"
#include "monitor_recording_ipc.h"
#include "linux/native/monitor_media_writer.h"
#include "linux/native/monitor_media_inspector.h"
#include "linux/native/monitor_audio_decoder.h"

#include <sys/socket.h>
#include <sys/syscall.h>
#include <sys/un.h>
#include <unistd.h>

#include <climits>
#include <optional>
#include <cstring>
#include <limits>
#include <stdexcept>
#include <string>
#include <vector>

namespace nonet {
namespace {
namespace ipc = recording_ipc;
struct Invalid {};
void Require(bool valid) { if (!valid) throw Invalid{}; }
void Append32(std::vector<std::uint8_t>& output, std::uint32_t value) {
  for (int shift = 24; shift >= 0; shift -= 8) output.push_back(value >> shift & 255);
}
void Append64(std::vector<std::uint8_t>& output, std::uint64_t value) {
  Append32(output, value >> 32);
  Append32(output, value & 0xffffffffU);
}
struct Bytes {
  const std::vector<std::uint8_t>& input;
  std::size_t at = 0;
  std::size_t remaining() const { return input.size() - at; }
  std::uint32_t U32() {
    Require(remaining() >= 4);
    std::uint32_t result = 0;
    for (int i = 0; i < 4; ++i) result = result << 8 | input[at++];
    return result;
  }
  std::uint64_t U64() {
    const auto high = U32();
    return std::uint64_t(high) << 32 | U32();
  }
  std::string Text(std::size_t maximum) {
    const auto size = U32();
    Require(size && size <= maximum && size <= remaining());
    std::string result(input.begin() + at, input.begin() + at + size);
    at += size;
    Require(result.find('\0') == std::string::npos);
    return result;
  }
};
MonitorMediaOutput Start(Bytes& input, int ownership, bool writing = true,
                         bool reading_memo = false) {
  MonitorMediaOutput output;
  output.support = input.Text(PATH_MAX);
  output.account_hash = input.Text(64);
  output.id = input.Text(24);
  output.binding = input.Text(64);
  output.requested_path = input.Text(PATH_MAX);
  const auto container = input.U32();
  Require(container <= 1 || ((writing || reading_memo) && container == 2));
  output.container = static_cast<MonitorRecordingContainer>(container);
  output.byte_budget = input.U64();
  Require(!writing || !input.remaining());
  output.borrowed_ownership = ownership;
  return output;
}
bool Audio(MonitorMediaWriter& writer, Bytes& input) {
  const auto first = input.U64();
  Require(first <= INT64_MAX);
  LocalPcmBlock block;
  block.rate = input.U32();
  block.channels = input.U32();
  block.frames = input.U32();
  Require(block.rate >= 8000 && block.rate <= 48000 &&
      (block.channels == 1 || block.channels == 2) &&
      block.frames && block.frames <= block.rate);
  // Range checks precede every multiplication/allocation or native call.
  Require(input.remaining() == block.frames * block.channels * 2);
  block.samples.resize(block.frames * block.channels);
  for (auto& sample : block.samples) {
    const auto bits = std::uint16_t(input.input[input.at]) << 8 | input.input[input.at + 1];
    const auto value = static_cast<std::uint16_t>(bits);
    std::memcpy(&sample, &value, sizeof(sample));
    input.at += 2;
  }
  return writer.Audio(block, static_cast<std::int64_t>(first));
}
bool Video(MonitorMediaWriter& writer, Bytes& input) {
  const auto width = input.U32(), height = input.U32(), rotation = input.U32();
  const auto first = input.U64();
  Require(width <= INT_MAX && height <= INT_MAX && rotation <= INT_MAX && first <= INT64_MAX);
  const auto layout = LocalI420Layout::Create(static_cast<int>(width), static_cast<int>(height));
  Require(layout && input.remaining() == layout->bytes() &&
      LocalVideoRotationValid(static_cast<int>(rotation)));
  LocalVideoBlock frame{static_cast<int>(width), static_cast<int>(height),
      static_cast<int>(rotation), static_cast<std::int64_t>(first), layout->y_bytes,
      layout->chroma_bytes, {input.input.begin() + input.at, input.input.end()}};
  input.at = input.input.size();
  return writer.Video(frame);
}
std::vector<std::uint8_t> Result(const MonitorMediaWritten& value) {
  std::vector<std::uint8_t> output;
  Append32(output, static_cast<std::uint32_t>(value.failure));
  Append32(output, value.file.released ? 1 : 0);
  Append32(output, value.file.valid ? 1 : 0);
  Append32(output, (value.byte_limit_reached ? 1 : 0) |
      (value.duration_limit_reached ? 2 : 0) | (value.queue_limit_reached ? 4 : 0));
  for (const auto count : {static_cast<std::uint64_t>(value.input_frames),
      static_cast<std::uint64_t>(value.audio_frames), static_cast<std::uint64_t>(value.video_frames),
      value.file.bytes, static_cast<std::uint64_t>(value.end_ns)}) Append64(output, count);
  return output;
}
std::vector<std::uint8_t> Result(const MonitorMediaInspected& value, bool recovery) {
  std::vector<std::uint8_t> output;
  Append32(output, 1); Append32(output, recovery ? 14 : 4);
  Append32(output, static_cast<std::uint32_t>(value.failure));
  Append32(output, value.file.released ? 1 : 0); Append32(output, value.file.valid ? 1 : 0);
  Append32(output, value.valid ? 1 : 0);
  for (auto count : {value.file.bytes, value.audio_frames, value.video_frames,
      static_cast<std::uint64_t>(value.duration_us), static_cast<std::uint64_t>(value.first_audio_us),
      static_cast<std::uint64_t>(value.second_audio_us), static_cast<std::uint64_t>(value.last_audio_us),
      static_cast<std::uint64_t>(value.first_video_us), static_cast<std::uint64_t>(value.second_video_us),
      static_cast<std::uint64_t>(value.last_video_us)}) Append64(output, count);
  Append32(output, value.sample_rate); Append32(output, value.channels);
  Append32(output, static_cast<std::uint32_t>(value.sha256.size()));
  output.insert(output.end(), value.sha256.begin(), value.sha256.end());
  if (recovery) {
    Append64(output, value.recovered_bytes);
    Append32(output, static_cast<std::uint32_t>(value.recovered_sha256.size()));
    output.insert(output.end(), value.recovered_sha256.begin(), value.recovered_sha256.end());
  }
  return output;
}
std::vector<std::uint8_t> AudioResult(std::uint32_t operation, const MonitorAudioDecodeState& state,
                                    std::uint32_t rate, const std::optional<MonitorDecodedAudio>& block) {
  std::vector<std::uint8_t> output;
  Append32(output, 1); Append32(output, operation);
  Append32(output, static_cast<std::uint32_t>(state.failure));
  Append32(output, state.ready ? 1 : 0); Append32(output, state.eof ? 1 : 0);
  Append64(output, state.duration_us); Append64(output, state.revision);
  Append32(output, block ? 1 : 0);
  if (block) {
    Require(operation == 6 && block->pcm.rate == rate && block->pcm.channels == 1 &&
        block->pcm.frames > 0 && block->pcm.frames <= 1024 &&
        block->pcm.samples.size() == block->pcm.frames && block->revision == state.revision &&
        block->first_sample >= 0 && state.ready && !state.eof && state.failure == MonitorMediaInspectFailure::none);
    Append64(output, block->first_sample); Append32(output, block->pcm.frames);
    for (auto sample : block->pcm.samples) {
      std::uint16_t bits; std::memcpy(&bits, &sample, sizeof(bits));
      output.push_back(bits >> 8); output.push_back(bits & 255);
    }
  }
  return output;
}
std::vector<std::uint8_t> CloseAudio(MonitorAudioDecoder& decoder) {
  const auto file = decoder.Close();
  std::vector<std::uint8_t> output;
  Append32(output, 1); Append32(output, 8);
  Append32(output, static_cast<std::uint32_t>(decoder.State().failure));
  Append32(output, file.released ? 1 : 0); Append32(output, file.valid ? 1 : 0);
  Append64(output, file.bytes);
  return output;
}
std::vector<std::uint8_t> MediaResult(std::uint32_t operation, const MonitorMediaDecodeState& state,
    const std::optional<MonitorDecodedAudio>& audio = {}, const std::optional<MonitorDecodedVideo>& video = {}) {
  std::vector<std::uint8_t> output;
  for (auto word : {1U, operation, static_cast<std::uint32_t>(state.failure),
      state.ready ? 1U : 0U, state.audio_eof ? 1U : 0U, state.video_eof ? 1U : 0U}) Append32(output, word);
  for (auto word : {static_cast<std::uint64_t>(state.duration_us), static_cast<std::uint64_t>(state.audio_end_us),
      static_cast<std::uint64_t>(state.audio_origin_sample), static_cast<std::uint64_t>(state.first_video_us),
      static_cast<std::uint64_t>(state.last_video_us), state.revision}) Append64(output, word);
  Append32(output, audio ? 1 : 0);
  if (audio) {
    Require(operation == 10 && state.ready && !state.audio_eof && audio->revision == state.revision &&
        audio->pcm.rate == 16000 && audio->pcm.channels == 1 && audio->pcm.frames > 0 &&
        audio->pcm.frames <= 1024 && audio->pcm.samples.size() == audio->pcm.frames);
    Append64(output, audio->first_sample); Append32(output, audio->pcm.frames);
    for (const auto sample : audio->pcm.samples) {
      std::uint16_t bits; std::memcpy(&bits, &sample, sizeof(bits));
      output.push_back(bits >> 8); output.push_back(bits & 255);
    }
  }
  Append32(output, video ? 1 : 0);
  if (video) {
    Require(operation == 11 && state.ready && !state.video_eof && video->revision == state.revision &&
        video->rgba.size() == MonitorDecodedVideo::rgba_bytes);
    Append64(output, video->presentation_us); Append64(output, video->duration_us);
    output.insert(output.end(), video->rgba.begin(), video->rgba.end());
  }
  return output;
}
std::vector<std::uint8_t> CloseMedia(MonitorMediaDecoder& decoder) {
  const auto closed = decoder.Close();
  std::vector<std::uint8_t> output;
  Append32(output, 1); Append32(output, 13);
  Append32(output, static_cast<std::uint32_t>(decoder.State().failure));
  Append32(output, closed.valid ? 1 : 0);
  for (const auto& file : {closed.audio, closed.video}) {
    Append32(output, file.released ? 1 : 0); Append32(output, file.valid ? 1 : 0); Append64(output, file.bytes);
  }
  return output;
}
bool LocalStream(int socket) {
  int type = 0;
  socklen_t type_length = sizeof(type);
  sockaddr_un address{};
  socklen_t address_length = sizeof(address);
  return ::getsockopt(socket, SOL_SOCKET, SO_TYPE, &type, &type_length) == 0 &&
      type == SOCK_STREAM && ::getsockname(socket, reinterpret_cast<sockaddr*>(&address),
                                         &address_length) == 0 && address.sun_family == AF_UNIX;
}
}  // namespace

int RunMonitorCodecWorker(int control) noexcept {
  try {
    if (!LocalStream(control)) return 10;
    // Open our own PIDFD before passing any file capability. Parent-side
    // pidfd_open(pid) would race Dart/GLib's independent child reaper.
    ipc::Descriptor identity(static_cast<int>(::syscall(SYS_pidfd_open, ::getpid(), 0)));
    if (identity.get() < 0) return 11;
    std::vector<std::uint8_t> hello;
    Append32(hello, static_cast<std::uint32_t>(::getpid()));
    if (!ipc::Write(control, 1, ipc::Kind::hello, hello, identity.get())) return 12;
    ipc::Frame ownership;
    if (!ipc::Read(control, 2, ownership) || ownership.kind != ipc::Kind::ownership) return 13;
    MonitorMediaWriter writer;
    std::optional<MonitorMediaInspected> inspected;
    const std::atomic<bool> audio_cancelled{false}; // Parent interruption terminates this exact helper.
    std::unique_ptr<MonitorAudioDecoder> audio;
    std::unique_ptr<MonitorMediaDecoder> media;
    bool attempted = false, accepting = false, recovering = false;
    std::uint32_t audio_rate = 16000;
    for (std::uint32_t sequence = 3; sequence; ++sequence) {
      ipc::Frame request;
      if (!ipc::Read(control, sequence, request)) return 14;
      if (request.kind == ipc::Kind::finish) {
        if (!attempted) return 15;
        const auto result = media ? CloseMedia(*media) : audio ? CloseAudio(*audio) : inspected ? Result(*inspected, recovering) : Result(writer.Finish());
        return ipc::Write(control, sequence, ipc::Kind::data, result) ? 0 : 16;
      }
      if (request.kind != ipc::Kind::data) return 17;
      Bytes bytes{request.bytes};
      const auto operation = bytes.U32();
      if ((operation == 9 && !attempted) || ((operation == 10 || operation == 11 || operation == 12) && media)) {
        if (operation == 9) {
          MonitorMediaInput input;
          input.file = Start(bytes, ownership.descriptor.get(), false);
          Require(input.file.container == MonitorRecordingContainer::audio_video_matroska);
          input.bytes = bytes.U64(); input.sha256 = bytes.Text(64);
          Require(!bytes.remaining());
          attempted = true;
          const auto proof = InspectMonitorMedia(input, audio_cancelled);
          Require(proof.file.released); // An uncertain inspection cannot lend another read.
          media = std::make_unique<MonitorMediaDecoder>(audio_cancelled);
          media->Open(input, proof);
        } else if (operation == 12) {
          const auto target = bytes.U64(); Require(target <= INT64_MAX && !bytes.remaining());
          media->Seek(static_cast<std::int64_t>(target));
        } else { Require(!bytes.remaining()); }
        const auto pcm = operation == 10 ? media->Audio() : std::nullopt;
        const auto pixels = operation == 11 ? media->Video() : std::nullopt;
        if (!ipc::Write(control, sequence, ipc::Kind::data, MediaResult(operation, media->State(), pcm, pixels))) return 20;
        continue;
      }
      if ((operation == 5 && !attempted) || ((operation == 6 || operation == 7) && audio)) {
        if (operation == 5) {
          MonitorMediaInput input;
          input.file = Start(bytes, ownership.descriptor.get(), false, true);
          audio_rate = input.file.container == MonitorRecordingContainer::voice_memo_m4a ? 44100 : 16000;
          input.bytes = bytes.U64(); input.sha256 = bytes.Text(64);
          Require(!bytes.remaining());
          attempted = true;
          audio = std::make_unique<MonitorAudioDecoder>(audio_cancelled);
          audio->Open(input);
        } else if (operation == 7) {
          const auto target = bytes.U64(); Require(target <= INT64_MAX && !bytes.remaining());
          audio->Seek(static_cast<std::int64_t>(target));
        } else { Require(!bytes.remaining()); }
        const auto block = operation == 6 ? audio->Next() : std::nullopt;
        const auto reply = AudioResult(operation, audio->State(), audio_rate, block);
        if (!ipc::Write(control, sequence, ipc::Kind::data, reply)) return 19;
        continue;
      }
      bool admitted = false;
      if (operation == 1 && !attempted) {
        const auto output = Start(bytes, ownership.descriptor.get());
        attempted = true;
        admitted = writer.Start(output);
      } else if ((operation == 4 || operation == 14) && !attempted) {
        MonitorMediaInput input;
        input.file = Start(bytes, ownership.descriptor.get(), false, true);
        recovering = operation == 14;
        Require(!recovering || input.file.container == MonitorRecordingContainer::voice_memo_m4a);
        input.bytes = bytes.U64(); input.sha256 = bytes.Text(64);
        Require(!bytes.remaining());
        attempted = true;
        const std::atomic<bool> cancelled{false};
        inspected = InspectMonitorMedia(input, cancelled, MonitorMediaInspectionCalls(), recovering);
        admitted = true; // Request accepted; content validity is only in Finish.
      } else if (operation == 2 && accepting && !inspected && !audio && !media) {
        admitted = Audio(writer, bytes);
      } else if (operation == 3 && accepting && !inspected && !audio && !media) {
        admitted = Video(writer, bytes);
      } else {
        return 18;
      }
      Require(!bytes.remaining());
      accepting = admitted;
      std::vector<std::uint8_t> reply;
      Append32(reply, admitted ? 1 : 0);
      if (!ipc::Write(control, sequence, ipc::Kind::data, reply)) return 19;
    }
    return 20;
  } catch (...) {
    return 21;
  }
}
}  // namespace nonet
