#ifndef NONET_LINUX_MONITOR_VIDEO_NORMALIZER_H_
#define NONET_LINUX_MONITOR_VIDEO_NORMALIZER_H_

#include "native/local_video_queue.h"

struct SwsContext;

namespace nonet {

struct NormalizedMonitorVideo {
  // Same starting canvas as LocalMonitorVideoPolicy (pinned SDK example).
  static constexpr int width = 640, height = 480;
  int x, y, picture_width, picture_height;
  std::int64_t local_ns;
  // Owned, tightly packed I420. No camera, renderer or scaler buffer escapes.
  std::vector<std::uint8_t> bytes;
};

enum class MonitorVideoNormalizationFailure { none, input, library, allocation, scale };

// Worker-confined. Uses only copied frames; owns no SDK track or capture API.
// Rotation is a bounded plane permutation; resizing belongs to LGPL libswscale.
// A failure is terminal for this writer, not for the monitoring session.
class MonitorVideoNormalizer final {
 public:
  MonitorVideoNormalizer();
  ~MonitorVideoNormalizer();
  MonitorVideoNormalizer(const MonitorVideoNormalizer&) = delete;
  MonitorVideoNormalizer& operator=(const MonitorVideoNormalizer&) = delete;
  std::optional<NormalizedMonitorVideo> Convert(const LocalVideoBlock& block);
  MonitorVideoNormalizationFailure failure() const { return failure_; }

 private:
  std::optional<NormalizedMonitorVideo> Fail(MonitorVideoNormalizationFailure reason);
  SwsContext* scaler_ = nullptr;
  MonitorVideoNormalizationFailure failure_ = MonitorVideoNormalizationFailure::none;
};

}  // namespace nonet
#endif
