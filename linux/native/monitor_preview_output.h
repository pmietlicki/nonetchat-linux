#ifndef NONET_LINUX_MONITOR_PREVIEW_OUTPUT_H_
#define NONET_LINUX_MONITOR_PREVIEW_OUTPUT_H_

#include "local_monitor_pulse_server.h"
#include "monitor_codec_process.h"
#include <functional>
#include <memory>
#include <optional>

namespace nonet {

enum class MonitorPreviewFailure { none, input, unavailable, codec, output, drain };

enum class MonitorPreviewImageRetirement { pending, released, failed };

struct MonitorPreviewState {
  bool started = false, ready = false, playing = false, completed = false;
  bool stopping = false, drained = false, released = false;
  MonitorPreviewFailure failure = MonitorPreviewFailure::none;
  MonitorPreviewImageRetirement image_retirement = MonitorPreviewImageRetirement::released;
  std::int64_t duration_us = 0, position_us = 0;
  std::uint64_t revision = 0, submitted_samples = 0;
  std::uint64_t command = 0, acknowledged = 0;
  std::int32_t rate_percent = 100;
};

// Blocking output kernel for a previously inspected, owned AAC or AAC/VP8
// file. Video additionally requires its original image publisher/retirement. Run belongs to an outer consuming worker; no codec IO runs on the
// Pulse loop or UI. The outer owner indexes its file loan before Run and joins
// that worker before releasing the loan. Neither ready nor EOF is a closure
// proof. No path alone is authority, and this class never acquires capture.
//
// Play/Pause/Seek/Refresh/Stop/State are thread-safe. At most one control is
// admitted until its matching acknowledgement; additional controls are refused,
// never silently replaced. Stop always fences admission, including before Run,
// and interrupts the exact helper even during Open/Pull/Seek. Run drains its
// original decoder worker, Pulse objects and owned descriptors before released.
// Uncertain closure must retain the entire outer graph and storage loan.
class MonitorPreviewOutput final {
 public:
  using Changed = std::function<void()>;
  using Image = std::function<void(std::shared_ptr<const MonitorDecodedVideo>, std::int64_t, bool)>;
  // Retire runs on the consuming worker after publication has stopped. Pending
  // or failed retirement keeps this exact graph/loan; Drain retries only that
  // hook. A positive result must include the original consumer/raster drain.
  using RetireImage = std::function<MonitorPreviewImageRetirement()>;
  explicit MonitorPreviewOutput(Changed changed = {}, Image image = {}, RetireImage retire = {});
  ~MonitorPreviewOutput();
  MonitorPreviewOutput(const MonitorPreviewOutput&) = delete;
  MonitorPreviewOutput& operator=(const MonitorPreviewOutput&) = delete;

  static bool Available() noexcept;
  static bool RateAvailable() noexcept;
  void Run(const MonitorCodecProgram& program, const MonitorMediaInput& input,
           bool variable_rate = false) noexcept;
  // Consuming worker only, after the outer owner has joined Run. Retries only
  // the retained original process drain. Never reopens media, retries an
  // uncertain descriptor close or reuses an unproven pthread identity.
  bool Drain() noexcept;
  std::optional<std::uint64_t> Play() noexcept;
  std::optional<std::uint64_t> Pause() noexcept;
  std::optional<std::uint64_t> Seek(std::int64_t position_us) noexcept;
  std::optional<std::uint64_t> SetRate(std::int32_t percent) noexcept;
  void Refresh() noexcept;
  void Stop() noexcept;
  MonitorPreviewState State() const noexcept;

 private:
  struct Impl;
  std::unique_ptr<Impl> impl_;
};

}  // namespace nonet
#endif
