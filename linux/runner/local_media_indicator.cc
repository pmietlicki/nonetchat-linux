#include "local_media_indicator.h"

#include <thread>
#include <vector>

namespace nonet {
namespace {
void Require(bool value) { if (!value) throw std::runtime_error("Local media unavailable"); }
FlValue* Field(FlValue* args, const char* name) {
  Require(args && fl_value_get_type(args) == FL_VALUE_TYPE_MAP);
  return fl_value_lookup_string(args, name);
}
std::string String(FlValue* args, const char* name) {
  auto* value = Field(args, name);
  Require(value && fl_value_get_type(value) == FL_VALUE_TYPE_STRING);
  const auto* text = fl_value_get_string(value); Require(text != nullptr);
  return text;
}
bool Boolean(FlValue* args, const char* name, bool optional = false) {
  auto* value = Field(args, name);
  if (!value && optional) return false;
  Require(value && fl_value_get_type(value) == FL_VALUE_TYPE_BOOL);
  return fl_value_get_bool(value);
}
std::u16string Text(const std::string& text) {
  Require(!text.empty() && text.size() <= 4 * 256 && text.find('\0') == std::string::npos);
  g_autoptr(GError) error = nullptr; glong count = 0;
  g_autofree gunichar2* units = g_utf8_to_utf16(text.data(), static_cast<glong>(text.size()),
                                              nullptr, &count, &error);
  Require(units && !error && count > 0 && count <= 256);
  return std::u16string(units, units + count);
}
std::string Utf8(const std::u16string& text) {
  const std::vector<gunichar2> units(text.begin(), text.end());
  g_autoptr(GError) error = nullptr;
  g_autofree gchar* value = g_utf16_to_utf8(units.data(), static_cast<glong>(units.size()),
                                          nullptr, nullptr, &error);
  Require(value && !error); return value;
}
}  // namespace

struct LinuxLocalMediaIndicator::Operation {
  explicit Operation(LinuxLocalMediaIndicator& value) : owner(value) { ++owner.operations_; }
  ~Operation() { --owner.operations_; owner.MaybeClose(); }
  LinuxLocalMediaIndicator& owner;
};

struct LinuxLocalMediaIndicator::Reply {
  std::shared_ptr<LinuxLocalMediaIndicator> owner;
  FlMethodCall* call;
  bool completed = false;
  Reply(std::shared_ptr<LinuxLocalMediaIndicator> value, FlMethodCall* request)
      : owner(std::move(value)), call(FL_METHOD_CALL(g_object_ref(request))) { ++owner->replies_; }
  ~Reply() { g_object_unref(call); }
  void Finish(bool result, bool release = false) noexcept {
    if (completed) return;
    completed = true; --owner->replies_;
    Operation operation(*owner);
    if (owner->detached_) return;
    if (release && !result) {
      fl_method_call_respond_error(call, "UNAVAILABLE", "Local media unavailable", nullptr, nullptr);
    } else {
      g_autoptr(FlValue) value = release ? nullptr : fl_value_new_bool(result);
      fl_method_call_respond_success(call, value, nullptr);
    }
  }
  void Error(bool not_implemented = false) noexcept {
    if (completed) return;
    completed = true; --owner->replies_;
    Operation operation(*owner);
    if (owner->detached_) return;
    if (not_implemented) fl_method_call_respond_not_implemented(call, nullptr);
    else fl_method_call_respond_error(call, "UNAVAILABLE", "Local media unavailable", nullptr, nullptr);
  }
};

LinuxLocalMediaIndicator::LinuxLocalMediaIndicator(std::shared_ptr<AsyncMediaPresentation> platform)
    : platform_(std::move(platform)), host_(std::make_shared<LocalMediaAsyncHost>(platform_)),
      thread_(std::this_thread::get_id()) {}

std::shared_ptr<LinuxLocalMediaIndicator> LinuxLocalMediaIndicator::Create(
    FlBinaryMessenger* messenger, std::shared_ptr<AsyncMediaPresentation> platform,
    MonitorCodecProgram memo_program, LinuxVoiceMemoWindow::Support memo_support) {
  if (!messenger || !platform) return nullptr;
  const auto value = std::shared_ptr<LinuxLocalMediaIndicator>(new LinuxLocalMediaIndicator(std::move(platform)));
  value->Attach(messenger);
  if (!memo_program.path.empty()) value->memo_ = std::make_unique<LinuxVoiceMemoWindow>(
      messenger, value->host_, value->platform_, std::move(memo_program), std::move(memo_support));
  const std::weak_ptr<LinuxLocalMediaIndicator> weak = value;
  value->recording_permission_ = std::make_shared<LinuxRecordingPermission>(
    [weak](const LinuxRecordingDisclosure& disclosure) {
      const auto owner = weak.lock(); return owner && owner->RecordingCurrent(disclosure);
    }, [weak](const LinuxRecordingDisclosure& disclosure, LinuxRecordingPermission::Done done) {
      if (const auto owner = weak.lock()) owner->ConfirmRecording(disclosure, std::move(done));
      else if (done) done(false);
    });
  value->recording_permission_->on_engine_drained = [weak] {
    if (const auto owner = weak.lock()) owner->EngineDrained();
  };
  BindLinuxRecordingPermission(messenger, value->recording_permission_);
  return value;
}

bool LinuxLocalMediaIndicator::OnThread() const noexcept { return thread_ == std::this_thread::get_id(); }

bool LinuxLocalMediaIndicator::RecordingCurrent(const LinuxRecordingDisclosure& disclosure) noexcept {
  try {
    if (!OnThread() || closing_ || detached_ || engine_drained_ || !channel_registered_ || !confirmed_recording_) return false;
    if (!(*confirmed_recording_ == disclosure)) return false;
    const auto claim = host_->snapshot();
    return claim && claim->role == LocalMediaAsyncHost::Role::kListener &&
        claim->presented && claim->active && !claim->retired &&
        claim->key.token() == disclosure.token && claim->key.account() == Text(disclosure.account) &&
        claim->recording && *claim->recording == disclosure.recording;
  } catch (...) { return false; }
}
void LinuxLocalMediaIndicator::ConfirmRecording(const LinuxRecordingDisclosure& disclosure,
                                               LinuxRecordingPermission::Done done) {
  if (!RecordingCurrent(disclosure) || !platform_->Foreground()) { if (done) done(false); return; }
  const auto key = host_->Binding(disclosure.token, Text(disclosure.account));
  if (!key) { if (done) done(false); return; }
  const auto self = shared_from_this();
  host_->State(*key, [self, disclosure, done = std::move(done)](bool confirmed) {
    const bool valid = confirmed && self->RecordingCurrent(disclosure);
    if (!valid && self->confirmed_recording_ && *self->confirmed_recording_ == disclosure) {
      self->confirmed_recording_.reset();
      if (self->recording_permission_) self->recording_permission_->Changed();
    }
    if (done) done(valid && self->platform_->Foreground());
  });
}
void LinuxLocalMediaIndicator::EngineDrained() noexcept {
  if (!OnThread() || detached_) return;
  engine_drained_ = true;
  closing_ = true;
  confirmed_recording_.reset();
  if (memo_) memo_->Retire();
  FinishAfterEngine();
}
void LinuxLocalMediaIndicator::FinishAfterEngine() noexcept {
  if (!OnThread() || !engine_drained_ || detached_ || engine_release_pending_) return;
  try {
    const auto claim = host_->snapshot();
    if (!claim) { MaybeClose(); return; }
    if (claim->role == LocalMediaAsyncHost::Role::kVoiceMemo) return;
    engine_release_pending_ = true;
    const auto self = shared_from_this();
    const auto key = claim->key;
    auto release = [self, key](bool ready) {
      if (!ready) { self->engine_release_pending_ = false; return; }
      self->host_->Release(key, [self](bool) {
        self->engine_release_pending_ = false;
        self->MaybeClose();
      });
    };
    if (claim->recording) host_->HideRecording(key, *claim->recording, std::move(release));
    else release(true);
  } catch (...) { engine_release_pending_ = false; }
}

void LinuxLocalMediaIndicator::Attach(FlBinaryMessenger* messenger) {
  const std::weak_ptr<LinuxLocalMediaIndicator> weak = shared_from_this();
  host_->on_stop = [weak](const AsyncMediaKey& key) { if (const auto self = weak.lock()) self->Stop(key); };
  host_->on_drained = [weak] { if (const auto self = weak.lock()) self->MaybeClose(); };
  g_autoptr(FlStandardMethodCodec) codec = fl_standard_method_codec_new();
  messenger_ = FL_BINARY_MESSENGER(g_object_ref(messenger));
  channel_ = fl_method_channel_new(messenger, "fr.pmietlicki.nonetchat/local_media", FL_METHOD_CODEC(codec));
  auto* binding = new std::weak_ptr<LinuxLocalMediaIndicator>(weak);
  channel_registered_ = true;
  fl_method_channel_set_method_call_handler(channel_, [](FlMethodChannel*, FlMethodCall* call, gpointer data) {
    const auto* weak = static_cast<std::weak_ptr<LinuxLocalMediaIndicator>*>(data);
    try { if (const auto self = weak->lock()) self->Dispatch(call); }
    catch (...) { fl_method_call_respond_error(call, "UNAVAILABLE", "Local media unavailable", nullptr, nullptr); }
  }, binding, [](gpointer data) {
    std::unique_ptr<std::weak_ptr<LinuxLocalMediaIndicator>> weak(
        static_cast<std::weak_ptr<LinuxLocalMediaIndicator>*>(data));
    if (const auto self = weak->lock()) self->channel_registered_ = false;
  });
}

void LinuxLocalMediaIndicator::Dispatch(FlMethodCall* call) noexcept {
  if (!OnThread() || detached_) return;
  Operation operation(*this);
  std::shared_ptr<Reply> reply;
  try {
    reply = std::make_shared<Reply>(shared_from_this(), call);
    const std::string method = fl_method_call_get_name(call);
    if (method == "recordingCapabilities") {
      g_autoptr(FlValue) value = fl_value_new_int(2);
      reply->completed = true; --replies_;
      fl_method_call_respond_success(call, value, nullptr);
      return;
    }
    if (method != "present" && method != "capture" && method != "active" &&
        method != "state" && method != "recording" && method != "release") {
      reply->Error(true); return;
    }
    auto* args = fl_method_call_get_args(call);
    if (method == "present") {
      Require(!closing_ && !engine_drained_ && Boolean(args, "normalMode"));
      const auto role = String(args, "role"); Require(role == "monitor" || role == "listener");
      host_->Present(String(args, "token"), Text(String(args, "account")),
        role == "monitor" ? LocalMediaAsyncHost::Role::kMonitor : LocalMediaAsyncHost::Role::kListener,
        true, {Text(String(args, "title")), Text(String(args, "body")), Text(String(args, "stop")),
               Text(String(args, "stopping")), Boolean(args, "rtl", true)},
        [reply](bool result) { reply->Finish(result); });
      return;
    }
    if (method == "release" && !host_->has_owner()) { reply->Finish(true, true); return; }
    const auto claim = host_->snapshot();
    Require(!claim || claim->role != LocalMediaAsyncHost::Role::kVoiceMemo);
    const auto key = host_->Binding(String(args, "token"), Text(String(args, "account")));
    Require(key.has_value());
    if (method == "release") {
      const auto self = shared_from_this();
      host_->Release(*key, [self, reply](bool result) {
        if (result) { self->requested_recording_.reset(); self->confirmed_recording_.reset(); }
        reply->Finish(result, true);
      });
    }
    else if (method == "capture") host_->Capture(*key, [reply](bool result) { reply->Finish(result); });
    else if (method == "active") host_->Active(*key, [reply](bool result) { reply->Finish(result); });
    else if (method == "state") host_->State(*key, [reply](bool result) { reply->Finish(result); });
    else {
      const auto nonce = String(args, "recordingToken"); Require(AsyncMediaOwner::ValidToken(nonce));
      const auto* supplied = Field(args, "recordingKind");
      const auto kind = supplied ? String(args, "recordingKind") : "audio";
      Require(kind == "audio" || kind == "audioVideo");
      const LinuxRecordingDisclosure disclosure{String(args, "token"), String(args, "account"), nonce, kind};
      if (Boolean(args, "on")) {
        if (requested_recording_ && !(*requested_recording_ == disclosure)) { reply->Finish(false); return; }
        const auto body = Text(String(args, "body"));
        requested_recording_ = disclosure;
        ++recording_shows_;
        const auto self = shared_from_this();
        host_->ShowRecording(*key, nonce, body,
          [self, disclosure, reply](bool result) {
            --self->recording_shows_;
            const bool same = self->requested_recording_ && *self->requested_recording_ == disclosure;
            if (result && same) self->confirmed_recording_ = disclosure;
            else self->confirmed_recording_.reset();
            if (self->recording_permission_) self->recording_permission_->Changed();
            reply->Finish(result && same);
          });
      } else {
        if (requested_recording_ && !(*requested_recording_ == disclosure)) { reply->Finish(false); return; }
        if (recording_shows_) { reply->Finish(false); return; }
        if (!host_->snapshot()->recording) {
          requested_recording_.reset();
          reply->Finish(true); return;
        }
        if (confirmed_recording_ && *confirmed_recording_ == disclosure) {
          confirmed_recording_.reset();
          if (recording_permission_) recording_permission_->Changed();
        }
        const auto self = shared_from_this();
        host_->HideRecording(*key, nonce, [self, disclosure, reply](bool result) {
          if (result && self->requested_recording_ && *self->requested_recording_ == disclosure)
            self->requested_recording_.reset();
          reply->Finish(result);
        });
      }
    }
  } catch (...) {
    if (reply) reply->Error();
    else fl_method_call_respond_error(call, "UNAVAILABLE", "Local media unavailable", nullptr, nullptr);
  }
}

void LinuxLocalMediaIndicator::Stop(const AsyncMediaKey& key) noexcept {
  if (!OnThread() || detached_) return;
  if (memo_ && memo_->Stop(key)) return;
  confirmed_recording_.reset();
  if (recording_permission_) recording_permission_->Changed();
  if (engine_drained_) { FinishAfterEngine(); return; }
  if (!OnThread() || detached_ || !channel_ || !channel_registered_) return;
  Operation operation(*this);
  try {
    g_autoptr(FlValue) binding = fl_value_new_map();
    fl_value_set_string_take(binding, "token", fl_value_new_string(key.token().c_str()));
    fl_value_set_string_take(binding, "account", fl_value_new_string(Utf8(key.account()).c_str()));
    // Keep the channel alive through synchronous reentry by the messenger.
    g_autoptr(FlMethodChannel) channel = FL_METHOD_CHANNEL(g_object_ref(channel_));
    fl_method_channel_invoke_method(channel, "stop", binding, nullptr, nullptr, nullptr);
  } catch (...) {} // Never unwind through GIO/Flutter C callbacks.
}

bool LinuxLocalMediaIndicator::RequestClose() {
  if (!OnThread() || detached_) return detached_;
  Operation operation(*this); closing_ = true;
  confirmed_recording_.reset();
  if (recording_permission_) recording_permission_->Changed();
  if (engine_drained_) FinishAfterEngine();
  const bool drained = host_->RequestClose();
  const bool allowed = drained && !replies_ && operations_ == 1;
  if (allowed) {
    closing_ = false;
    host_->CancelClose();
    if (close_source_) { g_source_remove(close_source_); close_source_ = 0; }
  }
  return allowed;
}

void LinuxLocalMediaIndicator::MaybeClose() noexcept {
  if (!OnThread() || detached_ || !closing_ || close_source_ || operations_ || replies_ || !host_->drained()) return;
  try {
    auto* weak = new std::weak_ptr<LinuxLocalMediaIndicator>(shared_from_this());
    close_source_ = g_idle_add_full(G_PRIORITY_DEFAULT_IDLE, [](gpointer data) -> gboolean {
      const auto* weak = static_cast<std::weak_ptr<LinuxLocalMediaIndicator>*>(data);
      try {
        if (const auto self = weak->lock()) {
          self->close_source_ = 0;
          if (!self->detached_ && self->closing_ && !self->operations_ && !self->replies_ && self->host_->drained()) {
            const auto callback = self->on_close_ready; if (callback) callback();
          }
        }
      } catch (...) {}
      return G_SOURCE_REMOVE;
    }, weak, [](gpointer data) { delete static_cast<std::weak_ptr<LinuxLocalMediaIndicator>*>(data); });
  } catch (...) {}
}

bool LinuxLocalMediaIndicator::Detach() {
  if (!OnThread()) return false;
  if (memo_) memo_->Retire();
  if (operations_ || replies_ || !host_->Detach()) return false;
  if (memo_) memo_->Detach();
  detached_ = true; on_close_ready = nullptr;
  if (recording_permission_) recording_permission_->Retire();
  if (close_source_) { g_source_remove(close_source_); close_source_ = 0; }
  ClearChannel(); return true;
}

void LinuxLocalMediaIndicator::ClearChannel() noexcept {
  const bool registered = channel_registered_;
  if (channel_) fl_method_channel_set_method_call_handler(channel_, nullptr, nullptr, nullptr);
  // Flutter's method-handler setter does not unregister the binary handler:
  // the messenger keeps a strong channel reference. Remove only our own live
  // registration; disposal of an already replaced bridge must not erase its successor.
  if (registered && messenger_) fl_binary_messenger_set_message_handler_on_channel(
      messenger_, "fr.pmietlicki.nonetchat/local_media", nullptr, nullptr, nullptr);
  channel_registered_ = false;
  g_clear_object(&channel_); g_clear_object(&messenger_);
}

LinuxLocalMediaIndicator::~LinuxLocalMediaIndicator() {
  if (recording_permission_) recording_permission_->Retire();
  host_->on_stop = nullptr; host_->on_drained = nullptr; on_close_ready = nullptr;
  if (close_source_) g_source_remove(close_source_);
  ClearChannel();
}

void BindLinuxMediaWindow(GtkWindow* window, std::shared_ptr<LinuxLocalMediaIndicator> bridge) {
  if (!window || !bridge) return;
  struct Window {
    GWeakRef reference;
    explicit Window(GtkWindow* value) { g_weak_ref_init(&reference, value); }
    ~Window() { g_weak_ref_clear(&reference); }
  };
  const auto weak_window = std::make_shared<Window>(window);
  bridge->on_close_ready = [weak_window] {
    g_autoptr(GObject) value = G_OBJECT(g_weak_ref_get(&weak_window->reference));
    if (value && GTK_IS_WINDOW(value)) gtk_window_close(GTK_WINDOW(value));
  };
  using Weak = std::weak_ptr<LinuxLocalMediaIndicator>;
  auto* close = new Weak(bridge);
  g_signal_connect_data(window, "delete-event", G_CALLBACK(+[](GtkWidget*, GdkEvent*, gpointer data) -> gboolean {
    try {
      if (const auto self = static_cast<Weak*>(data)->lock()) return !self->RequestClose();
      return FALSE;
    } catch (...) { return TRUE; } // Unknown drain keeps the window/engine alive.
  }), close, [](gpointer data, GClosure*) { delete static_cast<Weak*>(data); }, GConnectFlags(0));
  auto* destroyed = new Weak(bridge);
  g_signal_connect_data(window, "destroy", G_CALLBACK(+[](GtkWidget*, gpointer data) {
    try { if (const auto self = static_cast<Weak*>(data)->lock()) self->Detach(); } catch (...) {}
  }), destroyed, [](gpointer data, GClosure*) { delete static_cast<Weak*>(data); }, GConnectFlags(0));
  g_object_set_data_full(G_OBJECT(window), "nonet-local-media",
    new std::shared_ptr<LinuxLocalMediaIndicator>(std::move(bridge)),
    [](gpointer data) { delete static_cast<std::shared_ptr<LinuxLocalMediaIndicator>*>(data); });
}
}  // namespace nonet
