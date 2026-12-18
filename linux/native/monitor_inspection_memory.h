#ifndef NONET_LINUX_MONITOR_INSPECTION_MEMORY_H_
#define NONET_LINUX_MONITOR_INSPECTION_MEMORY_H_

#include "native/local_pcm_queue.h"
#include "monitor_media_writer.h"
extern "C" {
#include <libavformat/avformat.h>
}
#include <sys/resource.h>
#include <unistd.h>
#include <algorithm>
#include <cstdint>
#include <fstream>
#include <limits>
#include <optional>

namespace nonet {

// Helper-only fixed profile. The existing Pixel Recorder presentation maximum
// and our native AAC-LC 16k/1024 profile bound the packet tables, including the
// encoder's single priming packet. Never derive an allocation from file bytes.
struct MonitorInspectionBudget {
  std::uint64_t allocation, cumulative;
};
inline constexpr std::uint64_t MonitorInspectionAudioPackets(bool voice_memo = false) noexcept {
  const auto rate = voice_memo ? 44100 : 16000;
  return (MonitorMediaWriter::max_duration_ns / 1000000000 * rate + 1023) / 1024 + 1;
}
inline constexpr std::uint64_t MonitorInspectionFastGrowth(std::uint64_t bytes) noexcept {
  // Pinned FFmpeg 9.0.2 libavutil/mem.c:497-513, av_fast_realloc.
  return bytes + bytes / 16 + 32;
}
inline std::optional<MonitorInspectionBudget> MonitorInspectionMemoryBudget(
    unsigned decoders, bool voice_memo = false) noexcept {
  if (voice_memo && decoders != 1) return {};
  if (decoders == 2) return MonitorInspectionBudget{
      LocalPcmQueue::max_bytes, 3ULL * LocalPcmQueue::max_bytes};
  if (decoders != 1) return {};
  const auto n = MonitorInspectionAudioPackets(voice_memo);
  const auto index = n * sizeof(AVIndexEntry);
  // isom.h: MOVTimeToSample has count/duration/offset (three 32-bit fields).
  // mov.c:4190-4203,4237-4253 doubles rebuilt tables; 4374-4674 retains
  // originals during edit-list correction. Include the prior realloc copy.
  const auto timing = n * (3 * sizeof(std::uint32_t));
  const auto indices = 2 * index + MonitorInspectionFastGrowth(2 * index);
  const auto timings = MonitorInspectionFastGrowth(timing) + timing +
      MonitorInspectionFastGrowth(2 * timing);
  // Validated stsz, stco/co64, stsc and stts; no video/encryption tables.
  const auto sizes = n * sizeof(std::uint32_t), chunks = n * sizeof(std::int64_t);
  const auto chunk_samples = n * (3 * sizeof(std::int32_t));
  const auto timing_raw = n * (2 * sizeof(std::uint32_t));
  const auto timing_growth = timing_raw + MonitorInspectionFastGrowth(2 * timing_raw);
  // movenc.c:4133-4235: optional empty edit, then exactly one media edit.
  // MOVElst includes its alignment padding; MOVIndexRange is two int fields.
  const auto edits = 2 * (2 * sizeof(std::int64_t) + sizeof(float) + sizeof(std::uint32_t));
  const auto ranges = 3 * (2 * sizeof(std::int32_t));
  // mov.c:4579-4588 keeps one int64 duration for the sole priming packet.
  const auto discarded_priming = sizeof(std::int64_t);
  std::uint64_t fragments = 0;
  if (voice_memo) {
    // FFmpeg isom.h, mov.c: one MOVFragmentIndexItem and one
    // MOVFragmentStreamInfo per fragment. Reserve every field at the widest
    // 64-bit size, as well as an older array during av_fast_realloc.
    constexpr auto entry = 5 * sizeof(std::uint64_t);
    constexpr auto stream = 9 * sizeof(std::uint64_t);
    constexpr auto packets_per_fragment = 44100 / 1024;
    const auto count = (n + packets_per_fragment - 1) / packets_per_fragment;
    fragments = count * stream + count * entry +
        MonitorInspectionFastGrowth(count * entry);
  }
  return MonitorInspectionBudget{
      std::max<std::uint64_t>(LocalPcmQueue::max_bytes, MonitorInspectionFastGrowth(2 * index)),
      2ULL * LocalPcmQueue::max_bytes + indices + timings + sizes + chunks +
          chunk_samples + timing_growth + edits + ranges + discarded_priming + fragments};
}

// The demux/decoder owners retain their existing 10-MiB reserve. MOV tables
// have a separate profile-derived allowance; Matroska keeps its prior budget.
// RLIMIT_AS bounds cumulative brk/mmap growth as documented by getrlimit(2).
// Retain a lower inherited limit and the original hard ceiling. No parent,
// thread-global signal, system audio, personal configuration or root privilege.
inline bool ProtectMonitorInspectionMemory(unsigned decoders, bool voice_memo = false) noexcept {
  try {
    const auto budget = MonitorInspectionMemoryBudget(decoders, voice_memo);
    if (!budget) return false;
    const long page = ::sysconf(_SC_PAGESIZE);
    std::uint64_t pages = 0;
    { std::ifstream statm("/proc/self/statm"); if (!(statm >> pages)) return false; }
    if (page <= 0 || pages > std::numeric_limits<std::uint64_t>::max() /
                                static_cast<unsigned long>(page)) return false;
    const auto baseline = pages * page;
    const std::uint64_t extra = budget->cumulative;
    if (baseline > std::numeric_limits<rlim_t>::max() - extra) return false;
    rlimit before{};
    if (::getrlimit(RLIMIT_AS, &before)) return false;
    auto ceiling = static_cast<rlim_t>((baseline + extra) / page * page);
    ceiling = std::min(ceiling, before.rlim_cur);
    if (ceiling <= baseline) return false;
    auto after = before;
    after.rlim_cur = ceiling;
    if (::setrlimit(RLIMIT_AS, &after)) return false;
    rlimit actual{};
    return !::getrlimit(RLIMIT_AS, &actual) && actual.rlim_cur == ceiling &&
        actual.rlim_max == before.rlim_max;
  } catch (...) { return false; }
}

}  // namespace nonet
#endif
