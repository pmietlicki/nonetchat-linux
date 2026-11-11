#ifndef NONET_LINUX_MONITOR_PREVIEW_TEXTURE_H_
#define NONET_LINUX_MONITOR_PREVIEW_TEXTURE_H_

#include "monitor_preview_output.h"
#include <flutter_linux/flutter_linux.h>
#include <functional>
#include <memory>
#include <optional>

namespace nonet {

// One original preview purpose. Producer calls are thread-safe. Its ID never
// selects another purpose; a retained old handle cannot change a successor.
class MonitorPreviewSurface final {
 public:
  ~MonitorPreviewSurface();
  bool Publish(std::shared_ptr<const MonitorDecodedVideo> frame) noexcept;
  void Fence() noexcept;
  MonitorPreviewImageRetirement Retire() noexcept;
  std::int64_t Texture() const noexcept;
  std::optional<std::int64_t> DrainTexture() const noexcept;
  // Platform thread only, after this exact sentinel's Scene.toImage completed.
  // Dart acknowledgement alone is insufficient: native finalizers must agree.
  bool Confirm(std::int64_t sentinel) noexcept;
  bool Failed() const noexcept;
  bool HasFrame() const noexcept;
  MonitorPreviewImageRetirement Retirement() const noexcept;

 private:
  friend class MonitorPreviewTextures;
  struct Impl;
  explicit MonitorPreviewSurface(std::shared_ptr<Impl> impl);
  std::shared_ptr<Impl> impl_;
};

// Engine-scoped public Flutter texture registrar. Register/mark/unregister and
// Dispatch belong to its original platform thread; RGBA scratch belongs to the
// raster callback. A new transparent sentinel drains the old pixel object and
// previous sentinel on raster. One final blank pixel remains with the engine.
// No private engine handle, captured screen pixels or liveness timeout.
class MonitorPreviewTextures final {
 public:
  using Changed = std::function<void()>;
  explicit MonitorPreviewTextures(FlTextureRegistrar* registrar, Changed changed = {});
  ~MonitorPreviewTextures();
  bool Available() const noexcept;
  std::shared_ptr<MonitorPreviewSurface> Open() noexcept;
  void Dispatch() noexcept;
  bool Retire() noexcept;

 private:
  struct Impl;
  std::shared_ptr<Impl> impl_;
};

}  // namespace nonet
#endif
