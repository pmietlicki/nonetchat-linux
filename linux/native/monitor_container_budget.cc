#include "monitor_container_budget.h"

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
}

#include <algorithm>
#include <limits>

namespace nonet {
namespace {
struct Counter {
  std::int64_t position = 0, length = 0;
  static int Write(void* context, const std::uint8_t*, int count) {
    auto& self = *static_cast<Counter*>(context);
    if (count <= 0 || self.position > INT64_MAX - count) return AVERROR(EINVAL);
    self.position += count;
    self.length = std::max(self.length, self.position);
    return count;
  }
  static std::int64_t Seek(void* context, std::int64_t offset, int whence) {
    auto& self = *static_cast<Counter*>(context);
    whence &= ~AVSEEK_FORCE;
    if (whence == AVSEEK_SIZE) return self.length;
    const auto base = whence == SEEK_SET ? 0 : whence == SEEK_CUR ? self.position
        : whence == SEEK_END ? self.length : -1;
    if (base < 0 || offset < -base || (offset > 0 && base > INT64_MAX - offset)) return AVERROR(EINVAL);
    const auto end = base + offset;
    if (end > self.length) return AVERROR(EINVAL);
    return self.position = end;
  }
};
struct CountingMux {
  AVFormatContext* format = nullptr;
  AVIOContext* io = nullptr;
  ~CountingMux() {
    avformat_free_context(format);
    if (io) { av_freep(&io->buffer); avio_context_free(&io); }
  }
};
bool Add(std::uint64_t& sum, std::uint64_t count, std::uint64_t bytes = 1) {
  if (bytes && count > (UINT64_MAX - sum) / bytes) return false;
  sum += count * bytes;
  return true;
}
}  // namespace

int WriteMonitorContainerHeader(AVFormatContext& format, bool voice_memo) noexcept {
  if (!voice_memo) return avformat_write_header(&format, nullptr);
  AVDictionary* options = nullptr;
  auto result = av_dict_set(&options, "movflags",
      "delay_moov+frag_custom+default_base_moof+skip_sidx+skip_trailer", 0);
  if (result >= 0) result = avformat_write_header(&format, &options);
  if (result >= 0 && av_dict_count(options)) result = AVERROR(EINVAL);
  av_dict_free(&options);
  return result;
}

int FlushMonitorVoiceMemoFragment(AVFormatContext& format, bool& first_fragment) noexcept {
  auto result = av_write_frame(&format, nullptr);
  // FFmpeg movenc.c uses the first flush of delay_moov for the header.
  if (result >= 0 && first_fragment) result = av_write_frame(&format, nullptr);
  if (result >= 0) first_fragment = false;
  return result;
}

bool MonitorContainerBudget::Prepare(const AVFormatContext& profile, bool voice_memo) noexcept {
  fixed_bytes_ = 0;
  if (profile.nb_streams != 1 && profile.nb_streams != 2) return false;
  video_ = profile.nb_streams == 2;
  if (video_ && voice_memo) return false;
  voice_memo_ = voice_memo;
  audio_rate_ = voice_memo ? 44100 : 16000;
  const auto* audio = profile.streams[0]->codecpar;
  if (audio->codec_id != AV_CODEC_ID_AAC || audio->profile != AV_PROFILE_AAC_LOW ||
      audio->sample_rate != static_cast<int>(audio_rate_) ||
      audio->ch_layout.nb_channels != 1 || audio->initial_padding != 1024 ||
      (video_ && (profile.streams[1]->codecpar->codec_id != AV_CODEC_ID_VP8 ||
       profile.streams[1]->codecpar->width != 640 || profile.streams[1]->codecpar->height != 480))) return false;
  Counter counter;
  CountingMux probe;
  auto* buffer = static_cast<std::uint8_t*>(av_malloc(4096));
  if (!buffer) return false;
  probe.io = avio_alloc_context(buffer, 4096, 1, &counter, nullptr, Counter::Write, Counter::Seek);
  if (!probe.io) { av_free(buffer); return false; }
  if (avformat_alloc_output_context2(&probe.format, nullptr, video_ ? "matroska" : "ipod", nullptr) < 0 ||
      !probe.format) return false;
  probe.io->seekable = voice_memo ? 0 : AVIO_SEEKABLE_NORMAL;
  probe.format->pb = probe.io;
  probe.format->flags |= AVFMT_FLAG_CUSTOM_IO;
  probe.format->io_open = [](AVFormatContext*, AVIOContext**, const char*, int, AVDictionary**) {
    return AVERROR(EACCES);
  };
  for (unsigned i = 0; i < profile.nb_streams; ++i) {
    auto* stream = avformat_new_stream(probe.format, nullptr);
    if (!stream || avcodec_parameters_copy(stream->codecpar, profile.streams[i]->codecpar) < 0) return false;
    stream->time_base = profile.streams[i]->time_base;
    stream->avg_frame_rate = profile.streams[i]->avg_frame_rate;
    stream->r_frame_rate = profile.streams[i]->r_frame_rate;
  }
  if (WriteMonitorContainerHeader(*probe.format, voice_memo) < 0) return false;
  // Two AAC entries materialize the priming/edit/roll structures; one VP8
  // keyframe materializes Matroska cues. Opaque one-byte bodies only reach this
  // counter, never storage, decoding, the catalog or any network interface.
  auto* packet = av_packet_alloc();
  if (!packet) return false;
  bool ok = av_new_packet(packet, 1) >= 0;
  if (ok) packet->data[0] = 0;
  for (unsigned i = 0; ok && i < profile.nb_streams + 1; ++i) {
    const auto index = video_ && i == 1 ? 1 : 0;
    packet->stream_index = index;
    packet->flags = AV_PKT_FLAG_KEY;
    packet->pts = packet->dts = !index && !i ? -1024 : 0;
    packet->duration = index ? 33333 : 1024;
    av_packet_rescale_ts(packet, profile.streams[index]->time_base,
                         probe.format->streams[index]->time_base);
    ok = av_write_frame(probe.format, packet) >= 0;
  }
  av_packet_free(&packet);
  bool first_fragment = true;
  if (!ok || (voice_memo && FlushMonitorVoiceMemoFragment(*probe.format, first_fragment) < 0) ||
      av_write_trailer(probe.format) < 0) return false;
  avio_flush(probe.io);
  const auto payload = profile.nb_streams + 1;
  if (probe.io->error < 0 || counter.length <= payload) return false;
  fixed_bytes_ = static_cast<std::uint64_t>(counter.length) - payload;
  return true;
}

std::optional<std::uint64_t> MonitorContainerBudget::UpperBytes(
    std::uint64_t audio_samples, std::uint64_t video_frames,
    std::uint64_t returned_audio, std::uint64_t returned_video,
    std::uint64_t payload_bytes, std::uint64_t video_keys) const noexcept {
  // 18 hours and the 2,000,000,000-byte file cap keep MOV duration/offset
  // fields in their 32-bit variants. Reject arithmetic outside this profile.
  if (!fixed_bytes_ || audio_samples > 18ULL * 60 * 60 * audio_rate_ ||
      (!video_ && (video_frames || returned_video || video_keys)) || video_keys > returned_video) return {};
  const auto audio_packets = audio_samples ? (audio_samples + 1023) / 1024 + 1 : 0;
  if (returned_audio > audio_packets || returned_video > video_frames) return {};
  auto payload = payload_bytes;
  if (!Add(payload, audio_packets - returned_audio, max_audio_packet) ||
      !Add(payload, video_frames - returned_video, max_video_packet)) return {};
  auto total = fixed_bytes_;
  if (!Add(total, payload)) return {};
  if (voice_memo_) {
    // movenc.c: one moof/mfhd/traf/tfhd/tfdt/trun and mdat per fragment.
    // Charge all optional 32-bit sample fields and one fragment per packet.
    // The pinned mono profile never writes sidx, mfra, encryption or side tracks.
    constexpr auto moof = 8, mfhd = 8 + 4 + 4, traf = 8;
    constexpr auto tfhd = 8 + 4 + 4 + 8 + 4 * 4, tfdt = 8 + 4 + 8;
    constexpr auto trun = 8 + 4 + 4 + 4 + 4 + 4 * 4, mdat = 16;
    if (!Add(total, audio_packets, moof + mfhd + traf + tfhd + tfdt + trun + mdat))
      return {};
  } else if (!video_) {
    // movenc.c: stsz <=4*N, stts <=8*N, stsc <=12*C, stco <=4*C.
    // AAC roll grouping is constant. All bodies are contiguous; build_chunks
    // ends a chunk at 1<<20, so a completed chunk has at least this threshold
    // minus the largest packet. Keep the seed entries too (conservative).
    const auto chunks = std::min(audio_packets, payload / ((1 << 20) - max_audio_packet) + 1);
    if (!Add(total, audio_packets, 4 + 8) || !Add(total, chunks, 12 + 4)) return {};
  } else {
    // matroskaenc.c:mkv_write_block / mkv_assemble_cues. EBML IDs <=4,
    // lengths <=8, integers <=8. A worst BlockGroup has Block, Duration,
    // DiscardPadding and Reference; reserve a Cluster+CRC+Timecode for EVERY
    // packet, even though ordinary packets usually share a cluster.
    constexpr auto element = 4 + 8, integer = element + 8;
    constexpr auto block = element + (element + 4) + 3 * integer;
    constexpr auto cluster = element + (element + 4) + integer;
    constexpr auto cue = element + integer + element + 4 * integer;
    auto packets = audio_packets;
    auto keys = video_keys;
    if (!Add(packets, video_frames) || !Add(keys, video_frames - returned_video) ||
        !Add(total, packets, block + cluster) || !Add(total, keys, cue)) return {};
    // Cues' enclosing master/CRC also fits a cluster-shaped reservation.
    if (!Add(total, cluster)) return {};
  }
  return total;
}
}  // namespace nonet
