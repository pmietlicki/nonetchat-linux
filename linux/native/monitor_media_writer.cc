#include "monitor_media_writer.h"
#include "monitor_codec_runtime.h"
#include "monitor_container_budget.h"
#include "monitor_video_normalizer.h"

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavutil/avutil.h>
#include <libavutil/channel_layout.h>
#include <libavutil/intreadwrite.h>
#include <libavutil/opt.h>
#include <libavutil/version.h>
#include <libswresample/swresample.h>
#include <libswresample/version.h>
#include <libswscale/swscale.h>
#include <libswscale/version.h>
#include <vpx/vpx_codec.h>
}

#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <deque>
#include <limits>
#include <mutex>
#include <new>
#include <utility>

namespace nonet {
namespace {
constexpr AVRational nanoseconds{1, 1000000000};
constexpr std::int64_t second = 1000000000;
struct Failed { MonitorMediaWriteFailure reason; };
struct DurationReached {};
struct ByteLimitReached {};
struct QueueLimitReached {};
// FFmpeg 9.0.2 encode.c allocates ten SkipSamples bytes and 8 + 8*error_count
// QualityStats bytes. Our YUV420 libvpxenc.c profile reports at most three errors.
constexpr std::uint64_t skip_sample_bytes = 10, quality_stats_bytes = 8 + 3 * 8;
constexpr auto packet_side_bytes = skip_sample_bytes + quality_stats_bytes;
void Require(bool value, MonitorMediaWriteFailure reason) {
  if (!value) throw Failed{reason};
}
void Check(int value, MonitorMediaWriteFailure reason = MonitorMediaWriteFailure::codec) {
  Require(value >= 0, reason);
}
struct FrameDelete { void operator()(AVFrame* value) const { av_frame_free(&value); } };
struct PacketDelete { void operator()(AVPacket* value) const { av_packet_free(&value); } };
using Frame = std::unique_ptr<AVFrame, FrameDelete>;
using Packet = std::unique_ptr<AVPacket, PacketDelete>;


}  // namespace

struct MonitorMediaWriter::Impl {
  struct Pending { Packet packet; std::int64_t ns; std::size_t bytes; };
  std::mutex mutex;
  std::unique_ptr<MonitorRecordingFile> file;
  std::unique_ptr<MonitorVideoNormalizer> normalizer;
  AVFormatContext* format = nullptr;
  AVIOContext* io = nullptr;
  std::array<AVCodecContext*, 2> codec{};
  std::array<AVStream*, 2> stream{};
  std::array<std::deque<Pending>, 2> pending;
  std::array<bool, 2> eof{};
  std::array<std::int64_t, 2> last_dts{AV_NOPTS_VALUE, AV_NOPTS_VALUE};
  MonitorContainerBudget container_budget;
  std::array<std::uint64_t, 2> returned_packets{};
  std::uint64_t byte_budget = 0, payload_bytes = 0, video_keys = 0;
  Frame audio_frame;
  SwrContext* resampler = nullptr;
  std::array<float, 1024> scratch{};
  std::uint32_t input_rate = 0, input_channels = 0;
  int audio_used = 0, stream_count = 1, audio_rate = 16000;
  int fragment_packets = 0;
  bool voice_memo = false, first_fragment = true;
  int resampler_reflection = 0;
  std::size_t pending_count = 0, pending_bytes = 0;
  std::int64_t position = 0, length = 0, encoded_audio = 0, encoded_video = 0, audio_origin = 0;
  std::int64_t last_video_pts = -1;
  bool attempted = false, started = false, finished = false;
  MonitorMediaWritten result;

  bool Fail(MonitorMediaWriteFailure error) noexcept {
    if (result.failure == MonitorMediaWriteFailure::none) result.failure = error;
    return false;
  }
  template<class Action> bool Attempt(Action action) noexcept {
    try { action(); return true; }
    catch (const DurationReached&) { result.duration_limit_reached = true; return false; }
    catch (const ByteLimitReached&) { result.byte_limit_reached = true; return false; }
    catch (const QueueLimitReached&) { result.queue_limit_reached = true; return false; }
    catch (const Failed& error) { return Fail(error.reason); }
    catch (const std::bad_alloc&) { return Fail(MonitorMediaWriteFailure::allocation); }
    catch (...) { return Fail(MonitorMediaWriteFailure::codec); }
  }
  void Native(int status) {
    if (status == AVERROR(ENOMEM)) throw Failed{MonitorMediaWriteFailure::allocation};
    Check(status, io && io->error < 0 ? MonitorMediaWriteFailure::io : MonitorMediaWriteFailure::codec);
  }
  static int Write(void* object, const std::uint8_t* bytes, int count) noexcept {
    auto& owner = *static_cast<Impl*>(object);
    if (count <= 0 || owner.position < 0 || !owner.file ||
        !owner.file->WriteAt(static_cast<std::uint64_t>(owner.position), bytes,
                            static_cast<std::size_t>(count))) return AVERROR(EIO);
    owner.position += count;
    owner.length = std::max(owner.length, owner.position);
    return count;
  }
  static std::int64_t Seek(void* object, std::int64_t offset, int whence) noexcept {
    auto& owner = *static_cast<Impl*>(object);
    whence &= ~AVSEEK_FORCE;
    if (whence == AVSEEK_SIZE) return owner.length;
    const auto base = whence == SEEK_SET ? 0 : whence == SEEK_CUR ? owner.position
        : whence == SEEK_END ? owner.length : -1;
    if (base < 0 || (offset < 0 && offset < -base) ||
        (offset > 0 && base > std::numeric_limits<std::int64_t>::max() - offset)) return AVERROR(EINVAL);
    const auto target = base + offset;
    if (target < 0 || target > owner.length ||
        (owner.voice_memo && target != owner.length)) return AVERROR(EINVAL);
    return owner.position = target;
  }
  void Open(const MonitorMediaOutput& output, MonitorRecordingFile::Calls calls) {
    Require(MonitorRecordingRuntimeAllowed(), MonitorMediaWriteFailure::library);
    voice_memo = output.container == MonitorRecordingContainer::voice_memo_m4a;
    const bool video = output.container == MonitorRecordingContainer::audio_video_matroska;
    Require(voice_memo || video || output.container == MonitorRecordingContainer::audio_m4a,
        MonitorMediaWriteFailure::input);
    file = std::make_unique<MonitorRecordingFile>(output.support, output.account_hash, output.id,
        output.binding, output.container, false, output.byte_budget, output.borrowed_ownership, std::move(calls));
    Require(file->Prepare(output.requested_path), MonitorMediaWriteFailure::io);
    byte_budget = output.byte_budget;
    stream_count = video ? 2 : 1;
    audio_rate = voice_memo ? 44100 : 16000;
    // The buffer is FFmpeg's avio_read_callback.c example's 4096 bytes.
    auto* buffer = static_cast<std::uint8_t*>(av_malloc(4096));
    Require(buffer != nullptr, MonitorMediaWriteFailure::allocation);
    io = avio_alloc_context(buffer, 4096, 1, this, nullptr, Write, Seek);
    if (!io) { av_free(buffer); throw std::bad_alloc(); }
    io->seekable = voice_memo ? 0 : AVIO_SEEKABLE_NORMAL;
    Native(avformat_alloc_output_context2(&format, nullptr, stream_count == 1 ? "ipod" : "matroska", nullptr));
    Require(format != nullptr, MonitorMediaWriteFailure::allocation);
    format->pb = io;
    format->flags |= AVFMT_FLAG_CUSTOM_IO;
    format->io_open = [](AVFormatContext*, AVIOContext**, const char*, int, AVDictionary**) {
      return AVERROR(EACCES);
    };
    for (int index = 0; index < stream_count; ++index) {
      const auto* selected = avcodec_find_encoder_by_name(index ? "libvpx" : "aac");
      Require(selected != nullptr, MonitorMediaWriteFailure::library);
      auto* context = codec[index] = avcodec_alloc_context3(selected);
      Require(context != nullptr, MonitorMediaWriteFailure::allocation);
      context->thread_count = 1;
      if (!index) {
        context->sample_rate = audio_rate;
        context->sample_fmt = AV_SAMPLE_FMT_FLTP;
        context->bit_rate = voice_memo ? 64000 : 20000;
        context->profile = AV_PROFILE_AAC_LOW;
        context->time_base = AVRational{1, audio_rate};
        av_channel_layout_default(&context->ch_layout, 1);
      } else {
        context->width = NormalizedMonitorVideo::width;
        context->height = NormalizedMonitorVideo::height;
        context->pix_fmt = AV_PIX_FMT_YUV420P;
        context->time_base = AVRational{1, 1000000};
        context->framerate = AVRational{30, 1};
      }
      if (format->oformat->flags & AVFMT_GLOBALHEADER) context->flags |= AV_CODEC_FLAG_GLOBAL_HEADER;
      Native(avcodec_open2(context, selected, nullptr));
      stream[index] = avformat_new_stream(format, nullptr);
      Require(stream[index] != nullptr, MonitorMediaWriteFailure::allocation);
      stream[index]->time_base = context->time_base;
      // Matroska stores ordinary VP8 frame durations in TrackDefaultDuration
      // (matroskaenc.c:2058), not in every block. Preserve the encoder's actual
      // fixed display duration so a closed reader need not invent a tail.
      if (index) stream[index]->avg_frame_rate = context->framerate;
      Native(avcodec_parameters_from_context(stream[index]->codecpar, context));
    }
    Require(codec[0]->frame_size == static_cast<int>(scratch.size()), MonitorMediaWriteFailure::library);
    if (stream_count == 2) {
      normalizer = std::make_unique<MonitorVideoNormalizer>();
      Require(normalizer->failure() == MonitorVideoNormalizationFailure::none,
          normalizer->failure() == MonitorVideoNormalizationFailure::allocation ?
            MonitorMediaWriteFailure::allocation : MonitorMediaWriteFailure::library);
    }
    audio_frame.reset(av_frame_alloc());
    Require(audio_frame != nullptr, MonitorMediaWriteFailure::allocation);
    audio_frame->format = codec[0]->sample_fmt;
    audio_frame->sample_rate = audio_rate;
    audio_frame->nb_samples = codec[0]->frame_size;
    Native(av_channel_layout_copy(&audio_frame->ch_layout, &codec[0]->ch_layout));
    Native(av_frame_get_buffer(audio_frame.get(), 0));
    Require(container_budget.Prepare(*format, voice_memo), MonitorMediaWriteFailure::library);
    Native(WriteMonitorContainerHeader(*format, voice_memo));
    avio_flush(io);
    Check(io->error, MonitorMediaWriteFailure::io);
    started = true;
  }
  std::size_t PacketBytes(int index, const AVPacket& packet) {
    Require(packet.size > 0 && packet.side_data_elems >= 0 &&
        packet.side_data_elems <= static_cast<int>(LocalPcmQueue::max_blocks) &&
        (!packet.side_data_elems || packet.side_data), MonitorMediaWriteFailure::codec);
    auto size = static_cast<std::size_t>(packet.size);
    Require(size <= LocalPcmQueue::max_bytes, MonitorMediaWriteFailure::queue);
    bool skip = false, quality = false;
    for (int i = 0; i < packet.side_data_elems; ++i) {
      const auto& data = packet.side_data[i];
      Require(data.size <= LocalPcmQueue::max_bytes - size, MonitorMediaWriteFailure::queue);
      Require(data.data != nullptr, MonitorMediaWriteFailure::codec);
      if (data.type == AV_PKT_DATA_SKIP_SAMPLES) {
        Require(!index && !skip && data.size == skip_sample_bytes, MonitorMediaWriteFailure::codec);
        skip = true;
      } else if (data.type == AV_PKT_DATA_QUALITY_STATS) {
        Require(!quality && data.size >= 8 && data.size <= quality_stats_bytes &&
            data.data[5] <= 3 && data.size == 8U + 8U * data.data[5],
                MonitorMediaWriteFailure::codec);
        quality = true;
      } else throw Failed{MonitorMediaWriteFailure::codec};
      size += data.size;
    }
    return size;
  }
  void FlushMemo() {
    Native(FlushMonitorVoiceMemoFragment(*format, first_fragment));
    avio_flush(io);
    Check(io->error, MonitorMediaWriteFailure::io);
    fragment_packets = 0;
  }
  void FlushPending() {
    for (;;) {
      int index;
      if (!pending[0].empty() && stream_count == 2 && !pending[1].empty()) {
        index = pending[0].front().ns <= pending[1].front().ns ? 0 : 1;
      } else if (!pending[0].empty() && (stream_count == 1 || eof[1])) index = 0;
      else if (stream_count == 2 && !pending[1].empty() && eof[0]) index = 1;
      else return;
      auto& next = pending[index].front();
      // av_write_frame does not take our reference and adds no interleaving
      // queue. Unlike max_interleave_delta alone, our queue has byte/count caps.
      Native(av_write_frame(format, next.packet.get()));
      // One second is the existing local PCM bound. Cut on an AAC frame
      // boundary before the muxer's private buffer can exceed that interval.
      if (voice_memo && ++fragment_packets == audio_rate / codec[0]->frame_size)
        FlushMemo();
      pending_bytes -= next.bytes;
      --pending_count;
      pending[index].pop_front();
      Check(io->error, MonitorMediaWriteFailure::io);
    }
  }
  void Enqueue(int index, Packet packet) {
    const auto bytes = PacketBytes(index, *packet);
    Require(static_cast<std::uint64_t>(packet->size) <= (index ?
        MonitorContainerBudget::max_video_packet : MonitorContainerBudget::max_audio_packet),
        MonitorMediaWriteFailure::codec);
    Require(returned_packets[index] < (index ? static_cast<std::uint64_t>(result.video_frames) :
        (static_cast<std::uint64_t>(result.audio_frames) + 1023) / 1024 + 1), MonitorMediaWriteFailure::codec);
    Require(packet->dts != AV_NOPTS_VALUE && packet->pts != AV_NOPTS_VALUE &&
        (last_dts[index] == AV_NOPTS_VALUE || packet->dts > last_dts[index]), MonitorMediaWriteFailure::codec);
    const auto ns = av_rescale_q(packet->dts, stream[index]->time_base, nanoseconds);
    Require(ns >= -MonitorMediaWriter::max_duration_ns && ns <= MonitorMediaWriter::max_duration_ns,
            MonitorMediaWriteFailure::duration);
    auto low = ns, high = ns;
    for (int i = 0; i < stream_count; ++i) if (!pending[i].empty()) {
      low = std::min(low, pending[i].front().ns);
      high = std::max(high, pending[i].back().ns);
    }
    Require(pending_count < LocalPcmQueue::max_blocks && bytes <= LocalPcmQueue::max_bytes - pending_bytes &&
        high - low < second, MonitorMediaWriteFailure::queue);
    const auto dts = packet->dts;
    payload_bytes += packet->size;
    ++returned_packets[index];
    if (index && (packet->flags & AV_PKT_FLAG_KEY)) ++video_keys;
    pending[index].push_back(Pending{std::move(packet), ns, bytes});
    last_dts[index] = dts;
    ++pending_count;
    pending_bytes += bytes;
    result.peak_pending_packets = std::max(result.peak_pending_packets, pending_count);
    result.peak_pending_bytes = std::max(result.peak_pending_bytes, pending_bytes);
    FlushPending();
  }
  void Drain(int index, bool sealing = false) {
    for (;;) {
      Packet packet(av_packet_alloc());
      Require(packet != nullptr, MonitorMediaWriteFailure::allocation);
      const auto status = avcodec_receive_packet(codec[index], packet.get());
      if (status == AVERROR(EAGAIN)) {
        Require(!sealing, MonitorMediaWriteFailure::codec);
        return;
      }
      if (status == AVERROR_EOF) {
        Require(sealing, MonitorMediaWriteFailure::codec);
        eof[index] = true;
        FlushPending();
        return;
      }
      Native(status);
      if (index == 1) ++encoded_video;
      if (index == 0 && stream_count == 2 && packet->duration > 0 && packet->duration < codec[0]->frame_size) {
        // Preserve priming and actual partial AAC tails. Matroska translates
        // AV_PKT_DATA_SKIP_SAMPLES to DiscardPadding; do this before rescaling.
        std::size_t size = 0;
        auto* padding = av_packet_get_side_data(packet.get(), AV_PKT_DATA_SKIP_SAMPLES, &size);
        if (!padding) {
          padding = av_packet_new_side_data(packet.get(), AV_PKT_DATA_SKIP_SAMPLES, 10);
          Require(padding != nullptr, MonitorMediaWriteFailure::allocation);
          std::memset(padding, 0, 10);
        } else Require(size == skip_sample_bytes, MonitorMediaWriteFailure::codec);
        AV_WL32(padding + 4, codec[0]->frame_size - packet->duration);
      }
      av_packet_rescale_ts(packet.get(), codec[index]->time_base, stream[index]->time_base);
      packet->stream_index = index;
      Enqueue(index, std::move(packet));
    }
  }
  void SendAudio() {
    if (!audio_used) return;
    audio_frame->nb_samples = audio_used;
    audio_frame->pts = audio_origin + encoded_audio;
    Native(avcodec_send_frame(codec[0], audio_frame.get()));
    encoded_audio += audio_used;
    Drain(0);
    audio_used = 0;
    audio_frame->nb_samples = codec[0]->frame_size;
    Native(av_frame_make_writable(audio_frame.get()));
  }
  void AcceptConverted(const float* data, int count) {
    Require(count >= 0 && count <= static_cast<int>(scratch.size()) &&
        result.audio_frames <= MonitorMediaWriter::max_duration_ns / second * audio_rate - count,
        MonitorMediaWriteFailure::duration);
    result.audio_frames += count;
    while (count) {
      const int copied = std::min(count, codec[0]->frame_size - audio_used);
      std::memcpy(reinterpret_cast<float*>(audio_frame->data[0]) + audio_used, data, copied * sizeof(float));
      data += copied; count -= copied; audio_used += copied;
      if (audio_used == codec[0]->frame_size) SendAudio();
    }
  }
  int Convert(const std::uint8_t** source, int count) {
    std::uint8_t* target[] = {reinterpret_cast<std::uint8_t*>(scratch.data())};
    const auto converted = swr_convert(resampler, target, static_cast<int>(scratch.size()), source, count);
    Native(converted);
    AcceptConverted(scratch.data(), converted);
    return converted;
  }
  void ReserveQueue(std::uint64_t audio_samples, std::uint64_t video_frames, std::int64_t new_video_ns) {
    // Audio-only packets immediately reach av_write_frame. With two tracks,
    // reserve every still-delayed packet, including both codec flushes, before
    // consuming input. Existing hard Enqueue guards remain defence in depth.
    if (stream_count == 1) return;
    const auto audio_packets = audio_samples ? (audio_samples + 1023) / 1024 + 1 : 0;
    Require(audio_packets >= returned_packets[0] && video_frames >= returned_packets[1] &&
        pending_count <= LocalPcmQueue::max_blocks && pending_bytes <= LocalPcmQueue::max_bytes,
        MonitorMediaWriteFailure::codec);
    const auto audio = audio_packets - returned_packets[0], video = video_frames - returned_packets[1];
    // Counters are bounded by the checked media duration/container budget.
    if (audio + video > LocalPcmQueue::max_blocks - pending_count ||
        audio * (MonitorContainerBudget::max_audio_packet + packet_side_bytes) +
        video * (MonitorContainerBudget::max_video_packet + packet_side_bytes) >
            LocalPcmQueue::max_bytes - pending_bytes) throw QueueLimitReached{};
    auto low = std::numeric_limits<std::int64_t>::max();
    auto high = std::numeric_limits<std::int64_t>::min();
    const auto add = [&](std::int64_t first, std::int64_t last) {
      low = std::min(low, first);
      high = std::max(high, last);
    };
    for (int i = 0; i < stream_count; ++i) if (!pending[i].empty()) {
      add(pending[i].front().ns, pending[i].back().ns);
    }
    if (audio) {
      // AAC priming precedes the first sample by one frame. The last possible
      // output lies at/before the rounded-up admitted sample end.
      const auto first = last_dts[0] == AV_NOPTS_VALUE ?
          av_rescale_q(audio_origin - codec[0]->frame_size, codec[0]->time_base, stream[0]->time_base) : last_dts[0] + 1;
      const auto last = av_rescale_q(audio_origin + static_cast<std::int64_t>((audio_samples + 1023) / 1024 * 1024),
                                    codec[0]->time_base, stream[0]->time_base);
      add(av_rescale_q(first, stream[0]->time_base, nanoseconds),
          av_rescale_q(last, stream[0]->time_base, nanoseconds));
    }
    if (video) {
      // Pinned libvpxenc.c:storeframe sets DTS=PTS. Preserve both timestamp
      // rescalings (local ns -> codec us -> Matroska ms), including the first.
      const auto latest = new_video_ns >= 0 ? av_rescale_q(new_video_ns, nanoseconds, codec[1]->time_base) : last_video_pts;
      const auto last = av_rescale_q(latest, codec[1]->time_base, stream[1]->time_base);
      const auto first = last_dts[1] == AV_NOPTS_VALUE ?
          av_rescale_q(av_rescale_q(result.first_video_ns >= 0 ? result.first_video_ns : new_video_ns,
              nanoseconds, codec[1]->time_base), codec[1]->time_base, stream[1]->time_base) : last_dts[1] + 1;
      add(av_rescale_q(first, stream[1]->time_base, nanoseconds),
          av_rescale_q(last, stream[1]->time_base, nanoseconds));
    }
    if (low <= high && high - low >= second) throw QueueLimitReached{};
  }
  void Reserve(std::uint64_t audio_samples, std::uint64_t video_frames, std::int64_t new_video_ns = -1) {
    const auto bound = container_budget.UpperBytes(audio_samples, video_frames,
        returned_packets[0], returned_packets[1], payload_bytes, video_keys);
    Require(bound.has_value(), MonitorMediaWriteFailure::codec);
    if (*bound > byte_budget) throw ByteLimitReached{};
    ReserveQueue(audio_samples, video_frames, new_video_ns);
    result.peak_reserved_bytes = std::max(result.peak_reserved_bytes, *bound);
  }
  std::uint64_t AudioBound(int next_frames) {
    if (!resampler) return 0;
    // resample.c:resample_flush may reflect at most ceil(filter_length/2)
    // input samples. Include them in get_out_samples before accepting input;
    // the public upper bound then covers conversion AND the eventual flush.
    const auto pending = swr_get_out_samples(resampler, next_frames + resampler_reflection);
    Native(pending);
    return std::min<std::uint64_t>(MonitorMediaWriter::max_duration_ns / second * audio_rate,
        static_cast<std::uint64_t>(result.audio_frames) + pending);
  }
  void Pcm(const LocalPcmBlock& block, std::int64_t first_ns) {
    Require(first_ns >= 0 && first_ns < MonitorMediaWriter::max_duration_ns &&
        block.rate >= 8000 && block.rate <= 48000 && (block.channels == 1 || block.channels == 2) &&
        (!voice_memo || (block.rate == 44100 && block.channels == 1)) &&
        block.frames > 0 && block.frames <= block.rate && block.samples.size() == block.frames * block.channels &&
        (!input_rate || (input_rate == block.rate && input_channels == block.channels &&
                         result.first_audio_ns == first_ns)), MonitorMediaWriteFailure::input);
    const auto maximum_frames = av_rescale_rnd(MonitorMediaWriter::max_duration_ns - first_ns,
        block.rate, second, AV_ROUND_DOWN);
    if (result.input_frames > maximum_frames ||
        block.frames > static_cast<std::uint64_t>(maximum_frames - result.input_frames)) throw DurationReached{};
    if (!resampler) {
      AVChannelLayout input{}, mono{};
      av_channel_layout_default(&input, static_cast<int>(block.channels));
      av_channel_layout_default(&mono, 1);
      const auto status = swr_alloc_set_opts2(&resampler, &mono, AV_SAMPLE_FMT_FLTP, audio_rate,
          &input, AV_SAMPLE_FMT_S16, static_cast<int>(block.rate), 0, nullptr);
      av_channel_layout_uninit(&input);
      av_channel_layout_uninit(&mono);
      Native(status);
      Native(swr_init(resampler));
      std::int64_t filter_size = 0;
      double cutoff = 0;
      Native(av_opt_get_int(resampler, "filter_size", 0, &filter_size));
      Native(av_opt_get_double(resampler, "cutoff", 0, &cutoff));
      Require(filter_size == 32 && cutoff == 0, MonitorMediaWriteFailure::library);
      // Exact default calculation in FFmpeg 9.0.2 resample.c:resample_init.
      // Align filter length to two; 0 cutoff selects its native 0.97 default.
      const auto length = static_cast<int>(std::ceil(filter_size / std::min(audio_rate * 0.97 / block.rate, 1.0)));
      resampler_reflection = ((length + 1) & ~1) / 2;
      input_rate = block.rate; input_channels = block.channels;
      result.first_audio_ns = first_ns;
      // Audio-only recordings follow ordinary AAC clips, without a silent lead.
      audio_origin = stream_count == 1 ? 0 : av_rescale_q(first_ns, nanoseconds, codec[0]->time_base);
    }
    Reserve(AudioBound(static_cast<int>(block.frames)), result.video_frames);
    const std::uint8_t* planes[] = {reinterpret_cast<const std::uint8_t*>(block.samples.data())};
    auto count = static_cast<int>(block.frames);
    int converted;
    do { converted = Convert(planes, count); count = 0; }
    while (converted == static_cast<int>(scratch.size()));
    result.input_frames += block.frames;
  }
  void Image(const LocalVideoBlock& block) {
    Require(stream_count == 2 && block.valid(), MonitorMediaWriteFailure::input);
    const auto nominal_ns = av_rescale_q(1, AVRational{1, 30}, nanoseconds);
    if (block.local_ns > MonitorMediaWriter::max_duration_ns - nominal_ns) throw DurationReached{};
    const auto pts = av_rescale_q(block.local_ns, nanoseconds, codec[1]->time_base);
    Require(pts > last_video_pts, MonitorMediaWriteFailure::input);
    Reserve(AudioBound(0), result.video_frames + 1, block.local_ns);
    auto image = normalizer->Convert(block);
    Require(image.has_value(), normalizer->failure() == MonitorVideoNormalizationFailure::allocation ?
        MonitorMediaWriteFailure::allocation : normalizer->failure() == MonitorVideoNormalizationFailure::input ?
          MonitorMediaWriteFailure::input : MonitorMediaWriteFailure::codec);
    Frame frame(av_frame_alloc());
    Require(frame != nullptr, MonitorMediaWriteFailure::allocation);
    frame->format = codec[1]->pix_fmt;
    frame->width = NormalizedMonitorVideo::width;
    frame->height = NormalizedMonitorVideo::height;
    frame->pts = pts;
    frame->duration = av_rescale_q(1, AVRational{1, 30}, codec[1]->time_base);
    Native(av_frame_get_buffer(frame.get(), 0));
    for (int plane = 0; plane < 3; ++plane) {
      const auto width = plane ? frame->width / 2 : frame->width;
      const auto height = plane ? frame->height / 2 : frame->height;
      const auto offset = plane ? frame->width * frame->height +
          (plane - 1) * frame->width / 2 * (frame->height / 2) : 0;
      for (int row = 0; row < height; ++row) std::memcpy(frame->data[plane] + row * frame->linesize[plane],
          image->bytes.data() + offset + row * width, width);
    }
    Native(avcodec_send_frame(codec[1], frame.get()));
    last_video_pts = pts;
    if (result.first_video_ns < 0) result.first_video_ns = block.local_ns;
    ++result.video_frames;
    result.end_ns = std::max(result.end_ns, block.local_ns + nominal_ns);
    Drain(1);
  }
  void ReleaseNative() noexcept {
    // No callback can reach the file after AVFormat/AVIO have been freed.
    for (auto& queue : pending) queue.clear();
    pending_count = pending_bytes = 0;
    audio_frame.reset();
    for (auto& context : codec) avcodec_free_context(&context);
    swr_free(&resampler);
    normalizer.reset();
    if (format) { avformat_free_context(format); format = nullptr; }
    if (io) { av_freep(&io->buffer); avio_context_free(&io); }
  }
  MonitorMediaWritten Close() noexcept {
    if (finished) return result;
    finished = true;
    bool finalized = false;
    if (started && result.failure == MonitorMediaWriteFailure::none) {
      finalized = Attempt([&] {
        if (resampler) while (Convert(nullptr, 0) > 0) {}
        Require(result.audio_frames > 0 && (stream_count == 1 || result.video_frames > 0), MonitorMediaWriteFailure::input);
        SendAudio();
        Require(encoded_audio == result.audio_frames, MonitorMediaWriteFailure::codec);
        for (int i = 0; i < stream_count; ++i) {
          Native(avcodec_send_frame(codec[i], nullptr));
          Drain(i, true);
        }
        Require(stream_count == 1 || encoded_video == result.video_frames, MonitorMediaWriteFailure::codec);
        FlushPending();
        Require(pending_count == 0, MonitorMediaWriteFailure::codec);
        if (voice_memo && fragment_packets) FlushMemo();
        Native(av_write_trailer(format));
        avio_flush(io);
        Check(io->error, MonitorMediaWriteFailure::io);
        const auto bound = container_budget.UpperBytes(result.audio_frames, result.video_frames,
            returned_packets[0], returned_packets[1], payload_bytes, video_keys);
        Require(bound.has_value() && static_cast<std::uint64_t>(length) <= *bound &&
            *bound <= byte_budget, MonitorMediaWriteFailure::codec);
        const auto end = av_rescale_q(audio_origin + result.audio_frames, codec[0]->time_base, nanoseconds);
        Require(end <= MonitorMediaWriter::max_duration_ns, MonitorMediaWriteFailure::duration);
        result.end_ns = std::max(result.end_ns, end);
      });
    } else if (result.failure == MonitorMediaWriteFailure::none) Fail(MonitorMediaWriteFailure::input);
    ReleaseNative();
    result.file = file ? file->Finish(finalized) : MonitorRecordingFile::Closed{true, false, 0};
    if (!result.file.released || (finalized && !result.file.valid)) Fail(MonitorMediaWriteFailure::io);
    return result;
  }
};

MonitorMediaWriter::MonitorMediaWriter() : impl_(std::make_unique<Impl>()) {}
MonitorMediaWriter::~MonitorMediaWriter() { Finish(); }
bool MonitorMediaWriter::Start(const MonitorMediaOutput& output, MonitorRecordingFile::Calls calls) noexcept {
  std::lock_guard<std::mutex> held(impl_->mutex);
  if (impl_->attempted || impl_->finished) return false;
  impl_->attempted = true;
  return impl_->Attempt([&] { impl_->Open(output, std::move(calls)); });
}
bool MonitorMediaWriter::Audio(const LocalPcmBlock& block, std::int64_t first_ns) noexcept {
  std::lock_guard<std::mutex> held(impl_->mutex);
  if (!impl_->started || impl_->finished || impl_->result.duration_limit_reached || impl_->result.byte_limit_reached ||
      impl_->result.queue_limit_reached ||
      impl_->result.failure != MonitorMediaWriteFailure::none) return false;
  return impl_->Attempt([&] { impl_->Pcm(block, first_ns); });
}
bool MonitorMediaWriter::Video(const LocalVideoBlock& block) noexcept {
  std::lock_guard<std::mutex> held(impl_->mutex);
  if (!impl_->started || impl_->finished || impl_->result.duration_limit_reached || impl_->result.byte_limit_reached ||
      impl_->result.queue_limit_reached ||
      impl_->result.failure != MonitorMediaWriteFailure::none) return false;
  return impl_->Attempt([&] { impl_->Image(block); });
}
MonitorMediaWritten MonitorMediaWriter::Finish() noexcept {
  std::lock_guard<std::mutex> held(impl_->mutex);
  return impl_->Close();
}

}  // namespace nonet
