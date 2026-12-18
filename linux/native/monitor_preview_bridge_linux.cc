#include "monitor_preview_bridge_linux.h"
#include "monitor_preview_texture.h"
#include "monitor_recording_support.h"

#include <fcntl.h>
#include <limits.h>
#include <pthread.h>
#include <unistd.h>
#include <atomic>
#include <limits>
#include <mutex>
#include <stdexcept>
#include <thread>
#include <utility>

namespace nonet {
namespace {
using Value = flutter::EncodableValue;
using Map = flutter::EncodableMap;
using Result = flutter::MethodResult<Value>;
const Value* Field(const Map& map, const char* key) {
  const auto found = map.find(Value(key));
  return found == map.end() ? nullptr : &found->second;
}
std::string Text(const Map& map, const char* key) {
  const auto* field = Field(map, key);
  const auto* value = field ? std::get_if<std::string>(field) : nullptr;
  return value ? *value : std::string();
}
std::optional<std::int64_t> Integer(const Map& map, const char* key) {
  const auto* value = Field(map, key);
  if (value) {
    if (const auto* number = std::get_if<std::int32_t>(value)) return *number;
    if (const auto* number = std::get_if<std::int64_t>(value)) return *number;
  }
  return {};
}
bool Token(const std::string& value) {
  return value.size() == 24 && value.find_first_not_of(
      "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789-_") == std::string::npos;
}
bool Hash(const std::string& value) {
  return value.size() == 64 && value.find_first_not_of("0123456789abcdef") == std::string::npos;
}
struct Binding {
  std::string token, file;
  std::int64_t version = 1;
  bool video = false, memo = false;
  bool operator==(const Binding& other) const {
    return token == other.token && file == other.file && version == other.version &&
        video == other.video && memo == other.memo;
  }
  Map Proof(bool released) const {
    Map proof{{Value("version"), Value(version)}, {Value("playerToken"), Value(token)},
        {Value("fileId"), Value(file)}, {Value("released"), Value(released)}};
    if (version == 2) proof[Value("kind")] = Value(video ? "audioVideo" : "audio");
    if (memo) proof[Value("filePurpose")] = Value("voiceMemo");
    return proof;
  }
};
std::optional<Binding> Parse(const Map& args) {
  Binding value{Text(args, "playerToken"), Text(args, "fileId")};
  const auto version = Integer(args,"version");
  if (!version || (*version != 1 && *version != 2) || !Token(value.token) || !Token(value.file)) return {};
  value.version = *version;
  if (*version == 2) {
    const auto kind = Text(args,"kind");
    if (kind != "audio" && kind != "audioVideo") return {};
    value.video = kind == "audioVideo";
  }
  if (Field(args, "filePurpose")) {
    if (Text(args, "filePurpose") != "voiceMemo" || value.video) return {};
    value.memo = true;
  }
  return value;
}
void Success(std::unique_ptr<Result>& reply, Map value) noexcept {
  if (!reply) return;
  auto owned = std::move(reply);
  try { owned->Success(Value(std::move(value))); } catch (...) {}
}
void Error(std::unique_ptr<Result>& reply, const Binding& binding, bool released) noexcept {
  if (!reply) return;
  auto owned = std::move(reply);
  try { owned->Error("nonet_playback_unavailable", "Local recording playback unavailable",
                    Value(binding.Proof(released))); } catch (...) {}
}
struct Work {
  MonitorCodecProgram program;
  MonitorMediaInput input;
  std::unique_ptr<MonitorPreviewOutput> output;
  std::shared_ptr<MonitorPreviewSurface> surface;
  std::function<void()> notify;
  pthread_t thread{};
  std::atomic<bool> done{true};
  bool launched = false, joined = false, join_failed = false, retry = false;
  bool variable_rate = false;
  int ownership = -1;
  bool ownership_closed = true;

  void Notify() noexcept { try { if (notify) notify(); } catch (...) {} }
  void CloseOwnership() noexcept {
    const auto fd = std::exchange(ownership, -1);
    if (fd >= 0) ownership_closed = ::close(fd) == 0;
  }
  void Run() noexcept {
    if (retry) output->Drain(); else output->Run(program, input, variable_rate);
    if (output->State().released) CloseOwnership();
    done.store(true);
    Notify();
  }
  bool Launch() noexcept {
    done.store(false);
    if (::pthread_create(&thread, nullptr, [](void* data) -> void* {
          static_cast<Work*>(data)->Run(); return nullptr;
        }, this)) {
      // No asynchronous owner started. The original bridge duplicate still
      // needs its one positive close before any released proof.
      const auto state = output->State();
      if (!state.started || state.released) CloseOwnership();
      done.store(true);
      return false;
    }
    launched = true;
    return true;
  }
  bool Join() noexcept {
    if (!done.load() || join_failed) return false;
    if (!launched || joined) return true;
    // All codec/file IO ended before done; join proves the actual worker exit.
    if (::pthread_join(thread, nullptr)) { join_failed = true; return false; }
    joined = true;
    return true;
  }
  bool Retry() noexcept {
    const auto state = output->State();
    if (!done.load() || !Join() || !state.started || state.released) return false;
    retry = true;
    launched = joined = false;
    return Launch();
  }
  bool Released() noexcept {
    const auto state = output->State();
    return Join() && ownership_closed && (!state.started || state.released) &&
        (!surface || surface->Retirement() == MonitorPreviewImageRetirement::released);
  }
};
}  // namespace

struct LinuxMonitorPreviewBridge::Impl : std::enable_shared_from_this<Impl> {
  struct Purpose {
    Binding binding;
    std::shared_ptr<void> engine;
    std::shared_ptr<Impl> retained;
    std::shared_ptr<Work> work;
    std::unique_ptr<Result> start, control, stop;
    std::uint64_t command = 0;
    std::int64_t bytes = 0, duration_ms = 0;
    std::string sha256;
    bool started = false, stopping = false;
  };
  FlBinaryMessenger* messenger;
  GMainContext* context;
  const std::thread::id ui = std::this_thread::get_id();
  EngineOwner owner;
  Support support;
  MonitorCodecProgram program;
  std::shared_ptr<Purpose> purpose;
  std::unique_ptr<MonitorPreviewTextures> textures;
  std::mutex post_mutex;
  GSource* scheduled = nullptr;
  bool retired = false, retirement_notified = false;
  std::function<void()> retirement_ready;

  Impl(FlBinaryMessenger* core, EngineOwner retain, MonitorCodecProgram codec, Support root)
      : messenger(FL_BINARY_MESSENGER(g_object_ref(core))),
        context(g_main_context_ref_thread_default()), owner(std::move(retain)),
        support(root ? std::move(root) : Support(MonitorRecordingSupportDirectory)),
        program(std::move(codec)) {}
  ~Impl() {
    if (scheduled) { g_source_destroy(scheduled); g_source_unref(scheduled); }
    g_main_context_unref(context); g_object_unref(messenger);
  }
  bool OnThread() const noexcept { return ui == std::this_thread::get_id(); }
  bool Available() const noexcept {
    return !retired && owner && !program.path.empty() && program.bytes && MonitorPreviewOutput::Available();
  }
  void Post() noexcept {
    try {
      std::lock_guard<std::mutex> held(post_mutex);
      if (scheduled) return;
      auto* next = g_idle_source_new();
      std::shared_ptr<Impl>* owned = nullptr;
      try { owned = new std::shared_ptr<Impl>(shared_from_this()); }
      catch (...) { g_source_unref(next); throw; }
      g_source_set_callback(next, [](gpointer data) -> gboolean {
        const auto self = *static_cast<std::shared_ptr<Impl>*>(data);
        GSource* source;
        { std::lock_guard<std::mutex> held(self->post_mutex); source = std::exchange(self->scheduled, nullptr); }
        if (source) g_source_unref(source);
        self->Drain();
        return G_SOURCE_REMOVE;
      }, owned, [](gpointer data) { delete static_cast<std::shared_ptr<Impl>*>(data); });
      scheduled = next;
      g_source_attach(next, context);
    } catch (...) { /* Never fabricate closure or media readiness. */ }
  }
  bool Released(const std::shared_ptr<Purpose>& value) noexcept {
    const bool released = value->work->Released();
    if (released) { value->engine.reset(); value->retained.reset(); }
    return released;
  }
  Map Proof(const std::shared_ptr<Purpose>& value) {
    const auto state = value->work->output->State();
    auto proof = value->binding.Proof(Released(value));
    proof[Value("ready")] = Value(value->started && state.ready && !value->stopping && !retired);
    proof[Value("failed")] = Value(state.failure != MonitorPreviewFailure::none || value->stopping || retired);
    proof[Value("playing")] = Value(state.playing && !value->stopping && !retired);
    proof[Value("completed")] = Value(state.completed);
    proof[Value("positionUs")] = Value(state.position_us);
    proof[Value("durationUs")] = Value(state.duration_us);
    proof[Value("ratePercent")] = Value(state.rate_percent);
    proof[Value("bytes")] = Value(value->bytes);
    proof[Value("sha256")] = Value(value->sha256);
    if (value->work->surface) {
      proof[Value("textureId")] = Value(value->work->surface->Texture());
      proof[Value("imageReady")] = Value(value->work->surface->HasFrame());
      proof[Value("width")] = Value(static_cast<std::int64_t>(MonitorDecodedVideo::width));
      proof[Value("height")] = Value(static_cast<std::int64_t>(MonitorDecodedVideo::height));
    }
    return proof;
  }
  Map StopProof(const std::shared_ptr<Purpose>& value, bool released) {
    auto proof = value->binding.Proof(released);
    if (!released && value->work->surface) {
      const auto& surface = value->work->surface;
      proof[Value("retirement")] = Value(surface->Failed() ? "failed" : "pending");
      if (const auto sentinel = surface->DrainTexture()) proof[Value("drainTextureId")] = Value(*sentinel);
    }
    return proof;
  }
  void Stop(const std::shared_ptr<Purpose>& value) {
    value->stopping = true;
    if (value->work->surface) value->work->surface->Retire();
    value->work->output->Stop();
    if (!value->work->launched && !value->work->output->State().started) value->work->CloseOwnership();
    value->work->Retry();
    if (!Released(value)) value->retained = shared_from_this();
  }
  void Drain(bool notify_retirement = true) noexcept {
    if (textures) textures->Dispatch();
    const auto value = purpose;
    if (!value) return;
    try {
      if (!value->stopping && value->work->surface && value->work->surface->Failed()) Stop(value);
      const auto state = value->work->output->State();
      if (!value->stopping && !retired && state.ready && value->start) {
        if (state.duration_us > 0 && (state.duration_us - 1) / 1000 + 1 == value->duration_ms) {
          value->started = true;
          Success(value->start, Proof(value));
        } else Stop(value);
      }
      // Bind the terminal reply to this observation. The worker can finish
      // between two loads: a later done must not publish an earlier, unjoined
      // released=false proof and consume the explicit Stop retry too soon.
      const bool done = value->work->done.load();
      const bool released = done && Released(value);
      const bool failed = value->stopping || retired || done ||
          state.failure != MonitorPreviewFailure::none;
      if (failed) {
        Error(value->start, value->binding, released);
        Error(value->control, value->binding, released);
        if (!released) value->retained = shared_from_this();
      } else if (value->control && state.acknowledged >= value->command) {
        Success(value->control, Proof(value));
      }
      if (value->stop && done) Success(value->stop, StopProof(value,released));
      if (notify_retirement && retired && released && !retirement_notified && retirement_ready) {
        retirement_notified = true;
        retirement_ready();
      }
    } catch (...) {
      Stop(value);
      Error(value->start, value->binding, Released(value));
      Error(value->control, value->binding, Released(value));
      Error(value->stop, value->binding, Released(value));
    }
  }
  void Open(const Map& args, const Binding& binding, std::unique_ptr<Result>& reply) {
    if (purpose) {
      if (purpose->binding == binding) { Error(reply, binding, Released(purpose)); return; }
      if (!Released(purpose)) { Error(reply, binding, true); return; }
    }
    if (!Available() || (binding.video && (!textures || !textures->Available()))) { Error(reply, binding, true); return; }
    const auto budget = Integer(args, "fileBudget"), fd = Integer(args, "fileLock"),
        bytes = Integer(args, "bytes"), duration = Integer(args, "durationMs");
    const auto account = Text(args, "fileAccount"), digest = Text(args, "fileBinding"),
        hash = Text(args, "sha256"), path = Text(args, "path");
    if (!budget || *budget <= 0 || static_cast<std::uint64_t>(*budget) > MonitorRecordingFile::max_bytes ||
        !bytes || *bytes <= 0 || *bytes > *budget || !duration || *duration <= 0 ||
        *duration > MonitorMediaWriter::max_duration_ns / 1000000 || !fd || *fd < 0 ||
        *fd > std::numeric_limits<int>::max() || !Hash(account) || !Hash(digest) || !Hash(hash) ||
        path.empty() || path.front() != '/' || path.size() >= PATH_MAX || path.find('\0') != std::string::npos) {
      Error(reply, binding, true); return;
    }
    const auto root = support();
    if (root.empty()) { Error(reply, binding, true); return; }
    const int borrowed = static_cast<int>(*fd);
    const auto flags = ::fcntl(borrowed, F_GETFD);
    if (flags < 0 || !(flags & FD_CLOEXEC)) { Error(reply, binding, true); return; }
    auto value = std::make_shared<Purpose>();
    value->binding = binding; value->bytes = *bytes; value->duration_ms = *duration; value->sha256 = hash;
    value->engine = owner();
    if (!value->engine) { Error(reply, binding, true); return; }
    value->work = std::make_shared<Work>();
    value->work->program = program;
    const auto memo = args.find(Value("voiceMemo"));
    const auto* memo_flag = memo == args.end() ? nullptr : std::get_if<bool>(&memo->second);
    value->work->variable_rate = !binding.video && memo_flag && *memo_flag;
    const auto container = binding.memo ? MonitorRecordingContainer::voice_memo_m4a :
        binding.video ? MonitorRecordingContainer::audio_video_matroska : MonitorRecordingContainer::audio_m4a;
    value->work->input = {{root, account, binding.file, digest, path, container,
        static_cast<std::uint64_t>(*budget), -1},
        static_cast<std::uint64_t>(*bytes), hash};
    const auto weak = weak_from_this();
    value->work->notify = [weak] { if (const auto self = weak.lock()) self->Post(); };
    if (binding.video) {
      const auto weak_work = std::weak_ptr<Work>(value->work);
      value->work->output = std::make_unique<MonitorPreviewOutput>(value->work->notify,
          [weak_work](std::shared_ptr<const MonitorDecodedVideo> frame,std::int64_t,bool) {
            const auto work = weak_work.lock();
            if (!work || !work->surface || !work->surface->Publish(std::move(frame)))
              throw std::runtime_error("Original preview surface unavailable");
          }, [weak_work] {
            const auto work = weak_work.lock();
            return work && work->surface ? work->surface->Retire() : MonitorPreviewImageRetirement::failed;
          });
    } else value->work->output = std::make_unique<MonitorPreviewOutput>(value->work->notify);
    // The synchronous handler owns this loan until indexed. The Run worker
    // duplicates it again, keeping both closures independently accountable.
    const int duplicate = ::fcntl(borrowed, F_DUPFD_CLOEXEC, 5);
    if (duplicate < 0) { Error(reply, binding, true); return; }
    value->work->ownership = duplicate;
    value->work->ownership_closed = false;
    value->work->input.file.borrowed_ownership = duplicate;
    purpose = value;
    value->start = std::move(reply);
    if (binding.video) {
      value->work->surface = textures->Open();
      if (!value->work->surface || value->work->surface->Failed()) { Stop(value); Drain(); return; }
    }
    if (!value->work->Launch()) { Stop(value); Drain(); }
  }
  bool Retire() noexcept {
    if (!OnThread()) return false;
    retired = true;
    try {
      if (!purpose) return true;
      Stop(purpose);
      const bool released = Released(purpose);
      if (purpose->work->done.load()) Drain(false);
      return released;
    } catch (...) { return false; }
  }
};

LinuxMonitorPreviewBridge::LinuxMonitorPreviewBridge(FlBinaryMessenger* messenger, EngineOwner owner,
    MonitorCodecProgram program, Support support, FlTextureRegistrar* textures) {
  if (FL_IS_BINARY_MESSENGER(messenger)) impl_ = std::make_shared<Impl>(messenger,
      std::move(owner), std::move(program), std::move(support));
  if (impl_ && FL_IS_TEXTURE_REGISTRAR(textures)) {
    const auto weak = std::weak_ptr<Impl>(impl_);
    impl_->textures = std::make_unique<MonitorPreviewTextures>(textures,[weak] { if (const auto self = weak.lock()) self->Post(); });
  }
}
LinuxMonitorPreviewBridge::~LinuxMonitorPreviewBridge() {
  if (!Retire() && impl_) impl_->retirement_ready = {};
}
bool LinuxMonitorPreviewBridge::Retire() noexcept {
  const auto self = impl_;
  if (!self) return true;
  self->retirement_ready = on_retirement_ready;
  return self->Retire();
}
bool LinuxMonitorPreviewBridge::Handle(const flutter::MethodCall<Value>& call,
                                     std::unique_ptr<Result>& reply) noexcept {
  const auto self = impl_;
  const auto& method = call.method_name();
  if (method != "nonetLinuxPreviewCapabilities" && method != "nonetLinuxPreviewOpen" &&
      method != "nonetLinuxPreviewState" && method != "nonetLinuxPreviewStop" &&
      method != "nonetLinuxPreviewRasterDrained" && method != "nonetLinuxPreviewPlay" &&
      method != "nonetLinuxPreviewPause" && method != "nonetLinuxPreviewSeek" &&
      method != "nonetLinuxPreviewRate") return false;
  if (!self || !self->OnThread()) {
    if (reply) { auto owned = std::move(reply); owned->Error("nonet_playback_unavailable", "Local playback unavailable"); }
    return true;
  }
  try {
    if (method == "nonetLinuxPreviewCapabilities") {
      if (reply) {
        auto owned = std::move(reply);
        const auto capabilities = (self->textures && self->textures->Available() ? 3 : 1) |
            (MonitorPreviewOutput::RateAvailable() ? 4 : 0);
        owned->Success(Value(self->Available() ? capabilities : 0));
      }
      return true;
    }
    const auto* args = call.arguments() ? std::get_if<Map>(call.arguments()) : nullptr;
    const auto binding = args ? Parse(*args) : std::nullopt;
    if (!binding) {
      if (reply) { auto owned = std::move(reply); owned->Error("nonet_playback_unavailable", "Local playback unavailable"); }
      return true;
    }
    if (method == "nonetLinuxPreviewOpen") { self->Open(*args, *binding, reply); return true; }
    const auto selected = self->purpose;
    if (!selected || !(selected->binding == *binding)) {
      if (method == "nonetLinuxPreviewStop") Success(reply, binding->Proof(true));
      else Error(reply, *binding, true);
      return true;
    }
    if (method == "nonetLinuxPreviewRasterDrained") {
      const auto sentinel = Integer(*args,"drainTextureId");
      if (!selected->stopping || selected->stop || !sentinel || !selected->work->surface ||
          !selected->work->surface->Confirm(*sentinel)) { Error(reply,*binding,self->Released(selected)); return true; }
      selected->stop = std::move(reply);
      selected->work->Retry();
      if (selected->work->done.load()) self->Drain();
      return true;
    }
    if (method == "nonetLinuxPreviewStop") {
      if (selected->stop) { Error(reply, *binding, self->Released(selected)); return true; }
      selected->stop = std::move(reply);
      self->Stop(selected);
      if (selected->work->done.load()) self->Drain();
      return true;
    }
    if (method == "nonetLinuxPreviewState") {
      selected->work->output->Refresh();
      Success(reply, self->Proof(selected));
      return true;
    }
    if (!selected->started || selected->stopping || self->retired || selected->control) {
      Error(reply, *binding, self->Released(selected)); return true;
    }
    std::optional<std::uint64_t> command;
    if (method == "nonetLinuxPreviewPlay") command = selected->work->output->Play();
    else if (method == "nonetLinuxPreviewPause") command = selected->work->output->Pause();
    else if (method == "nonetLinuxPreviewSeek") {
      if (const auto position = Integer(*args, "positionUs"))
        command = selected->work->output->Seek(*position);
    } else if (const auto percent = Integer(*args, "ratePercent");
               percent && *percent >= 50 && *percent <= 200) {
      command = selected->work->output->SetRate(static_cast<std::int32_t>(*percent));
    }
    if (!command) { Error(reply, *binding, self->Released(selected)); return true; }
    selected->command = *command;
    selected->control = std::move(reply);
    self->Drain();
  } catch (...) {
    if (self->purpose) self->Stop(self->purpose);
    if (reply) { auto owned = std::move(reply); owned->Error("nonet_playback_unavailable", "Local playback unavailable"); }
  }
  return true;
}
}  // namespace nonet
