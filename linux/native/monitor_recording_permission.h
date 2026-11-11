#ifndef NONET_LINUX_MONITOR_RECORDING_PERMISSION_H_
#define NONET_LINUX_MONITOR_RECORDING_PERMISSION_H_

#include <flutter_linux/flutter_linux.h>
#include <functional>
#include <memory>
#include <string>
#include <thread>

namespace nonet {

struct LinuxRecordingDisclosure {
  std::string token, account, recording;
  std::string kind = "audio";
  bool operator==(const LinuxRecordingDisclosure& other) const noexcept {
    return token == other.token && account == other.account && recording == other.recording && kind == other.kind;
  }
};

// Local ABI shared by this engine's GTK owner and build-local WebRTC plugin.
// No process registry, ownership of a peer or recording/file capability. All
// calls are on the original platform thread. The host binds confirmed native
// indication to an exact purpose/account/recording tuple and notifies before
// withdrawing it. Missing/replaced owners fail closed for retained borrowers.
class LinuxRecordingPermission final : public std::enable_shared_from_this<LinuxRecordingPermission> {
 public:
  using Done = std::function<void(bool)>;
  using Check = std::function<bool(const LinuxRecordingDisclosure&)>;
  using Confirm = std::function<void(const LinuxRecordingDisclosure&, Done)>;
  LinuxRecordingPermission(Check current, Confirm confirm)
      : thread_(std::this_thread::get_id()), current_(std::move(current)), confirm_(std::move(confirm)) {}
  std::function<void()> on_changed;
  // Called only after this engine's recorder AND SDK media have drained.
  // Removing a registry/handler is deliberately not this proof.
  std::function<void()> on_engine_drained;
  bool Current(const LinuxRecordingDisclosure& value) noexcept {
    if (!OnThread() || !live_ || !current_) return false;
    try { return current_(value) && live_; } catch (...) { return false; }
  }
  void ConfirmCurrent(const LinuxRecordingDisclosure& value, Done done) noexcept {
    if (!Current(value) || !confirm_) { Complete(done, false); return; }
    try {
      const auto self = shared_from_this();
      const auto pending = std::make_shared<Done>(std::move(done));
      auto finish = [self, pending, value](bool allowed) {
        auto callback = std::move(*pending);
        *pending = {};
        if (!callback) return;
        Complete(callback, allowed && self->Current(value));
      };
      try { confirm_(value, finish); } catch (...) { finish(false); }
    } catch (...) { Complete(done, false); }
  }
  void Changed() noexcept {
    if (!OnThread()) return;
    try { const auto callback = on_changed; if (callback) callback(); } catch (...) {}
  }
  void Retire() noexcept {
    if (!OnThread()) return;
    live_ = false;
    Changed();
  }
  void EngineDrained() noexcept {
    if (!OnThread()) return;
    Retire();
    try { const auto callback = on_engine_drained; if (callback) callback(); } catch (...) {}
  }
 private:
  bool OnThread() const noexcept { return std::this_thread::get_id() == thread_; }
  static void Complete(const Done& done, bool value) noexcept {
    try { if (done) done(value); } catch (...) {}
  }
  const std::thread::id thread_;
  Check current_;
  Confirm confirm_;
  bool live_ = true;
};

inline constexpr char kLinuxRecordingPermission[] = "nonet-linux-recording-permission-v2";
inline std::shared_ptr<LinuxRecordingPermission> LinuxRecordingPermissionFor(FlBinaryMessenger* core) {
  if (!FL_IS_BINARY_MESSENGER(core)) return {};
  const auto* value = static_cast<std::shared_ptr<LinuxRecordingPermission>*>(
      g_object_get_data(G_OBJECT(core), kLinuxRecordingPermission));
  return value ? *value : nullptr;
}
inline void BindLinuxRecordingPermission(FlBinaryMessenger* core,
                                         std::shared_ptr<LinuxRecordingPermission> value) {
  if (!FL_IS_BINARY_MESSENGER(core) || !value) return;
  const auto previous = LinuxRecordingPermissionFor(core);
  if (previous == value) return;
  if (previous) previous->Retire();
  g_object_set_data_full(G_OBJECT(core), kLinuxRecordingPermission,
      new std::shared_ptr<LinuxRecordingPermission>(std::move(value)), [](gpointer data) {
        auto* value = static_cast<std::shared_ptr<LinuxRecordingPermission>*>(data);
        (*value)->Retire();
        delete value;
      });
}

}  // namespace nonet
#endif
