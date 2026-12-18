#ifndef NONET_LINUX_MONITOR_CONTAINER_BUDGET_H_
#define NONET_LINUX_MONITOR_CONTAINER_BUDGET_H_

#include <cstdint>
#include <optional>

struct AVFormatContext;

namespace nonet {

// Use the same muxer profile in the counting sink and the owned file.
int WriteMonitorContainerHeader(AVFormatContext& format, bool voice_memo) noexcept;
int FlushMonitorVoiceMemoFragment(AVFormatContext& format,
                                  bool& first_fragment) noexcept;

// Private fixed-profile bookkeeping, never a peer-provided quota or proof that
// a file is playable. The counting mux owns no file, URL or encoded media.
class MonitorContainerBudget final {
 public:
  // AAC's actual allocation, not its softer 6144-bit rate-control target:
  // FFmpeg 9.0.2 aacenc.c:ff_alloc_packet(8192 * channels), mono only.
  static constexpr std::uint64_t max_audio_packet = 8192;
  // libvpx 1.17.0 vp8_cx_iface.c:cx_data_sz, fixed 640x480 profile.
  static constexpr std::uint64_t max_video_packet = 640 * 480 * 3;

  bool Prepare(const AVFormatContext& profile, bool voice_memo = false) noexcept;
  std::optional<std::uint64_t> UpperBytes(
      std::uint64_t audio_samples, std::uint64_t video_frames,
      std::uint64_t returned_audio, std::uint64_t returned_video,
      std::uint64_t payload_bytes, std::uint64_t video_keys) const noexcept;

 private:
  std::uint64_t fixed_bytes_ = 0;
  std::uint32_t audio_rate_ = 0;
  bool video_ = false, voice_memo_ = false;
};

}  // namespace nonet
#endif
