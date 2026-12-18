#include "monitor_media_inspector.h"
#include "monitor_audio_decoder.h"
#include "monitor_video_decoder.h"
#include "monitor_codec_runtime.h"
#include "monitor_container_budget.h"
#include "monitor_inspection_memory.h"
#include "monitor_voice_memo_fragments.h"

extern "C" {
#include <libavutil/sha.h>
}

#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <limits>
#include <new>
#include <utility>

namespace nonet {
namespace {
struct Invalid { MonitorMediaInspectFailure reason; };
void Require(bool value, MonitorMediaInspectFailure reason = MonitorMediaInspectFailure::container) {
  if (!value) throw Invalid{reason};
}
void Active(const std::atomic<bool>& cancelled) {
  Require(!cancelled.load(), MonitorMediaInspectFailure::interrupted);
}

struct Reader {
  MonitorRecordingFile file;
  std::uint64_t length;
  const std::atomic<bool>& cancelled;
  std::int64_t position = 0;
  AVIOContext* io = nullptr;
  bool external_requested = false;
  Reader(const MonitorMediaInput& input, const std::atomic<bool>& stop, MonitorRecordingFile::Calls calls)
      : file(input.file.support, input.file.account_hash, input.file.id, input.file.binding,
             input.file.container, true, input.file.byte_budget, input.file.borrowed_ownership, std::move(calls)),
        length(input.bytes), cancelled(stop) {}
  bool Read(std::uint64_t at, void* bytes, std::size_t count) {
    return !cancelled.load() && at <= length && count <= length - at &&
        file.ReadAt(at, bytes, count) == static_cast<ssize_t>(count);
  }
  static int ReadPacket(void* opaque, std::uint8_t* bytes, int count) {
    auto& self = *static_cast<Reader*>(opaque);
    if (self.cancelled.load()) return AVERROR_EXIT;
    if (count <= 0 || self.position < 0 || static_cast<std::uint64_t>(self.position) > self.length) return AVERROR(EINVAL);
    const auto take = std::min<std::uint64_t>(count, self.length - self.position);
    if (!take) return AVERROR_EOF;
    if (!self.Read(self.position, bytes, take)) return AVERROR(EIO);
    self.position += take;
    return static_cast<int>(take);
  }
  static std::int64_t Seek(void* opaque, std::int64_t offset, int whence) {
    auto& self = *static_cast<Reader*>(opaque);
    if (self.cancelled.load()) return AVERROR_EXIT;
    whence &= ~AVSEEK_FORCE;
    if (whence == AVSEEK_SIZE) return self.length;
    const auto base = whence == SEEK_SET ? 0 : whence == SEEK_CUR ? self.position :
        whence == SEEK_END ? static_cast<std::int64_t>(self.length) : -1;
    if (base < 0 || (offset < 0 && offset < -base) ||
        (offset > 0 && base > std::numeric_limits<std::int64_t>::max() - offset)) return AVERROR(EINVAL);
    const auto next = base + offset;
    if (next < 0 || static_cast<std::uint64_t>(next) > self.length) return AVERROR(EINVAL);
    return self.position = next;
  }
  void OpenIo() {
    // Same fixed callback buffer as the existing independent decoder fixture.
    auto* buffer = static_cast<std::uint8_t*>(av_malloc(4096));
    Require(buffer != nullptr, MonitorMediaInspectFailure::allocation);
    io = avio_alloc_context(buffer, 4096, 0, this, ReadPacket, nullptr, Seek);
    if (!io) { av_free(buffer); throw Invalid{MonitorMediaInspectFailure::allocation}; }
    io->seekable = AVIO_SEEKABLE_NORMAL;
  }
  void CloseIo() noexcept {
    if (io) { av_freep(&io->buffer); avio_context_free(&io); }
  }
  ~Reader() { CloseIo(); }
};

std::uint64_t Integer(const std::uint8_t* bytes, std::size_t count) {
  std::uint64_t value = 0;
  for (std::size_t n = 0; n < count; ++n) value = (value << 8) | bytes[n];
  return value;
}
// The fixed native AAC muxer has one sample description, bounded stts/stsc/
// stsz/chunk tables, and at most an empty edit followed by one media edit.
// Validate counts before libavformat can allocate from them. Keep no arrays.
struct AudioMovieTables {
  struct Table { std::uint64_t at = 0, count = 0; } times, chunks, sizes;
  std::uint64_t packets = 0, offsets = 0, roll_packets = 0, fixed_size = 0;
  unsigned bundles = 0, edit_lists = 0;
  bool description = false, clock = false, edits = false, roll = false;

  bool Count(Reader& input, Table& table, std::uint64_t begin, std::uint64_t end,
             std::uint64_t width) {
    std::uint8_t full[8];
    if (table.at || end - begin < sizeof(full) || !input.Read(begin, full, sizeof(full)) || Integer(full, 4)) return false;
    const auto count = Integer(full + 4, 4), bytes = end - begin - sizeof(full);
    if (!count || count > MonitorInspectionAudioPackets() || bytes % width || count != bytes / width) return false;
    table = {begin + sizeof(full), count};
    return true;
  }
  bool Header(Reader& input, std::uint64_t begin, std::uint64_t end) {
    std::uint8_t header[32]{};
    if (clock || end - begin < 24 || !input.Read(begin, header, 24) ||
        header[0] > 1 || Integer(header + 1, 3)) return false;
    const auto version = header[0];
    if (version && (end - begin < 36 || !input.Read(begin, header, 32))) return false;
    const auto rate_at = version ? 20 : 12, duration_at = version ? 24 : 16;
    if (Integer(header + rate_at, 4) != 16000 ||
        Integer(header + duration_at, version ? 8 : 4) > MonitorInspectionAudioPackets() * 1024) return false;
    clock = true;
    return true;
  }
  bool Edit(Reader& input, std::uint64_t begin, std::uint64_t end) {
    std::uint8_t header[8], entry[20];
    if (edits || end - begin < sizeof(header) || !input.Read(begin, header, sizeof(header)) ||
        header[0] > 1 || Integer(header + 1, 3)) return false;
    const auto version = header[0];
    const auto width = version ? 20U : 12U;
    const auto count = Integer(header + 4, 4);
    if (!count || count > 2 || end - begin - sizeof(header) != count * width) return false;
    bool media = false;
    for (std::uint64_t n = 0; n < count; ++n) {
      if (!input.Read(begin + sizeof(header) + n * width, entry, width)) return false;
      const auto time_width = version ? 8U : 4U;
      const auto time = Integer(entry + time_width, time_width);
      const auto empty = version ? std::numeric_limits<std::uint64_t>::max() :
                                   std::numeric_limits<std::uint32_t>::max();
      // movenc.c:4133-4235 writes non-repeating 1.0-rate edits. Only the
      // optional first entry is empty; media can never duplicate the index.
      if (Integer(entry + 2 * time_width, 4) != 0x00010000 || media ||
          (time == empty ? n != 0 : time > 1024)) return false;
      if (time != empty) media = true;
    }
    edits = media;
    return media;
  }
  bool SampleTable(Reader& input, const std::string& type, std::uint64_t begin, std::uint64_t end) {
    std::uint8_t header[24]{};
    const auto size = end - begin;
    if (type == "stsd") {
      if (description || size < 44 || !input.Read(begin, header, sizeof(header)) ||
          Integer(header, 4) || Integer(header + 4, 4) != 1 ||
          Integer(header + 8, 4) != size - 8 || std::memcmp(header + 12, "mp4a", 4) ||
          Integer(header + 22, 2) != 1) return false;
      description = true; return true;
    }
    if (type == "stsz") {
      if (packets || size < 12 || !input.Read(begin, header, 12) || Integer(header, 4)) return false;
      const auto fixed = Integer(header + 4, 4), count = Integer(header + 8, 4);
      if (!count || count > MonitorInspectionAudioPackets() || fixed > MonitorContainerBudget::max_audio_packet ||
          size - 12 != (fixed ? 0 : 4 * count)) return false;
      packets = count; fixed_size = fixed;
      if (!fixed) sizes = {begin + 12, count};
      return true;
    }
    if (type == "stts") return Count(input, times, begin, end, 8);
    if (type == "stsc") return Count(input, chunks, begin, end, 12);
    if (type == "stco" || type == "co64") {
      Table table;
      if (offsets || !Count(input, table, begin, end, type == "co64" ? 8 : 4)) return false;
      offsets = table.count; return true;
    }
    // The native AAC writer emits one roll group with a one-frame preroll;
    // mov.c ignores roll groups. Other codec/encryption tables are not part
    // of this profile and cannot acquire an unaccounted metadata allocation.
    if (type == "sgpd") {
      if (roll || size != 18 || !input.Read(begin, header, 18) || Integer(header, 4) != 0x01000000 ||
          std::memcmp(header + 4, "roll", 4) || Integer(header + 8, 4) != 2 ||
          Integer(header + 12, 4) != 1 || Integer(header + 16, 2) != 0xffff) return false;
      roll = true; return true;
    }
    if (type == "sbgp") {
      if (roll_packets || size != 20 || !input.Read(begin, header, 20) || Integer(header, 4) ||
          std::memcmp(header + 4, "roll", 4) || Integer(header + 8, 4) != 1 ||
          Integer(header + 16, 4) != 1) return false;
      roll_packets = Integer(header + 12, 4);
      return roll_packets && roll_packets <= MonitorInspectionAudioPackets();
    }
    return type == "free" || type == "skip";
  }
  bool Complete(Reader& input) const {
    if (bundles != 1 || !clock || !description || !packets || !offsets || !times.at || !chunks.at ||
        (edit_lists && !edits) || roll != (roll_packets != 0) || (roll && roll_packets != packets)) return false;
    // Inspect variable packet lengths in the existing 4096-byte IO granule;
    // neither a table nor a declared oversized packet becomes an allocation.
    if (fixed_size) {
      if (packets > input.length / fixed_size) return false;
    } else {
      std::uint8_t bytes[4096];
      std::uint64_t payload = 0;
      for (std::uint64_t at = 0; at < sizes.count;) {
        const auto take = std::min<std::uint64_t>(sizeof(bytes) / 4, sizes.count - at);
        if (!input.Read(sizes.at + at * 4, bytes, static_cast<std::size_t>(take * 4))) return false;
        for (std::uint64_t n = 0; n < take; ++n) {
          const auto count = Integer(bytes + n * 4, 4);
          if (!count || count > MonitorContainerBudget::max_audio_packet || count > input.length - payload) return false;
          payload += count;
        }
        at += take;
      }
    }
    std::uint64_t samples = 0;
    std::uint8_t entry[12];
    for (std::uint64_t n = 0; n < times.count; ++n) {
      if (!input.Read(times.at + n * 8, entry, 8)) return false;
      const auto count = Integer(entry, 4), duration = Integer(entry + 4, 4);
      if (!count || count > packets - samples || !duration || duration > 1024) return false;
      samples += count;
      // AAC-LC has full 1024-sample packets except the single final delta.
      // A media edit can therefore discard at most its one priming packet.
      if (duration != 1024 && (count != 1 || samples != packets)) return false;
    }
    if (samples != packets) return false;
    samples = 0;
    std::uint64_t previous = 0, per_chunk = 0;
    const auto append = [&](std::uint64_t count) {
      if (!per_chunk || count > (packets - samples) / per_chunk) return false;
      samples += count * per_chunk; return true;
    };
    for (std::uint64_t n = 0; n < chunks.count; ++n) {
      if (!input.Read(chunks.at + n * 12, entry, 12)) return false;
      const auto first = Integer(entry, 4), count = Integer(entry + 4, 4);
      if (!first || first > offsets || first <= previous || !count || count > packets ||
          Integer(entry + 8, 4) != 1 || (!n && first != 1)) return false;
      if (previous && !append(first - previous)) return false;
      previous = first; per_chunk = count;
    }
    return append(offsets + 1 - previous) && samples == packets;
  }
};

bool LocalReferences(Reader& input) {
  // Finite hierarchy and exact local dref match RecordingContainer.swift.
  // The extra audio-table preflight uses fixed reads, never atom-sized data.
  const char* children[] = {"moov", "trak", "mdia", "minf", "dinf"};
  std::uint64_t movies = 0, media = 0, references = 0;
  AudioMovieTables tables;
  std::function<bool(std::uint64_t, std::uint64_t, unsigned)> walk;
  walk = [&](std::uint64_t begin, std::uint64_t end, unsigned level) {
    for (auto at = begin; at < end;) {
      std::uint8_t header[16]{};
      if (end - at < 8 || !input.Read(at, header, 8)) return false;
      auto size = Integer(header, 4);
      std::uint64_t width = 8;
      if (size == 1) {
        if (end - at < 16 || !input.Read(at + 8, header + 8, 8)) return false;
        size = Integer(header + 8, 8); width = 16;
      } else if (!size) { size = end - at; }
      if (size < width || size > end - at) return false;
      const auto next = at + size, payload = at + width;
      const std::string type(reinterpret_cast<char*>(header + 4), 4);
      if (!level) {
        if (type == "moov") ++movies;
        if (type == "mdat") ++media;
        if (type == "moof" || type == "mfra" || type == "sidx") return false;
      }
      if (level < 5 && type == children[level]) {
        if (!walk(payload, next, level + 1)) return false;
      } else if (level == 4 && type == "stbl") {
        if (++tables.bundles != 1 || !walk(payload, next, 6)) return false;
      } else if (level == 2 && type == "edts") {
        if (++tables.edit_lists != 1 || !walk(payload, next, 7)) return false;
      } else if (level == 3 && type == "mdhd") {
        if (!tables.Header(input, payload, next)) return false;
      } else if (level == 6) {
        if (!tables.SampleTable(input, type, payload, next)) return false;
      } else if (level == 7) {
        if (type != "elst" || !tables.Edit(input, payload, next)) return false;
      } else if (level == 5 && type == "dref") {
        std::uint8_t full[20];
        if (next - payload != 20 || !input.Read(payload, full, 20) || Integer(full, 4) ||
            Integer(full + 4, 4) != 1 || Integer(full + 8, 4) != 12 ||
            std::memcmp(full + 12, "url ", 4) || Integer(full + 16, 4) != 1) return false;
        ++references;
      }
      at = next;
    }
    return true;
  };
  return input.length && walk(0, input.length, 0) && movies == 1 && media && references == 1 && tables.Complete(input);
}

std::string Digest(Reader& input, std::uint64_t bytes_to_hash) {
  auto* sha = av_sha_alloc();
  Require(sha != nullptr, MonitorMediaInspectFailure::allocation);
  std::unique_ptr<AVSHA, void(*)(AVSHA*)> owned(sha, [](AVSHA* p) { av_free(p); });
  Require(av_sha_init(sha, 256) == 0, MonitorMediaInspectFailure::library);
  std::uint8_t bytes[4096], hash[32];
  for (std::uint64_t at = 0; at < bytes_to_hash;) {
    Active(input.cancelled);
    const auto take = std::min<std::uint64_t>(sizeof(bytes), bytes_to_hash - at);
    Require(input.file.ReadAt(at, bytes, take) == static_cast<ssize_t>(take),
            MonitorMediaInspectFailure::io);
    av_sha_update(sha, bytes, take); at += take;
  }
  av_sha_final(sha, hash);
  std::string value;
  value.reserve(64);
  for (auto byte : hash) {
    value += "0123456789abcdef"[byte >> 4]; value += "0123456789abcdef"[byte & 15];
  }
  return value;
}
std::string Digest(Reader& input) { return Digest(input, input.length); }
}  // namespace

MonitorMediaInspectionCalls::MonitorMediaInspectionCalls()
    : protect_memory(ProtectMonitorInspectionMemory) {}

MonitorMediaInspected InspectMonitorMedia(const MonitorMediaInput& input,
    const std::atomic<bool>& cancelled, MonitorMediaInspectionCalls calls,
    bool recover_memo) noexcept {
  MonitorMediaInspected result;
  std::unique_ptr<Reader> reader;
  AVFormatContext* format = nullptr;
  std::array<AVCodecContext*, 2> decoders{};
  AVFrame* frame = nullptr;
  AVPacket* packet = nullptr;
  try {
    Active(cancelled);
    const bool memo = input.file.container == MonitorRecordingContainer::voice_memo_m4a;
    const int rate = memo ? 44100 : 16000;
    Require((memo || !recover_memo) && input.bytes && input.bytes <= input.file.byte_budget && input.bytes <= MonitorRecordingFile::max_bytes &&
        input.sha256.size() == 64 && input.sha256.find_first_not_of("0123456789abcdef") == std::string::npos &&
        (memo || input.file.container == MonitorRecordingContainer::audio_m4a ||
         input.file.container == MonitorRecordingContainer::audio_video_matroska),
        MonitorMediaInspectFailure::input);
    const bool video = input.file.container == MonitorRecordingContainer::audio_video_matroska;
    Require(MonitorRecordingRuntimeAllowed(), MonitorMediaInspectFailure::library);
    Require(calls.protect_memory && calls.protect_memory(video ? 2 : 1, memo),
            MonitorMediaInspectFailure::memory);
    // This helper owns one purpose. The per-allocation guard complements the
    // cumulative process ceiling; neither call may enter the Flutter parent.
    const auto budget = MonitorInspectionMemoryBudget(video ? 2 : 1, memo);
    Require(budget.has_value() && budget->allocation <= std::numeric_limits<std::size_t>::max() &&
        budget->allocation <= std::numeric_limits<unsigned>::max(), MonitorMediaInspectFailure::memory);
    av_max_alloc(static_cast<std::size_t>(budget->allocation));
    reader = std::make_unique<Reader>(input, cancelled, std::move(calls.file));
    Require(reader->file.Prepare(input.file.requested_path), MonitorMediaInspectFailure::io);
    std::uint8_t extra;
    Require(reader->file.ReadAt(input.bytes, &extra, 1) == 0, MonitorMediaInspectFailure::input);
    Require(Digest(*reader) == input.sha256, MonitorMediaInspectFailure::input);
    std::optional<MonitorVoiceMemoPrefix> prefix;
    if (memo) {
      prefix = ScanMonitorVoiceMemo(input.bytes, [&](std::uint64_t at, std::uint8_t* bytes,
                                                      std::size_t count) {
        return reader->Read(at, bytes, count);
      });
      Require(prefix && (recover_memo ? prefix->bytes < input.bytes :
                                       prefix->bytes == input.bytes));
      reader->length = prefix->bytes;
    } else if (!video) {
      Require(LocalReferences(*reader));
    }
    reader->OpenIo();
    format = avformat_alloc_context();
    Require(format != nullptr, MonitorMediaInspectFailure::allocation);
    format->pb = reader->io;
    format->opaque = reader.get();
    format->flags |= AVFMT_FLAG_CUSTOM_IO;
    format->max_streams = video ? 2 : 1;
    format->max_index_size = static_cast<unsigned>(budget->allocation);
    format->interrupt_callback = {[](void* p) {
      return static_cast<const std::atomic<bool>*>(p)->load() ? 1 : 0;
    }, const_cast<std::atomic<bool>*>(&cancelled)};
    format->io_open = [](AVFormatContext* context, AVIOContext** output, const char*, int, AVDictionary**) {
      static_cast<Reader*>(context->opaque)->external_requested = true;
      if (output) *output = nullptr;
      return AVERROR(EACCES);
    };
    Require(avformat_open_input(&format, nullptr, av_find_input_format(video ? "matroska" : "mov"), nullptr) >= 0);
    // Our own closed muxers carry complete track headers. Never let an implicit
    // find_stream_info decode through contexts lacking the explicit limits.
    Require(format->nb_streams == (video ? 2U : 1U) && !format->nb_chapters);
    if (!video) Require(avformat_index_get_entries_count(format->streams[0]) > 0 &&
        static_cast<std::uint64_t>(avformat_index_get_entries_count(format->streams[0])) <= MonitorInspectionAudioPackets(memo));
    int audio = -1, image = -1;
    for (unsigned n = 0; n < format->nb_streams; ++n) {
      const auto* parameters = format->streams[n]->codecpar;
      if (parameters->codec_id == AV_CODEC_ID_AAC && parameters->codec_type == AVMEDIA_TYPE_AUDIO &&
          parameters->sample_rate == rate && parameters->ch_layout.nb_channels == 1 && audio < 0) audio = n;
      else if (video && parameters->codec_id == AV_CODEC_ID_VP8 && parameters->codec_type == AVMEDIA_TYPE_VIDEO &&
               parameters->width == 640 && parameters->height == 480 && image < 0) image = n;
      else throw Invalid{MonitorMediaInspectFailure::container};
      const auto timebase = format->streams[n]->time_base;
      Require(timebase.num > 0 && timebase.den > 0 &&
              (!memo || (timebase.num == 1 && timebase.den == rate)));
      decoders[n] = avcodec_alloc_context3(avcodec_find_decoder(parameters->codec_id));
      Require(decoders[n] != nullptr, MonitorMediaInspectFailure::allocation);
      Require(avcodec_parameters_to_context(decoders[n], parameters) >= 0, MonitorMediaInspectFailure::codec);
      decoders[n]->thread_count = 1;
      decoders[n]->max_pixels = 640 * 480;
      // aac/aacdec.c:202 uses a 2048-sample native window even for AAC-LC.
      // Actual admitted decoded LC frames remain <=1024 samples below.
      decoders[n]->max_samples = 2048;
      decoders[n]->pkt_timebase = timebase;
      Require(avcodec_open2(decoders[n], decoders[n]->codec, nullptr) >= 0, MonitorMediaInspectFailure::codec);
    }
    Require(audio >= 0 && (!video || image >= 0));
    frame = av_frame_alloc(); packet = av_packet_alloc();
    Require(frame && packet, MonitorMediaInspectFailure::allocation);
    std::array<std::int64_t, 2> previous{AV_NOPTS_VALUE, AV_NOPTS_VALUE};
    constexpr auto maximum_us = MonitorMediaWriter::max_duration_ns / 1000;
    const auto maximum_samples = static_cast<std::uint64_t>(maximum_us / 1000000 * rate);
    const auto memo_samples = prefix ? prefix->ticks - 1024 : 0;
    const auto drain = [&](int index) {
      for (;;) {
        Active(cancelled);
        const int status = avcodec_receive_frame(decoders[index], frame);
        if (status == AVERROR_EOF || status == AVERROR(EAGAIN)) return;
        Require(status >= 0 && !frame->decode_error_flags && frame->best_effort_timestamp != AV_NOPTS_VALUE,
                MonitorMediaInspectFailure::codec);
        const auto stamp = frame->best_effort_timestamp;
        if (memo && stamp < 0) {
          Require(previous[index] == AV_NOPTS_VALUE && stamp == -1024 &&
              decoders[index]->profile == AV_PROFILE_AAC_LOW &&
              frame->sample_rate == rate && frame->ch_layout.nb_channels == 1 &&
              frame->nb_samples == 1024);
          previous[index] = stamp;
          av_frame_unref(frame);
          continue;
        }
        const auto us = av_rescale_q(stamp, format->streams[index]->time_base, AVRational{1, 1000000});
        Require(us >= 0 && us < maximum_us && (previous[index] == AV_NOPTS_VALUE || us > previous[index]));
        previous[index] = us;
        if (index == audio) {
          Require(decoders[index]->profile == AV_PROFILE_AAC_LOW && frame->sample_rate == rate &&
              frame->ch_layout.nb_channels == 1 && frame->nb_samples > 0 && frame->nb_samples <= 1024,
              MonitorMediaInspectFailure::codec);
          auto samples = static_cast<std::uint64_t>(frame->nb_samples);
          if (memo) {
            Require(static_cast<std::uint64_t>(stamp) == result.audio_frames &&
                    result.audio_frames < memo_samples);
            // The final decoded AAC frame may be padded past its declared
            // duration. Only samples in the confirmed fragment timeline count.
            samples = std::min(samples, memo_samples - result.audio_frames);
          }
          Require(result.audio_frames <= maximum_samples - samples);
          const auto tail = av_rescale_q(samples, AVRational{1, rate}, AVRational{1, 1000000});
          Require(tail > 0 && us <= maximum_us - tail);
          if (!result.audio_frames) result.first_audio_us = us;
          else if (!result.second_audio_us) result.second_audio_us = us;
          result.last_audio_us = us;
          result.duration_us = std::max(result.duration_us, us + tail);
          result.audio_frames += samples;
        } else {
          Require(frame->width == 640 && frame->height == 480 && frame->format == AV_PIX_FMT_YUV420P && frame->duration > 0,
                  MonitorMediaInspectFailure::codec);
          const auto tail = av_rescale_q(frame->duration, format->streams[index]->time_base, AVRational{1, 1000000});
          Require(tail > 0 && us <= maximum_us - tail && result.video_frames < static_cast<std::uint64_t>(maximum_us));
          if (!result.video_frames) result.first_video_us = us;
          else if (!result.second_video_us) result.second_video_us = us;
          result.last_video_us = us;
          result.duration_us = std::max(result.duration_us, us + tail);
          ++result.video_frames;
        }
        av_frame_unref(frame);
      }
    };
    int status;
    std::uint64_t read_packets = 0;
    while ((status = av_read_frame(format, packet)) >= 0) {
      Active(cancelled);
      const int index = packet->stream_index;
      Require(index >= 0 && static_cast<unsigned>(index) < format->nb_streams && packet->size > 0 &&
          static_cast<std::uint64_t>(packet->size) <= (index == audio ? MonitorContainerBudget::max_audio_packet :
                                                    MonitorContainerBudget::max_video_packet));
      if (memo) Require(++read_packets <= prefix->packets);
      Require(avcodec_send_packet(decoders[index], packet) >= 0, MonitorMediaInspectFailure::codec);
      drain(index); av_packet_unref(packet);
    }
    Active(cancelled);
    Require(status == AVERROR_EOF && !reader->external_requested);
    for (unsigned n = 0; n < format->nb_streams; ++n) {
      Require(avcodec_send_packet(decoders[n], nullptr) >= 0, MonitorMediaInspectFailure::codec);
      drain(n);
    }
    Require(result.audio_frames && result.second_audio_us > result.first_audio_us && result.last_audio_us >= result.second_audio_us &&
        result.duration_us > 0 && (!video || (result.video_frames > 1 && result.second_video_us > result.first_video_us &&
                                           result.last_video_us >= result.second_video_us)));
    if (memo) {
      Require(read_packets == prefix->packets && result.audio_frames == memo_samples);
      result.duration_us = av_rescale_q(memo_samples, AVRational{1, rate}, AVRational{1, 1000000});
      if (recover_memo) {
        result.recovered_bytes = prefix->bytes;
        result.recovered_sha256 = Digest(*reader);
      }
    }
    Require(Digest(*reader, input.bytes) == input.sha256, MonitorMediaInspectFailure::input);
    result.sha256 = input.sha256;
    result.sample_rate = rate; result.channels = 1;
    result.valid = true;
  } catch (const Invalid& error) { result.failure = error.reason; }
    catch (const std::bad_alloc&) { result.failure = MonitorMediaInspectFailure::allocation; }
    catch (...) { result.failure = MonitorMediaInspectFailure::codec; }
  for (auto*& decoder : decoders) avcodec_free_context(&decoder);
  av_frame_free(&frame); av_packet_free(&packet); avformat_close_input(&format);
  if (reader) {
    reader->CloseIo();
    result.file = reader->file.Finish(result.valid && !cancelled.load());
  } else { result.file.released = true; } // No payload file was acquired.
  if (cancelled.load()) result.failure = MonitorMediaInspectFailure::interrupted;
  if (!result.file.released || (result.valid && (!result.file.valid || result.file.bytes != input.bytes))) {
    result.failure = MonitorMediaInspectFailure::io;
  }
  result.valid = result.valid && result.failure == MonitorMediaInspectFailure::none;
  if (!result.valid) {
    const auto closed = result.file;
    const auto failure = result.failure;
    result = {};
    result.file = closed; result.failure = failure;
  }
  return result;
}

// Shares only read-only confinement/parsing with inspection. A partial pull or
// a successful Close is never a complete inspection or a playback permission.
struct MonitorAudioDecoder::Impl {
  const std::atomic<bool>& cancelled;
  MonitorMediaInspectionCalls calls;
  MonitorMediaInput input;
  std::unique_ptr<Reader> reader;
  AVFormatContext* format = nullptr;
  AVCodecContext* decoder = nullptr;
  AVFrame* frame = nullptr;
  AVPacket* packet = nullptr;
  SwrContext* conversion = nullptr;
  MonitorAudioDecodeState state;
  MonitorRecordingFile::Closed closed{};
  bool attempted = false, retired = false, flushing = false;
  std::int64_t target_sample = 0, previous_sample = -1, origin_sample = 0;
  int audio_stream = 0;
  bool video = false, memo = false;
  int rate = 16000;
  std::int64_t memo_end_sample = 0;
  std::uint64_t decoded_samples = 0;
  static constexpr std::int64_t maximum_us = MonitorMediaWriter::max_duration_ns / 1000;
  std::uint64_t MaximumSamples() const { return maximum_us / 1000000 * rate; }

  Impl(const std::atomic<bool>& stop, MonitorMediaInspectionCalls value)
      : cancelled(stop), calls(std::move(value)) {}
  void Current() {
    Active(cancelled);
    Require(!retired && state.ready && state.failure == MonitorMediaInspectFailure::none,
            MonitorMediaInspectFailure::input);
    // Demuxers may already hold the next packet. Check the original file and
    // marker even when the next frame needs no new payload read.
    std::uint8_t extra;
    Require(reader && !reader->external_requested && reader->file.ReadAt(input.bytes, &extra, 0) == 0,
            MonitorMediaInspectFailure::io);
    Active(cancelled);
  }
  void Fail(MonitorMediaInspectFailure reason) noexcept {
    if (state.failure == MonitorMediaInspectFailure::none) state.failure = reason;
    state.ready = false; state.eof = false;
  }
  void OpenCodec(const AVStream& stream) {
    decoder = avcodec_alloc_context3(avcodec_find_decoder(AV_CODEC_ID_AAC));
    Require(decoder != nullptr, MonitorMediaInspectFailure::allocation);
    Require(avcodec_parameters_to_context(decoder, stream.codecpar) >= 0, MonitorMediaInspectFailure::codec);
    decoder->thread_count = 1; decoder->max_samples = 2048;
    decoder->pkt_timebase = stream.time_base;
    Require(avcodec_open2(decoder, decoder->codec, nullptr) >= 0, MonitorMediaInspectFailure::codec);
  }
  void Cleanup() noexcept {
    swr_free(&conversion);
    avcodec_free_context(&decoder);
    av_frame_free(&frame); av_packet_free(&packet);
    avformat_close_input(&format);
    if (reader) reader->CloseIo();
  }
};

MonitorAudioDecoder::MonitorAudioDecoder(const std::atomic<bool>& cancelled,
    MonitorMediaInspectionCalls calls) : impl_(std::make_unique<Impl>(cancelled, std::move(calls))) {}
MonitorAudioDecoder::~MonitorAudioDecoder() { Close(); }

bool MonitorAudioDecoder::Open(const MonitorMediaInput& input) noexcept {
  return OpenOwned(input, nullptr);
}
bool MonitorAudioDecoder::Open(const MonitorMediaInput& input, const MonitorMediaInspected& inspected) noexcept {
  return OpenOwned(input, &inspected);
}
bool MonitorAudioDecoder::OpenOwned(const MonitorMediaInput& input, const MonitorMediaInspected* inspected) noexcept {
  auto& self = *impl_;
  try {
    Active(self.cancelled);
    Require(!self.attempted && !self.retired, MonitorMediaInspectFailure::input);
    self.attempted = true;
    self.video = inspected != nullptr;
    self.memo = input.file.container == MonitorRecordingContainer::voice_memo_m4a;
    self.rate = self.memo ? 44100 : 16000;
    Require((self.memo ? !self.video :
        input.file.container == (self.video ? MonitorRecordingContainer::audio_video_matroska :
                                             MonitorRecordingContainer::audio_m4a)) &&
        input.bytes && input.bytes <= input.file.byte_budget && input.bytes <= MonitorRecordingFile::max_bytes &&
        input.sha256.size() == 64 && input.sha256.find_first_not_of("0123456789abcdef") == std::string::npos,
        MonitorMediaInspectFailure::input);
    Require(MonitorRecordingRuntimeAllowed(), MonitorMediaInspectFailure::library);
    Require(self.calls.protect_memory && self.calls.protect_memory(self.video ? 2 : 1, self.memo),
            MonitorMediaInspectFailure::memory);
    const auto budget = MonitorInspectionMemoryBudget(self.video ? 2 : 1, self.memo);
    Require(budget.has_value() && budget->allocation <= std::numeric_limits<std::size_t>::max() &&
        budget->allocation <= std::numeric_limits<unsigned>::max(), MonitorMediaInspectFailure::memory);
    av_max_alloc(static_cast<std::size_t>(budget->allocation));
    self.input = input;
    self.reader = std::make_unique<Reader>(input, self.cancelled, std::move(self.calls.file));
    auto& reader = *self.reader;
    Require(reader.file.Prepare(input.file.requested_path), MonitorMediaInspectFailure::io);
    std::uint8_t extra;
    Require(reader.file.ReadAt(input.bytes, &extra, 1) == 0 && Digest(reader) == input.sha256,
            MonitorMediaInspectFailure::input);
    if (self.memo) {
      const auto prefix = ScanMonitorVoiceMemo(input.bytes,
          [&](std::uint64_t at, std::uint8_t* bytes, std::size_t count) {
            return reader.Read(at, bytes, count);
          });
      Require(prefix && prefix->bytes == input.bytes);
      self.memo_end_sample = static_cast<std::int64_t>(prefix->ticks - 1024);
    } else if (!self.video) Require(LocalReferences(reader));
    reader.OpenIo();
    self.format = avformat_alloc_context();
    Require(self.format != nullptr, MonitorMediaInspectFailure::allocation);
    self.format->pb = reader.io;
    self.format->opaque = &reader;
    self.format->flags |= AVFMT_FLAG_CUSTOM_IO;
    self.format->max_streams = self.video ? 2 : 1;
    self.format->max_index_size = static_cast<unsigned>(budget->allocation);
    self.format->interrupt_callback = {[](void* value) {
      return static_cast<const std::atomic<bool>*>(value)->load() ? 1 : 0;
    }, const_cast<std::atomic<bool>*>(&self.cancelled)};
    self.format->io_open = [](AVFormatContext* context, AVIOContext** output, const char*, int, AVDictionary**) {
      static_cast<Reader*>(context->opaque)->external_requested = true;
      if (output) *output = nullptr;
      return AVERROR(EACCES);
    };
    Require(avformat_open_input(&self.format, nullptr, av_find_input_format(self.video ? "matroska" : "mov"), nullptr) >= 0);
    Require(self.format->nb_streams == (self.video ? 2U : 1U) && !self.format->nb_chapters);
    if (self.video) {
      Require(inspected->valid && inspected->failure == MonitorMediaInspectFailure::none &&
          inspected->file.released && inspected->file.valid && inspected->file.bytes == input.bytes &&
          inspected->sha256 == input.sha256 && inspected->sample_rate == 16000 && inspected->channels == 1 &&
          inspected->audio_frames > 0 && inspected->first_audio_us >= 0 &&
          inspected->second_audio_us > inspected->first_audio_us && inspected->last_audio_us >= inspected->second_audio_us &&
          inspected->last_audio_us < inspected->duration_us && inspected->video_frames >= 2 &&
          inspected->first_video_us >= 0 && inspected->second_video_us > inspected->first_video_us &&
          inspected->last_video_us >= inspected->second_video_us && inspected->last_video_us < inspected->duration_us &&
          inspected->duration_us > 0 && inspected->duration_us <= Impl::maximum_us,
          MonitorMediaInspectFailure::input);
      self.audio_stream = -1; bool video = false;
      for (unsigned n = 0; n < self.format->nb_streams; ++n) {
        const auto* p = self.format->streams[n]->codecpar;
        if (self.audio_stream < 0 && p->codec_type == AVMEDIA_TYPE_AUDIO && p->codec_id == AV_CODEC_ID_AAC &&
            p->sample_rate == 16000 && p->ch_layout.nb_channels == 1) self.audio_stream = n;
        else if (!video && p->codec_type == AVMEDIA_TYPE_VIDEO && p->codec_id == AV_CODEC_ID_VP8 &&
            p->width == MonitorDecodedVideo::width && p->height == MonitorDecodedVideo::height) video = true;
        else throw Invalid{MonitorMediaInspectFailure::container};
      }
      Require(video && self.audio_stream >= 0);
    } else Require(avformat_index_get_entries_count(self.format->streams[0]) > 0 &&
        static_cast<std::uint64_t>(avformat_index_get_entries_count(self.format->streams[0])) <=
            MonitorInspectionAudioPackets(self.memo));
    const auto* stream = self.format->streams[self.audio_stream];
    const auto* parameters = stream->codecpar;
    Require(parameters->codec_type == AVMEDIA_TYPE_AUDIO && parameters->codec_id == AV_CODEC_ID_AAC &&
        parameters->sample_rate == self.rate && parameters->ch_layout.nb_channels == 1 &&
        stream->time_base.num > 0 && stream->time_base.den > 0 &&
        (self.video || self.memo || stream->duration > 0) &&
        (!self.memo || (stream->time_base.num == 1 && stream->time_base.den == self.rate)));
    std::int64_t duration = 0;
    if (self.video) {
      const auto first = av_rescale_q(inspected->first_audio_us, AVRational{1, 1000000}, AVRational{1, 16000});
      Require(first >= 0 && inspected->audio_frames <= self.MaximumSamples() &&
          static_cast<std::uint64_t>(first) <= self.MaximumSamples() - inspected->audio_frames);
      self.origin_sample = first; self.target_sample = first;
      duration = av_rescale_q_rnd(first + inspected->audio_frames, AVRational{1, 16000},
          AVRational{1, 1000000}, AV_ROUND_UP);
      Require(duration <= inspected->duration_us);
    } else if (self.memo) {
      duration = av_rescale_q(self.memo_end_sample, AVRational{1, self.rate}, AVRational{1, 1000000});
    } else duration = av_rescale_q(stream->duration, stream->time_base, AVRational{1, 1000000});
    Require(duration > 0 && duration <= Impl::maximum_us);
    self.OpenCodec(*stream);
    self.frame = av_frame_alloc(); self.packet = av_packet_alloc();
    Require(self.frame && self.packet, MonitorMediaInspectFailure::allocation);
    Active(self.cancelled);
    self.state.ready = true; self.state.duration_us = duration; self.state.revision = 1;
    return true;
  } catch (const Invalid& error) { self.Fail(error.reason); }
    catch (const std::bad_alloc&) { self.Fail(MonitorMediaInspectFailure::allocation); }
    catch (...) { self.Fail(MonitorMediaInspectFailure::codec); }
  return false;
}

std::optional<MonitorDecodedAudio> MonitorAudioDecoder::Next() noexcept {
  auto& self = *impl_;
  try {
    self.Current();
    if (self.state.eof) return std::nullopt;
    for (;;) {
      self.Current();
      const int status = avcodec_receive_frame(self.decoder, self.frame);
      if (status == AVERROR_EOF) {
        Require(self.flushing && !self.reader->external_requested);
        self.state.eof = true;
        return std::nullopt;
      }
      if (status >= 0) {
        auto& frame = *self.frame;
        Require(!frame.decode_error_flags && frame.best_effort_timestamp != AV_NOPTS_VALUE &&
            self.decoder->profile == AV_PROFILE_AAC_LOW && frame.sample_rate == self.rate &&
            frame.ch_layout.nb_channels == 1 && frame.nb_samples > 0 && frame.nb_samples <= 1024 &&
            frame.format == AV_SAMPLE_FMT_FLTP && frame.extended_data && frame.extended_data[0],
            MonitorMediaInspectFailure::codec);
        const auto first = av_rescale_q(frame.best_effort_timestamp, self.format->streams[self.audio_stream]->time_base,
                                        AVRational{1, self.rate});
        auto count = static_cast<std::uint64_t>(frame.nb_samples);
        if (self.memo && first == -1024 && self.previous_sample == -1 && count == 1024) {
          self.previous_sample = first;
          av_frame_unref(self.frame);
          continue;
        }
        if (self.memo) {
          Require(first >= 0 && first < self.memo_end_sample);
          count = std::min(count, static_cast<std::uint64_t>(self.memo_end_sample - first));
        }
        Require(first >= 0 && first > self.previous_sample &&
            static_cast<std::uint64_t>(first) <= self.MaximumSamples() - count &&
            self.decoded_samples <= self.MaximumSamples() - count);
        self.previous_sample = first; self.decoded_samples += count;
        const auto* samples = reinterpret_cast<const float*>(frame.extended_data[0]);
        Require(std::all_of(samples, samples + count, [](float value) { return std::isfinite(value); }),
                MonitorMediaInspectFailure::codec);
        if (!self.conversion) {
          AVChannelLayout mono = AV_CHANNEL_LAYOUT_MONO;
          Require(swr_alloc_set_opts2(&self.conversion, &mono, AV_SAMPLE_FMT_S16, self.rate,
              &frame.ch_layout, static_cast<AVSampleFormat>(frame.format), self.rate, 0, nullptr) >= 0 &&
              self.conversion && swr_init(self.conversion) >= 0, MonitorMediaInspectFailure::codec);
        }
        MonitorDecodedAudio block;
        block.pcm = {static_cast<std::uint32_t>(self.rate), 1, static_cast<std::size_t>(count), {}};
        block.pcm.samples.resize(block.pcm.frames);
        std::uint8_t* output[] = {reinterpret_cast<std::uint8_t*>(block.pcm.samples.data())};
        const std::uint8_t* input[] = {frame.extended_data[0]};
        const int valid = static_cast<int>(count);
        Require(swr_convert(self.conversion, output, valid, input, valid) == valid &&
            swr_get_delay(self.conversion, self.rate) == 0, MonitorMediaInspectFailure::codec);
        av_frame_unref(self.frame);
        const auto skip = self.target_sample > first ? std::min<std::int64_t>(count, self.target_sample - first) : 0;
        if (skip == static_cast<std::int64_t>(count)) continue;
        block.pcm.samples.erase(block.pcm.samples.begin(), block.pcm.samples.begin() + skip);
        block.pcm.frames = block.pcm.samples.size();
        block.first_sample = first + skip; block.revision = self.state.revision;
        self.Current();
        return block;
      }
      Require(status == AVERROR(EAGAIN) && !self.flushing, MonitorMediaInspectFailure::codec);
      const int read = av_read_frame(self.format, self.packet);
      if (read == AVERROR_EOF) {
        Require(avcodec_send_packet(self.decoder, nullptr) >= 0, MonitorMediaInspectFailure::codec);
        self.flushing = true;
      } else {
        Require(read >= 0 && self.packet->stream_index >= 0 &&
            self.packet->stream_index < (self.video ? 2 : 1) && self.packet->size > 0 &&
            static_cast<std::uint64_t>(self.packet->size) <= (self.packet->stream_index == self.audio_stream ?
                MonitorContainerBudget::max_audio_packet : MonitorContainerBudget::max_video_packet),
            MonitorMediaInspectFailure::codec);
        if (self.packet->stream_index != self.audio_stream) { av_packet_unref(self.packet); continue; }
        Require(avcodec_send_packet(self.decoder, self.packet) >= 0, MonitorMediaInspectFailure::codec);
        av_packet_unref(self.packet);
      }
    }
  } catch (const Invalid& error) { self.Fail(error.reason); }
    catch (const std::bad_alloc&) { self.Fail(MonitorMediaInspectFailure::allocation); }
    catch (...) { self.Fail(MonitorMediaInspectFailure::codec); }
  return std::nullopt;
}

bool MonitorAudioDecoder::Seek(std::int64_t position_us) noexcept {
  auto& self = *impl_;
  try {
    self.Current();
    Require(position_us >= 0 && position_us <= self.state.duration_us &&
        self.state.revision != std::numeric_limits<std::uint64_t>::max(), MonitorMediaInspectFailure::input);
    // MOV's own edit-list seeking (mov.c:4484) reads one second before the
    // target to restore AAC overlap history. Preserve negative priming packets
    // at the start: mov_seek_stream clamps to its first real index entry. A
    // zero clamp skips that packet and corrupts the beginning on replay.
    if (self.video) {
      // Matroska's CodecDelay is the native AAC-LC1024-sample overlap; MOV's
      // one-second edit-list preroll does not apply. Retain the shared origin.
      const auto before = position_us - 1024LL * 1000000 / 16000;
      Require(avformat_seek_file(self.format, -1, std::numeric_limits<std::int64_t>::min(),
          before, before, AVSEEK_FLAG_BACKWARD) >= 0, MonitorMediaInspectFailure::codec);
    } else {
      const auto before = position_us - 1000000;
      const auto timebase = self.format->streams[0]->time_base;
      const auto anchor = av_rescale_q(before, AVRational{1, 1000000}, timebase);
      Require(avformat_seek_file(self.format, 0, std::numeric_limits<std::int64_t>::min(),
          anchor, anchor, 0) >= 0, MonitorMediaInspectFailure::codec);
    }
    av_packet_unref(self.packet); av_frame_unref(self.frame); swr_free(&self.conversion);
    if (self.memo) {
      // AAC flush clears overlap but retains the perceptual-noise seed.
      // A new decoder and the demuxer's preroll reconstruct memo replay from
      // the same pinned file and the same starting state.
      avcodec_free_context(&self.decoder);
      self.OpenCodec(*self.format->streams[self.audio_stream]);
    } else avcodec_flush_buffers(self.decoder);
    self.target_sample = std::max<std::int64_t>(self.origin_sample,
        av_rescale_q_rnd(position_us, AVRational{1, 1000000}, AVRational{1, self.rate}, AV_ROUND_UP));
    self.previous_sample = -1; self.decoded_samples = 0; self.flushing = false;
    self.Current();
    self.state.eof = position_us == self.state.duration_us;
    ++self.state.revision;
    return true;
  } catch (const Invalid& error) { self.Fail(error.reason); }
    catch (...) { self.Fail(MonitorMediaInspectFailure::codec); }
  return false;
}

MonitorAudioDecodeState MonitorAudioDecoder::State() const noexcept { return impl_->state; }

MonitorRecordingFile::Closed MonitorAudioDecoder::Close() noexcept {
  auto& self = *impl_;
  if (self.retired) return self.closed;
  self.retired = true; self.state.ready = false;
  try {
    if (self.reader && self.state.failure == MonitorMediaInspectFailure::none && !self.cancelled.load()) {
      Require(Digest(*self.reader) == self.input.sha256, MonitorMediaInspectFailure::input);
    }
  } catch (const Invalid& error) { self.Fail(error.reason); }
    catch (...) { self.Fail(MonitorMediaInspectFailure::io); }
  self.Cleanup();
  if (self.cancelled.load()) self.Fail(MonitorMediaInspectFailure::interrupted);
  self.closed = self.reader ? self.reader->file.Finish(self.state.failure == MonitorMediaInspectFailure::none) :
                             MonitorRecordingFile::Closed{true, false, 0};
  if (!self.closed.released) self.Fail(MonitorMediaInspectFailure::io);
  return self.closed;
}

// Shares only read-only confinement with inspection. No renderer, playback
// permission, capture source or outgoing file authority belongs to this reader.
struct MonitorVideoDecoder::Impl {
  const std::atomic<bool>& cancelled;
  MonitorMediaInspectionCalls calls;
  MonitorMediaInput input;
  std::unique_ptr<Reader> reader;
  AVFormatContext* format = nullptr;
  AVCodecContext* decoder = nullptr;
  AVFrame *frame = nullptr, *rgba = nullptr;
  AVPacket* packet = nullptr;
  SwsContext* scaler = nullptr;
  MonitorVideoDecodeState state;
  MonitorRecordingFile::Closed closed{};
  bool attempted = false, retired = false, flushing = false;
  int stream = -1;
  std::int64_t target_us = 0, previous_us = -1;

  Impl(const std::atomic<bool>& stop, MonitorMediaInspectionCalls value)
      : cancelled(stop), calls(std::move(value)) {}
  void Current() {
    Active(cancelled);
    Require(!retired && state.ready && state.failure == MonitorMediaInspectFailure::none,
            MonitorMediaInspectFailure::input);
    std::uint8_t extra;
    // Demuxers/decoders may already hold the next frame. Recheck the original
    // authority even when publishing it requires no further payload read.
    Require(reader && !reader->external_requested && reader->file.ReadAt(input.bytes, &extra, 0) == 0,
            MonitorMediaInspectFailure::io);
    Active(cancelled);
  }
  void Fail(MonitorMediaInspectFailure reason) noexcept {
    if (state.failure == MonitorMediaInspectFailure::none) state.failure = reason;
    state.ready = false; state.eof = false;
  }
  void Cleanup() noexcept {
    sws_freeContext(scaler); scaler = nullptr;
    avcodec_free_context(&decoder);
    av_frame_free(&frame); av_frame_free(&rgba); av_packet_free(&packet);
    avformat_close_input(&format);
    if (reader) reader->CloseIo();
  }
};

MonitorVideoDecoder::MonitorVideoDecoder(const std::atomic<bool>& cancelled,
    MonitorMediaInspectionCalls calls) : impl_(std::make_unique<Impl>(cancelled, std::move(calls))) {}
MonitorVideoDecoder::~MonitorVideoDecoder() { Close(); }

bool MonitorVideoDecoder::Open(const MonitorMediaInput& input,
    const MonitorMediaInspected& inspected) noexcept {
  auto& self = *impl_;
  try {
    Active(self.cancelled);
    Require(!self.attempted && !self.retired, MonitorMediaInspectFailure::input);
    self.attempted = true;
    Require(input.file.container == MonitorRecordingContainer::audio_video_matroska && input.bytes &&
        input.bytes <= input.file.byte_budget && input.bytes <= MonitorRecordingFile::max_bytes &&
        input.sha256.size() == 64 && input.sha256.find_first_not_of("0123456789abcdef") == std::string::npos &&
        inspected.valid && inspected.failure == MonitorMediaInspectFailure::none &&
        inspected.file.released && inspected.file.valid && inspected.file.bytes == input.bytes &&
        inspected.sha256 == input.sha256 && inspected.video_frames >= 2 && inspected.audio_frames > 0 &&
        inspected.sample_rate == 16000 && inspected.channels == 1 &&
        inspected.first_video_us >= 0 && inspected.second_video_us > inspected.first_video_us &&
        inspected.last_video_us >= inspected.second_video_us && inspected.last_video_us < inspected.duration_us &&
        inspected.duration_us > 0 && inspected.duration_us <= MonitorMediaWriter::max_duration_ns / 1000,
        MonitorMediaInspectFailure::input);
    Require(MonitorRecordingRuntimeAllowed(), MonitorMediaInspectFailure::library);
    Require(self.calls.protect_memory && self.calls.protect_memory(2, false), MonitorMediaInspectFailure::memory);
    const auto budget = MonitorInspectionMemoryBudget(2);
    Require(budget.has_value() && budget->allocation <= std::numeric_limits<std::size_t>::max() &&
        budget->allocation <= std::numeric_limits<unsigned>::max(), MonitorMediaInspectFailure::memory);
    av_max_alloc(static_cast<std::size_t>(budget->allocation));
    self.input = input;
    self.reader = std::make_unique<Reader>(input, self.cancelled, std::move(self.calls.file));
    auto& reader = *self.reader;
    Require(reader.file.Prepare(input.file.requested_path), MonitorMediaInspectFailure::io);
    std::uint8_t extra;
    Require(reader.file.ReadAt(input.bytes, &extra, 1) == 0 && Digest(reader) == input.sha256,
            MonitorMediaInspectFailure::input);
    reader.OpenIo();
    self.format = avformat_alloc_context();
    Require(self.format != nullptr, MonitorMediaInspectFailure::allocation);
    self.format->pb = reader.io;
    self.format->opaque = &reader;
    self.format->flags |= AVFMT_FLAG_CUSTOM_IO;
    self.format->max_streams = 2;
    self.format->max_index_size = static_cast<unsigned>(budget->allocation);
    self.format->interrupt_callback = {[](void* value) {
      return static_cast<const std::atomic<bool>*>(value)->load() ? 1 : 0;
    }, const_cast<std::atomic<bool>*>(&self.cancelled)};
    self.format->io_open = [](AVFormatContext* context, AVIOContext** output, const char*, int, AVDictionary**) {
      static_cast<Reader*>(context->opaque)->external_requested = true;
      if (output) *output = nullptr;
      return AVERROR(EACCES);
    };
    Require(avformat_open_input(&self.format, nullptr, av_find_input_format("matroska"), nullptr) >= 0);
    Require(self.format->nb_streams == 2 && !self.format->nb_chapters);
    bool audio = false;
    for (unsigned n = 0; n < self.format->nb_streams; ++n) {
      const auto* stream = self.format->streams[n];
      const auto* parameters = stream->codecpar;
      Require(stream->time_base.num > 0 && stream->time_base.den > 0);
      if (!audio && parameters->codec_id == AV_CODEC_ID_AAC && parameters->codec_type == AVMEDIA_TYPE_AUDIO &&
          parameters->sample_rate == 16000 && parameters->ch_layout.nb_channels == 1) audio = true;
      else if (self.stream < 0 && parameters->codec_id == AV_CODEC_ID_VP8 && parameters->codec_type == AVMEDIA_TYPE_VIDEO &&
               parameters->width == MonitorDecodedVideo::width && parameters->height == MonitorDecodedVideo::height) self.stream = n;
      else throw Invalid{MonitorMediaInspectFailure::container};
    }
    Require(audio && self.stream >= 0);
    self.decoder = avcodec_alloc_context3(avcodec_find_decoder(AV_CODEC_ID_VP8));
    Require(self.decoder != nullptr, MonitorMediaInspectFailure::allocation);
    Require(avcodec_parameters_to_context(self.decoder, self.format->streams[self.stream]->codecpar) >= 0);
    self.decoder->thread_count = 1;
    self.decoder->max_pixels = MonitorDecodedVideo::width * MonitorDecodedVideo::height;
    self.decoder->pkt_timebase = self.format->streams[self.stream]->time_base;
    Require(avcodec_open2(self.decoder, self.decoder->codec, nullptr) >= 0, MonitorMediaInspectFailure::codec);
    self.frame = av_frame_alloc(); self.rgba = av_frame_alloc(); self.packet = av_packet_alloc();
    self.scaler = sws_alloc_context();
    Require(self.frame && self.rgba && self.packet && self.scaler, MonitorMediaInspectFailure::allocation);
    self.scaler->threads = 1;
    self.rgba->format = AV_PIX_FMT_RGBA;
    self.rgba->width = MonitorDecodedVideo::width; self.rgba->height = MonitorDecodedVideo::height;
    // Fixed native canvas, with libavutil's default alignment/padding. Only
    // visible pixels are copied into the independently owned output below.
    Require(av_frame_get_buffer(self.rgba, 0) >= 0, MonitorMediaInspectFailure::allocation);
    Active(self.cancelled);
    self.state.ready = true; self.state.duration_us = inspected.duration_us; self.state.revision = 1;
    return true;
  } catch (const Invalid& error) { self.Fail(error.reason); }
    catch (const std::bad_alloc&) { self.Fail(MonitorMediaInspectFailure::allocation); }
    catch (...) { self.Fail(MonitorMediaInspectFailure::codec); }
  return false;
}

std::optional<MonitorDecodedVideo> MonitorVideoDecoder::Next() noexcept {
  auto& self = *impl_;
  try {
    self.Current();
    if (self.state.eof) return std::nullopt;
    for (;;) {
      self.Current();
      int status = avcodec_receive_frame(self.decoder, self.frame);
      if (status >= 0) {
        Require(!self.frame->decode_error_flags && self.frame->best_effort_timestamp != AV_NOPTS_VALUE &&
            self.frame->width == MonitorDecodedVideo::width && self.frame->height == MonitorDecodedVideo::height &&
            self.frame->format == AV_PIX_FMT_YUV420P && self.frame->duration > 0, MonitorMediaInspectFailure::codec);
        const auto timebase = self.format->streams[self.stream]->time_base;
        const auto us = av_rescale_q(self.frame->best_effort_timestamp, timebase, AVRational{1, 1000000});
        const auto duration = av_rescale_q(self.frame->duration, timebase, AVRational{1, 1000000});
        Require(us >= 0 && us > self.previous_us && duration > 0 && duration <= self.state.duration_us &&
            us <= self.state.duration_us - duration);
        self.previous_us = us;
        if (us < self.target_us) { av_frame_unref(self.frame); continue; }
        Require(av_frame_make_writable(self.rgba) >= 0 && sws_scale_frame(self.scaler, self.rgba, self.frame) >= 0,
                MonitorMediaInspectFailure::codec);
        Require(self.rgba->linesize[0] >= MonitorDecodedVideo::width * 4);
        MonitorDecodedVideo result;
        result.presentation_us = us; result.duration_us = duration; result.revision = self.state.revision;
        result.rgba.resize(MonitorDecodedVideo::rgba_bytes);
        for (std::size_t row = 0; row < MonitorDecodedVideo::height; ++row) {
          std::memcpy(result.rgba.data() + row * MonitorDecodedVideo::width * 4,
              self.rgba->data[0] + row * self.rgba->linesize[0], MonitorDecodedVideo::width * 4);
        }
        av_frame_unref(self.frame);
        self.Current();
        return result;
      }
      if (status == AVERROR_EOF) {
        Require(self.flushing); self.state.eof = true; return std::nullopt;
      }
      Require(status == AVERROR(EAGAIN) && !self.flushing, MonitorMediaInspectFailure::codec);
      for (;;) {
        self.Current(); status = av_read_frame(self.format, self.packet);
        if (status == AVERROR_EOF) {
          Require(avcodec_send_packet(self.decoder, nullptr) >= 0);
          self.flushing = true; break;
        }
        Require(status >= 0 && self.packet->stream_index >= 0 && self.packet->stream_index < 2 && self.packet->size > 0 &&
            static_cast<std::uint64_t>(self.packet->size) <= (self.packet->stream_index == self.stream ?
                MonitorContainerBudget::max_video_packet : MonitorContainerBudget::max_audio_packet));
        if (self.packet->stream_index == self.stream) {
          const int sent = avcodec_send_packet(self.decoder, self.packet); av_packet_unref(self.packet);
          Require(sent >= 0, MonitorMediaInspectFailure::codec); break;
        }
        av_packet_unref(self.packet);
      }
    }
  } catch (const Invalid& error) { self.Fail(error.reason); }
    catch (const std::bad_alloc&) { self.Fail(MonitorMediaInspectFailure::allocation); }
    catch (...) { self.Fail(MonitorMediaInspectFailure::codec); }
  return std::nullopt;
}

bool MonitorVideoDecoder::Seek(std::int64_t position_us) noexcept {
  auto& self = *impl_;
  try {
    self.Current();
    Require(position_us >= 0 && position_us <= self.state.duration_us &&
        self.state.revision != std::numeric_limits<std::uint64_t>::max(), MonitorMediaInspectFailure::input);
    if (position_us == self.state.duration_us) {
      ++self.state.revision; self.state.eof = true; self.target_us = position_us; return true;
    }
    const auto timestamp = av_rescale_q(position_us, AVRational{1, 1000000}, self.format->streams[self.stream]->time_base);
    Require(avformat_seek_file(self.format, self.stream, std::numeric_limits<std::int64_t>::min(), timestamp, timestamp,
        AVSEEK_FLAG_BACKWARD) >= 0);
    avcodec_flush_buffers(self.decoder);
    av_packet_unref(self.packet); av_frame_unref(self.frame);
    self.flushing = false; self.previous_us = -1; self.target_us = position_us;
    ++self.state.revision; self.state.eof = false;
    self.Current(); return true;
  } catch (const Invalid& error) { self.Fail(error.reason); }
    catch (...) { self.Fail(MonitorMediaInspectFailure::codec); }
  return false;
}

MonitorVideoDecodeState MonitorVideoDecoder::State() const noexcept { return impl_->state; }

MonitorRecordingFile::Closed MonitorVideoDecoder::Close() noexcept {
  auto& self = *impl_;
  if (self.retired) return self.closed;
  self.retired = true; self.state.ready = false;
  try {
    if (self.reader && self.state.failure == MonitorMediaInspectFailure::none && !self.cancelled.load()) {
      Require(Digest(*self.reader) == self.input.sha256, MonitorMediaInspectFailure::input);
    }
  } catch (const Invalid& error) { self.Fail(error.reason); }
    catch (...) { self.Fail(MonitorMediaInspectFailure::io); }
  self.Cleanup();
  if (self.cancelled.load()) self.Fail(MonitorMediaInspectFailure::interrupted);
  self.closed = self.reader ? self.reader->file.Finish(self.state.failure == MonitorMediaInspectFailure::none) :
                             MonitorRecordingFile::Closed{true, false, 0};
  if (!self.closed.released) self.Fail(MonitorMediaInspectFailure::io);
  return self.closed;
}

}  // namespace nonet
