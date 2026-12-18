#pragma once

#include <array>
#include <vector>

#include "fmp4_audio_admission.h"

namespace nonet::fmp4 {

struct AudioPrefix {
  std::uint64_t bytes;
  DurationPatch duration;

  void ApplyDuration(std::uint64_t offset, std::uint8_t* data,
                     std::size_t count) const {
    auto value = duration.value;
    for (auto index = duration.width; index > 0; --index) {
      const auto at = duration.offset + index - 1;
      if (at >= offset && at - offset < count)
        data[at - offset] = static_cast<std::uint8_t>(value);
      value >>= 8;
    }
  }
};

namespace audio_recovery {
struct Header {
  std::array<std::uint8_t, 16> data{};
  std::uint64_t size = 0;
  std::size_t width = 8;
  std::uint32_t kind = 0;
};

// A valid header may describe bytes beyond the closed file. A short header
// has no size and is admissible only as the last uncommitted write.
template <class Read>
std::optional<Header> ReadHeader(const Read& read, std::uint64_t at,
                                 std::uint64_t bytes) {
  Header header;
  if (bytes - at < 8) return header;
  if (!read(at, header.data.data(), 8)) return {};
  const Bytes view{header.data.data(), header.data.size()};
  header.kind = *view.U32(4);
  if (!header.kind) return {};
  header.size = *view.U32(0);
  if (header.size == 1) {
    header.width = 16;
    if (bytes - at < 16) {
      header.size = 0;
      return header;
    }
    if (!read(at + 8, header.data.data() + 8, 8)) return {};
    header.size = *view.U64(8);
  }
  if (header.size < header.width) return {};
  return header;
}
}  // namespace audio_recovery

// Read only the metadata that the original Windows writer had to validate.
// The caller owns the closed source, confirms its digest and inspects the
// resulting virtual stream with the native AAC reader before publication.
template <class Read>
std::optional<AudioPrefix> InspectInterruptedAudio(
    std::uint64_t source_bytes, std::uint64_t budget, const Read& read) {
  const auto max_metadata = AudioAdmission::max_metadata_bytes;
  if (!source_bytes || source_bytes > budget ||
      budget > AudioAdmission::max_bytes)
    return {};
  AudioAdmission admission(budget, max_metadata);
  std::vector<std::uint8_t> metadata;
  std::uint64_t offset = 0;
  for (;;) {
    const auto box = audio_recovery::ReadHeader(read, offset, source_bytes);
    if (!box || !box->size || box->size > source_bytes - offset ||
        box->size > max_metadata)
      return {};
    const auto next = offset + box->size;
    if (box->kind == Tag('m', 'o', 'o', 'v')) {
      metadata.resize(static_cast<std::size_t>(box->size));
      if (!read(offset, metadata.data(), metadata.size()) ||
          !admission.Initialize({metadata.data(), metadata.size()}, offset,
                                next))
        return {};
      offset = next;
      break;
    }
    if (box->kind != Tag('f', 't', 'y', 'p') &&
        box->kind != Tag('u', 'u', 'i', 'd') &&
        box->kind != Tag('p', 'd', 'i', 'n'))
      return {};
    offset = next;
  }
  while (offset < source_bytes) {
    const auto box = audio_recovery::ReadHeader(read, offset, source_bytes);
    if (!box) return {};
    if (!box->kind) break;
    if (box->size > max_metadata) return {};
    // The writer's optional index follows the final pair and has no samples.
    if (box->kind == Tag('m', 'f', 'r', 'a')) {
      if (box->size && box->size < source_bytes - offset) return {};
      break;
    }
    if (box->kind != Tag('m', 'o', 'o', 'f')) return {};
    if (!box->size || box->size > source_bytes - offset) break;
    metadata.resize(static_cast<std::size_t>(box->size));
    if (!read(offset, metadata.data(), metadata.size())) return {};
    const auto data_offset = offset + box->size;
    const auto body = audio_recovery::ReadHeader(read, data_offset, source_bytes);
    if (!body) return {};
    if (!body->kind) break;
    if (body->kind != Tag('m', 'd', 'a', 't')) return {};
    if (!body->size) break;
    const auto plan = admission.Reserve(
        {metadata.data(), metadata.size()}, {body->data.data(), body->width},
        offset);
    if (!plan) return {};
    if (plan->end > source_bytes) break;
    if (!admission.Commit(*plan, plan->end)) return {};
    offset = plan->end;
  }
  const auto repair = admission.InterruptedPatch();
  if (!repair || repair->offset > admission.end() ||
      repair->width > admission.end() - repair->offset)
    return {};
  return AudioPrefix{admission.end(), *repair};
}

}  // namespace nonet::fmp4
