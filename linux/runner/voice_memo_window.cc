#include "voice_memo_window.h"

#include "../native/monitor_recording_support.h"
#include "../native/voice_memo_input.h"

#include <algorithm>
#include <limits.h>
#include <limits>
#include <mutex>
#include <thread>
#include <utility>

namespace nonet {
namespace {
using Take = LinuxVoiceMemoTake;
using Stage = Take::Stage;
using Reply = std::shared_ptr<FlMethodCall>;

FlValue* Field(FlValue* args, const char* field) {
  return args && fl_value_get_type(args) == FL_VALUE_TYPE_MAP ? fl_value_lookup_string(args, field) : nullptr;
}
std::string Text(FlValue* args, const char* field) {
  auto* value = Field(args, field);
  return value && fl_value_get_type(value) == FL_VALUE_TYPE_STRING ? fl_value_get_string(value) : "";
}
std::u16string Label(FlValue* args, const char* field) {
  const auto text = Text(args, field);
  if (text.empty() || text.size() > 4 * 256) return {};
  glong length = 0;
  g_autofree auto* label = g_utf8_to_utf16(text.data(), text.size(), nullptr, &length, nullptr);
  return label && length <= 256 ? std::u16string(label, label + length) : std::u16string();
}
std::int64_t Number(FlValue* args, const char* field) {
  auto* value = Field(args, field);
  return value && fl_value_get_type(value) == FL_VALUE_TYPE_INT ? fl_value_get_int(value) : -1;
}
bool Hash(const std::string& value) {
  return value.size() == 64 && value.find_first_not_of("0123456789abcdef") == std::string::npos;
}
void Complete(Reply& slot, bool value) noexcept {
  if (const auto call = std::exchange(slot, {})) {
    g_autoptr(FlValue) result = fl_value_new_bool(value);
    fl_method_call_respond_success(call.get(), result, nullptr);
  }
}
struct Binding {
  std::string token, account, file;
  bool Valid() const {
    return AsyncMediaOwner::ValidToken(token) && Hash(account) && AsyncMediaOwner::ValidToken(file);
  }
  bool operator==(const Binding& other) const {
    return token == other.token && account == other.account && file == other.file;
  }
  bool Owns(const AsyncMediaKey& key) const {
    return key.token() == token &&
        std::equal(account.begin(), account.end(), key.account().begin(), key.account().end());
  }
  FlValue* Proof() const {
    auto* value = fl_value_new_map();
    fl_value_set_string_take(value, "token", fl_value_new_string(token.c_str()));
    fl_value_set_string_take(value, "account", fl_value_new_string(account.c_str()));
    fl_value_set_string_take(value, "fileId", fl_value_new_string(file.c_str()));
    return value;
  }
};
void Receipt(Reply& slot, const Binding& binding, bool released, const Take::State& state) noexcept {
  if (const auto call = std::exchange(slot, {})) {
    g_autoptr(FlValue) proof = binding.Proof();
    fl_value_set_string_take(proof, "released", fl_value_new_bool(released));
    fl_value_set_string_take(proof, "valid", fl_value_new_bool(released && state.valid));
    fl_value_set_string_take(proof, "bytes", fl_value_new_int(released ? state.bytes : 0));
    fl_method_call_respond_success(call.get(), proof, nullptr);
  }
}
struct Purpose {
  Binding binding;
  std::optional<AsyncMediaKey> key;
  std::u16string recording, paused;
  std::unique_ptr<Take> take;
  Reply present, attach, pause, stop;
  Take::State state;
  std::uint64_t offered_source = 0, announced_pause = 0;
  bool presenting = true, updating = false, finishing = false, releasing = false;
  bool paused_shown = false, ever_recorded = false;
  int peak = -1;
};
}  // namespace

struct LinuxVoiceMemoWindow::Impl : std::enable_shared_from_this<Impl> {
  Impl(std::shared_ptr<LocalMediaAsyncHost> host, std::shared_ptr<AsyncMediaPresentation> platform,
       MonitorCodecProgram program, Support support)
      : host(std::move(host)), platform(std::move(platform)), program(std::move(program)),
        support(support ? std::move(support) : Support(MonitorRecordingSupportDirectory)),
        context(g_main_context_ref_thread_default()) {}
  ~Impl() {
    if (wake) { g_source_destroy(wake); g_source_unref(wake); }
    Detach();
    g_main_context_unref(context);
  }
  void Detach() noexcept {
    if (channel) {
      const auto registered = std::exchange(registered_for_cleanup, false);
      fl_method_channel_set_method_call_handler(channel, nullptr, nullptr, nullptr);
      if (messenger && registered)
        fl_binary_messenger_set_message_handler_on_channel(messenger, "fr.pmietlicki.nonetchat/voice_memos",
                                                          nullptr, nullptr, nullptr);
      g_clear_object(&channel);
    }
    g_clear_object(&messenger);
  }

  const std::shared_ptr<LocalMediaAsyncHost> host;
  const std::shared_ptr<AsyncMediaPresentation> platform;
  const MonitorCodecProgram program;
  const Support support;
  GMainContext* const context;
  const std::thread::id thread = std::this_thread::get_id();
  FlBinaryMessenger* messenger = nullptr;
  FlMethodChannel* channel = nullptr;
  std::shared_ptr<Purpose> purpose;
  std::optional<std::pair<Binding, Take::State>> last;
  std::shared_ptr<Impl> retained;
  std::mutex wake_mutex;
  GSource* wake = nullptr;
  bool retired = false, registered_for_cleanup = false;

  bool OnUi() const noexcept { return std::this_thread::get_id() == thread; }
  bool Available() const noexcept {
    return !retired && !program.path.empty() && program.bytes &&
        VoiceMemoInput::Available() && MonitorCodecProcess::Available();
  }
  void Attach(FlBinaryMessenger* engine) {
    g_autoptr(FlStandardMethodCodec) codec = fl_standard_method_codec_new();
    messenger = FL_BINARY_MESSENGER(g_object_ref(engine));
    channel = fl_method_channel_new(engine, "fr.pmietlicki.nonetchat/voice_memos", FL_METHOD_CODEC(codec));
    using Weak = std::weak_ptr<Impl>;
    registered_for_cleanup = true;
    fl_method_channel_set_method_call_handler(channel, [](FlMethodChannel*, FlMethodCall* call, gpointer data) {
      if (const auto self = static_cast<Weak*>(data)->lock()) self->Dispatch(call);
    }, new Weak(weak_from_this()), [](gpointer data) {
      std::unique_ptr<Weak> weak(static_cast<Weak*>(data));
      if (const auto self = weak->lock()) self->registered_for_cleanup = false;
    });
  }
  void Post() noexcept {
    try {
      const std::lock_guard<std::mutex> held(wake_mutex);
      if (wake) return;
      using Owner = std::shared_ptr<Impl>;
      auto owner = std::make_unique<Owner>(shared_from_this());
      wake = g_idle_source_new();
      g_source_set_callback(wake, [](gpointer data) -> gboolean {
        const auto self = *static_cast<Owner*>(data);
        GSource* original;
        { const std::lock_guard<std::mutex> held(self->wake_mutex); original = std::exchange(self->wake, nullptr); }
        g_source_unref(original);
        self->Drive();
        return G_SOURCE_REMOVE;
      }, owner.release(), [](gpointer data) { delete static_cast<Owner*>(data); });
      g_source_attach(wake, context);
    } catch (...) {}
  }
  bool Current(const Purpose& selected) const {
    if (retired || selected.finishing || !selected.key) return false;
    const auto claim = host->snapshot();
    return claim && claim->key.SamePurpose(*selected.key) &&
        claim->role == LocalMediaAsyncHost::Role::kVoiceMemo && claim->active &&
        claim->presented && !claim->retired;
  }
  void Send(const Purpose& selected, const char* method, const char* field, FlValue* value) noexcept {
    g_autoptr(FlValue) proof = selected.binding.Proof();
    fl_value_set_string_take(proof, field, value);
    if (!retired && registered_for_cleanup)
      fl_method_channel_invoke_method(channel, method, proof, nullptr, nullptr, nullptr);
  }
  void Finish(const std::shared_ptr<Purpose>& selected, const char* event = nullptr) noexcept {
    const bool announce = !selected->finishing && event;
    selected->finishing = true;
    if (selected->take) selected->take->Stop();
    if (announce) Send(*selected, "state", "event", fl_value_new_string(event));
    Post();
  }
  bool Stop(const AsyncMediaKey& key) noexcept {
    const auto selected = purpose;
    if (!OnUi() || !selected) return false;
    try {
      if (!selected->key) {
        const auto claim = host->snapshot();
        if (claim && claim->key.SamePurpose(key) && claim->role == LocalMediaAsyncHost::Role::kVoiceMemo &&
            selected->binding.Owns(claim->key)) selected->key = key;
      }
      if (!selected->key || !selected->key->SamePurpose(key)) return false;
      Finish(selected, "stopped");
      return true;
    } catch (...) { return false; }
  }
  void Close(const std::shared_ptr<Purpose>& selected) {
    last.emplace(selected->binding, selected->state);
    auto keep = std::exchange(retained, {});
    purpose.reset();
    Complete(selected->present, false);
    Complete(selected->attach, false);
    Complete(selected->pause, false);
    Receipt(selected->stop, selected->binding, true, selected->state);
  }
  void Release(const std::shared_ptr<Purpose>& selected) {
    if (selected->presenting || selected->releasing) return;
    if (selected->take && selected->state.stage != Stage::closed) {
      if (selected->state.cleanup_failed) Receipt(selected->stop, selected->binding, false, {});
      return;
    }
    Complete(selected->present, false);
    Complete(selected->attach, false);
    Complete(selected->pause, false);
    if (!selected->key) { Close(selected); return; }
    selected->releasing = true;
    host->Release(*selected->key, [self = shared_from_this(), selected](bool released) {
      selected->releasing = false;
      if (released) self->Close(selected);
      else Receipt(selected->stop, selected->binding, false, {});
    });
  }
  void OpenInput(const std::shared_ptr<Purpose>& selected) {
    const auto source = selected->state.source;
    selected->offered_source = source;
    selected->updating = true;
    host->SetMemoBody(*selected->key, selected->recording, [self = shared_from_this(), selected, source](bool shown) {
      selected->updating = false;
      if (!shown || !self->Current(*selected)) self->Finish(selected, "stopped");
      else if (!self->platform->Foreground()) selected->take->Pause();
      else selected->take->AdmitInput(source);
      self->Post();
    });
  }
  void ShowPause(const std::shared_ptr<Purpose>& selected) {
    selected->updating = true;
    const auto source = selected->state.source;
    const auto interrupted = selected->state.interrupted;
    host->SetMemoBody(*selected->key, selected->paused, [self = shared_from_this(), selected, source, interrupted](bool shown) {
      selected->updating = false;
      if (!shown || !self->Current(*selected)) { self->Finish(selected, "stopped"); return; }
      selected->paused_shown = true;
      Complete(selected->attach, false);
      Complete(selected->pause, true);
      if (interrupted && selected->announced_pause != source) {
        selected->announced_pause = source;
        self->Send(*selected, "state", "event", fl_value_new_string("interrupted"));
      }
    });
  }
  void Drive() noexcept {
    if (!OnUi()) return;
    const auto selected = purpose;
    if (!selected) return;
    try {
      if (selected->take) selected->state = selected->take->Poll();
      if (selected->finishing) { Release(selected); return; }
      if (!selected->take) return;
      if (!Current(*selected)) { Finish(selected, "stopped"); return; }
      const auto& state = selected->state;
      if (state.stage == Stage::closed) {
        Finish(selected, state.limited ? "limit" : "failed");
      } else if (state.stage == Stage::ready && selected->attach) {
        if (!platform->Foreground() || !selected->take->PrepareInput()) Finish(selected, "failed");
      } else if (state.stage == Stage::attaching && state.prepared && !selected->updating &&
                 state.source != selected->offered_source) {
        OpenInput(selected);
      } else if (state.stage == Stage::recording) {
        selected->ever_recorded = true;
        Complete(selected->attach, true);
        if (platform->Foreground() && selected->peak != state.peak) {
          selected->peak = state.peak;
          Send(*selected, "level", "peak", fl_value_new_int(state.peak));
        }
      } else if (state.stage == Stage::paused && !selected->updating) {
        if (!selected->ever_recorded) Finish(selected, "failed");
        else if (!selected->paused_shown) ShowPause(selected);
        else Complete(selected->pause, true);
      }
    } catch (...) { Finish(selected, "failed"); }
  }
  void Present(const Binding& binding, FlValue* args, Reply& reply) {
    if (!Available() || purpose || (last && last->first == binding)) { Complete(reply, false); return; }
    auto* rtl = Field(args, "rightToLeft");
    LocalMediaCopy labels{Label(args, "title"), Label(args, "preparing"), Label(args, "finish"),
                         Label(args, "finishing"), rtl && fl_value_get_type(rtl) == FL_VALUE_TYPE_BOOL &&
                         fl_value_get_bool(rtl)};
    auto selected = std::make_shared<Purpose>();
    selected->binding = binding;
    selected->recording = Label(args, "recording");
    selected->paused = Label(args, "paused");
    if (!LocalMediaAsyncHost::ValidLabel(selected->recording) ||
        !LocalMediaAsyncHost::ValidLabel(selected->paused)) { Complete(reply, false); return; }
    selected->present = std::move(reply);
    retained = shared_from_this();
    purpose = selected;
    host->Present(binding.token, std::u16string(binding.account.begin(), binding.account.end()),
        LocalMediaAsyncHost::Role::kVoiceMemo, true, std::move(labels), [self = shared_from_this(), selected](bool shown) {
          const auto claim = self->host->snapshot();
          if (claim && claim->role == LocalMediaAsyncHost::Role::kVoiceMemo &&
              selected->binding.Owns(claim->key)) selected->key = claim->key;
          if (!shown || !selected->key || selected->finishing || self->retired) {
            selected->presenting = false;
            self->Finish(selected);
            return;
          }
          self->host->ActivateMemo(*selected->key, [self, selected](bool active) {
            selected->presenting = false;
            if (!active || !self->Current(*selected)) self->Finish(selected);
            else Complete(selected->present, true);
          });
        });
  }
  void Start(const std::shared_ptr<Purpose>& selected, FlValue* args, Reply& reply) {
    if (selected->present || selected->take || !platform->Foreground()) { Complete(reply, false); return; }
    const auto& binding = selected->binding;
    const auto account = Text(args, "fileAccount"), digest = Text(args, "fileBinding");
    const auto path = Text(args, "path");
    const auto fd = Number(args, "fileLock"), budget = Number(args, "fileBudget");
    if (account != binding.account || !Hash(digest) || path.empty() || path.front() != '/' ||
        path.size() >= PATH_MAX || fd < 0 || fd > std::numeric_limits<int>::max() || budget <= 0 ||
        static_cast<std::uint64_t>(budget) > MonitorRecordingFile::max_bytes) {
      Complete(reply, false); return;
    }
    const auto root = support();
    if (root.empty() || !Current(*selected)) { Complete(reply, false); return; }
    const auto weak = weak_from_this();
    selected->take = std::make_unique<Take>(program,
        MonitorMediaOutput{root, account, binding.file, digest, path, MonitorRecordingContainer::voice_memo_m4a,
                           static_cast<std::uint64_t>(budget), static_cast<int>(fd)},
        [weak] { if (const auto self = weak.lock()) self->Post(); });
    selected->attach = std::move(reply);
    if (!selected->take->Start()) Finish(selected, "failed");
  }
  void Dispatch(FlMethodCall* call) noexcept {
    if (!OnUi()) return;
    Reply reply;
    std::shared_ptr<Purpose> selected;
    try {
      const std::string method = fl_method_call_get_name(call);
      if (method == "capabilities") {
        g_autoptr(FlValue) value = fl_value_new_int(Available() ? 1 : 0);
        fl_method_call_respond_success(call, value, nullptr);
        return;
      }
      reply = Reply(FL_METHOD_CALL(g_object_ref(call)), [](FlMethodCall* value) { g_object_unref(value); });
      auto* args = fl_method_call_get_args(call);
      const Binding binding{Text(args, "token"), Text(args, "account"), Text(args, "fileId")};
      if (!binding.Valid()) { Complete(reply, false); return; }
      if (method == "present") { Present(binding, args, reply); return; }
      if (purpose && purpose->binding == binding) selected = purpose;
      if (method == "stop") {
        if (!selected) {
          Receipt(reply, binding, true, last && last->first == binding ? last->second : Take::State{});
        } else if (selected->stop) Receipt(reply, binding, false, {});
        else { selected->stop = std::move(reply); Finish(selected); }
        return;
      }
      if (!selected || !Current(*selected)) { Complete(reply, false); return; }
      if (method == "start") { Start(selected, args, reply); return; }
      if (!selected->take || selected->attach || selected->pause) { Complete(reply, false); return; }
      if (method == "pause" && selected->take->Pause()) {
        selected->pause = std::move(reply);
        Post();
      } else if (method == "resume" && selected->paused_shown && platform->Foreground() &&
                 selected->take->PrepareInput()) {
        selected->paused_shown = false;
        selected->peak = -1;
        selected->attach = std::move(reply);
      } else Complete(reply, false);
    } catch (...) {
      if (selected) Finish(selected, "failed");
      if (reply) Complete(reply, false);
    }
  }
};

LinuxVoiceMemoWindow::LinuxVoiceMemoWindow(FlBinaryMessenger* messenger,
    std::shared_ptr<LocalMediaAsyncHost> host, std::shared_ptr<AsyncMediaPresentation> platform,
    MonitorCodecProgram program, Support support)
    : impl_(std::make_shared<Impl>(std::move(host), std::move(platform), std::move(program), std::move(support))) {
  impl_->Attach(messenger);
}
LinuxVoiceMemoWindow::~LinuxVoiceMemoWindow() { Retire(); }
bool LinuxVoiceMemoWindow::Stop(const AsyncMediaKey& key) noexcept { return impl_->Stop(key); }
void LinuxVoiceMemoWindow::Retire() noexcept {
  const auto self = impl_;
  if (!self->OnUi()) return;
  self->retired = true;
  if (self->purpose) self->Finish(self->purpose);
}
void LinuxVoiceMemoWindow::Detach() noexcept {
  const auto self = impl_;
  if (self->OnUi() && !self->purpose) self->Detach();
}

}  // namespace nonet
