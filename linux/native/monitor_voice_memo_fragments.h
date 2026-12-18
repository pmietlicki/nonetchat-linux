#ifndef NONET_LINUX_MONITOR_VOICE_MEMO_FRAGMENTS_H_
#define NONET_LINUX_MONITOR_VOICE_MEMO_FRAGMENTS_H_

#include "monitor_container_budget.h"
#include "native/fmp4_audio_admission.h"

#include <algorithm>
#include <array>
#include <initializer_list>
#include <vector>

namespace nonet {

struct MonitorVoiceMemoPrefix {
  std::uint64_t bytes = 0, ticks = 0, packets = 0;
};

namespace linux_memo_fragment {
using fmp4::At;
using fmp4::Bytes;
using fmp4::Tag;

inline std::optional<Bytes> Payload(Bytes parent, std::uint32_t kind) {
  std::optional<Bytes> result;
  for (std::size_t offset = 0; offset < parent.size;) {
    const auto box = At(parent, offset, parent.size);
    if (!box) return {};
    if (box->kind == kind) {
      if (result) return {};
      result = Bytes{parent.data + offset + box->header, box->size - box->header};
    }
    offset += box->size;
  }
  return result;
}

inline bool Only(Bytes parent, std::initializer_list<std::uint32_t> kinds) {
  for (std::size_t offset = 0; offset < parent.size;) {
    const auto box = At(parent, offset, parent.size);
    if (!box || std::find(kinds.begin(), kinds.end(), box->kind) == kinds.end())
      return false;
    offset += box->size;
  }
  return true;
}

inline std::optional<std::uint32_t> Track(Bytes bytes, std::uint64_t offset) {
  const auto init = fmp4::ParseInit(bytes, offset);
  if (!init || init->track_scale != 44100 || init->movie_scale != 44100)
    return {};
  const Bytes movie{bytes.data + 8, bytes.size - 8};
  if (bytes.U32(0) != bytes.size) return {};  // The pinned init has a compact header.
  const auto track = Payload(movie, Tag('t', 'r', 'a', 'k'));
  const auto defaults = Payload(movie, Tag('m', 'v', 'e', 'x'));
  if (!track || !defaults) return {};
  const auto trex = Payload(*defaults, Tag('t', 'r', 'e', 'x'));
  const auto edit = Payload(*track, Tag('e', 'd', 't', 's'));
  const auto media = Payload(*track, Tag('m', 'd', 'i', 'a'));
  if (!trex || trex->size != 24 || trex->U32(0) != 0 ||
      trex->U32(4) != init->track_id || trex->U32(8) != 1 ||
      trex->U32(12) != 0 || trex->U32(16) != 0 || trex->U32(20) != 0 ||
      !edit || !media)
    return {};
  // The delayed initialization keeps one unity-rate edit for the AAC priming.
  const auto elst = Payload(*edit, Tag('e', 'l', 's', 't'));
  if (!elst || elst->size != 20 || elst->U32(0) != 0 || elst->U32(4) != 1 ||
      elst->U32(8) != 0 || elst->U32(12) != 1024 || elst->U32(16) != 0x00010000)
    return {};
  const auto info = Payload(*media, Tag('m', 'i', 'n', 'f'));
  if (!info) return {};
  const auto references = Payload(*info, Tag('d', 'i', 'n', 'f'));
  const auto tables = Payload(*info, Tag('s', 't', 'b', 'l'));
  if (!references || !tables || !Only(*references, {Tag('d', 'r', 'e', 'f')}) ||
      !Only(*tables, {Tag('s', 't', 's', 'd'), Tag('s', 't', 't', 's'),
                      Tag('s', 't', 's', 'c'), Tag('s', 't', 's', 'z'), Tag('s', 't', 'c', 'o')}))
    return {};
  const auto dref = Payload(*references, Tag('d', 'r', 'e', 'f'));
  if (!dref || dref->size != 20 || dref->U32(0) != 0 || dref->U32(4) != 1 ||
      dref->U32(8) != 12 || dref->U32(12) != Tag('u', 'r', 'l', ' ') ||
      dref->U32(16) != 1)
    return {};
  // Only fragments may supply samples. A parallel ordinary index is refused.
  for (const auto kind : {Tag('s', 't', 't', 's'), Tag('s', 't', 's', 'c'),
                          Tag('s', 't', 'c', 'o'), Tag('s', 't', 's', 'z')}) {
    const auto table = Payload(*tables, kind);
    const auto expected = kind == Tag('s', 't', 's', 'z') ? 12u : 8u;
    if (!table || table->size != expected || table->U32(0) != 0 ||
        table->U32(4) != 0 || (expected == 12 && table->U32(8) != 0))
      return {};
  }
  const auto description = Payload(*tables, Tag('s', 't', 's', 'd'));
  if (!description || description->U32(0) != 0 || description->U32(4) != 1 ||
      description->U32(8) != description->size - 8 ||
      description->U32(12) != Tag('m', 'p', '4', 'a') ||
      !description->Range(22, 22) ||
      description->data[22] != 0 || description->data[23] != 1 ||
      description->U32(32) != 0x00010010 ||
      description->U32(40) != (44100u << 16))
    return {};
  return init->track_id;
}

struct Fragment {
  std::uint64_t ticks = 0, payload = 0, packets = 0, data_offset = 0;
  bool short_tail = false;
};

inline std::optional<Fragment> Run(Bytes bytes, std::uint32_t track,
    std::uint64_t sequence, std::uint64_t ticks) {
  if (bytes.U32(0) != bytes.size) return {};
  const Bytes movie{bytes.data + 8, bytes.size - 8};
  const auto sequence_box = Payload(movie, Tag('m', 'f', 'h', 'd'));
  const auto fragment = Payload(movie, Tag('t', 'r', 'a', 'f'));
  if (!Only(movie, {Tag('m', 'f', 'h', 'd'), Tag('t', 'r', 'a', 'f')}) ||
      !fragment || !Only(*fragment, {Tag('t', 'f', 'h', 'd'), Tag('t', 'f', 'd', 't'),
                                     Tag('t', 'r', 'u', 'n')}))
    return {};
  if (!sequence_box || sequence_box->size != 8 || sequence_box->U32(0) != 0 ||
      sequence_box->U32(4) != sequence)
    return {};
  const auto tfhd = Payload(*fragment, Tag('t', 'f', 'h', 'd'));
  const auto tfdt = Payload(*fragment, Tag('t', 'f', 'd', 't'));
  const auto trun = Payload(*fragment, Tag('t', 'r', 'u', 'n'));
  if (!tfhd || tfhd->size != 20 || tfhd->U32(0) != 0x00020038 ||
      tfhd->U32(4) != track || tfhd->U32(16) != 0x02000000 ||
      !tfdt || tfdt->size != 12 || tfdt->U32(0) != 0x01000000 ||
      tfdt->U64(4) != ticks || !trun || trun->size < 12)
    return {};
  const auto flags = *trun->U32(0), count = *trun->U32(4);
  const auto default_duration = *tfhd->U32(8), default_size = *tfhd->U32(12);
  const bool duration_present = flags == 0x00000301;
  const auto width = duration_present ? 8u : 4u;
  if ((!duration_present && flags != 0x00000201) || !count ||
      count > 44100 / 1024 || trun->size != 12 + count * width ||
      !default_duration || default_duration > 1024 ||
      !default_size || default_size > MonitorContainerBudget::max_audio_packet)
    return {};
  Fragment out;
  out.packets = count;
  out.data_offset = *trun->U32(8);
  for (std::uint32_t i = 0; i < count; ++i) {
    const auto at = 12 + i * width;
    const auto duration = duration_present ? *trun->U32(at) : default_duration;
    const auto size = *trun->U32(at + (duration_present ? 4 : 0));
    if (!size || size > MonitorContainerBudget::max_audio_packet ||
        !duration || duration > 1024 || (duration < 1024 && i + 1 != count))
      return {};
    out.short_tail = duration < 1024;
    out.ticks += duration;
    out.payload += size;
  }
  return out;
}

struct Header {
  std::uint64_t size = 0;
  std::uint32_t kind = 0;
  std::size_t width = 8;
};

template <class Read>
std::optional<Header> ReadHeader(const Read& read, std::uint64_t at, std::uint64_t length) {
  if (at > length) return {};
  Header header;
  if (length - at < 8) return header;
  std::array<std::uint8_t, 16> data{};
  if (!read(at, data.data(), 8)) return {};
  const Bytes bytes{data.data(), data.size()};
  header.kind = *bytes.U32(4);
  header.size = *bytes.U32(0);
  if (!header.kind) return {};
  if (header.size == 1) {
    header.width = 16;
    if (length - at < 16) { header.size = 0; return header; }
    if (!read(at + 8, data.data() + 8, 8)) return {};
    header.size = *bytes.U64(8);
  }
  if (header.size < header.width) return {};
  return header;
}
}  // namespace linux_memo_fragment

// The caller supplies one pinned, authenticated file. Admit only complete
// pairs of the local FFmpeg profile. The native AAC decode remains separate.
template <class Read>
std::optional<MonitorVoiceMemoPrefix> ScanMonitorVoiceMemo(
    std::uint64_t length, const Read& read) {
  using namespace linux_memo_fragment;
  if (!length || length > fmp4::AudioAdmission::max_bytes) return {};
  const auto max_metadata = MonitorContainerBudget::max_audio_packet;
  const auto header = ReadHeader(read, 0, length);
  if (!header || header->kind != Tag('f', 't', 'y', 'p') || header->size < 16 ||
      header->size > length || header->size > max_metadata || header->width != 8)
    return {};
  std::uint8_t brand[4];
  if (!read(8, brand, sizeof(brand)) || Bytes{brand, sizeof(brand)}.U32(0) != Tag('M', '4', 'A', ' '))
    return {};
  const auto initialization = ReadHeader(read, header->size, length);
  if (!initialization || initialization->kind != Tag('m', 'o', 'o', 'v') ||
      !initialization->size || initialization->size > length - header->size ||
      initialization->size > max_metadata)
    return {};
  std::vector<std::uint8_t> metadata(static_cast<std::size_t>(initialization->size));
  if (!read(header->size, metadata.data(), metadata.size())) return {};
  const auto track = Track({metadata.data(), metadata.size()}, header->size);
  if (!track) return {};

  constexpr std::uint64_t max_ticks = 18ULL * 60 * 60 * 44100 + 1024;
  MonitorVoiceMemoPrefix out{header->size + initialization->size, 0, 0};
  bool final_pair = false;
  std::uint64_t sequence = 1;
  while (out.bytes < length) {
    const auto meta = ReadHeader(read, out.bytes, length);
    if (!meta || final_pair) return {};
    if (!meta->kind) break;
    if (meta->kind != Tag('m', 'o', 'o', 'f') || meta->size > max_metadata) return {};
    if (!meta->size || meta->size > length - out.bytes) break;
    metadata.resize(static_cast<std::size_t>(meta->size));
    if (!read(out.bytes, metadata.data(), metadata.size())) return {};
    const auto buffer = Run({metadata.data(), metadata.size()}, *track, sequence, out.ticks);
    if (!buffer || buffer->ticks > max_ticks - out.ticks) return {};
    const auto media_at = out.bytes + meta->size;
    const auto media = ReadHeader(read, media_at, length);
    if (!media) return {};
    if (!media->kind) break;
    if (media->kind != Tag('m', 'd', 'a', 't')) return {};
    if (!media->size) break;
    if (buffer->payload != media->size - media->width ||
        buffer->data_offset != meta->size + media->width)
      return {};
    if (media->size > length - media_at) break;

    out.bytes = media_at + media->size;
    out.ticks += buffer->ticks;
    out.packets += buffer->packets;
    final_pair = buffer->short_tail || buffer->packets < 44100 / 1024;
    ++sequence;
  }
  if (out.packets < 2 || out.ticks <= 1024) return {};
  return out;
}
}  // namespace nonet
#endif
