#include "monitor_recording_bridge_linux.h"
#include "monitor_recording_support.h"

#include <fcntl.h>
#include <pthread.h>
#include <unistd.h>
#include <limits.h>

#include <algorithm>
#include <condition_variable>
#include <limits>
#include <mutex>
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
  const auto* value = Field(map, key);
  const auto* text = value ? std::get_if<std::string>(value) : nullptr;
  return text ? *text : std::string();
}
std::optional<std::int64_t> Integer(const Map& map, const char* key) {
  const auto* value = Field(map, key);
  if (value) {
    if (const auto* number = std::get_if<std::int32_t>(value)) return *number;
    if (const auto* number = std::get_if<std::int64_t>(value)) return *number;
  }
  return std::nullopt;
}
bool Token(const std::string& value) {
  return value.size() == 24 && value.find_first_not_of(
      "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789-_") == std::string::npos;
}
bool Hash(const std::string& value) {
  return value.size() == 64 && value.find_first_not_of("0123456789abcdef") == std::string::npos;
}
bool Account(const std::string& value) {
  if (value.empty() || value.find('\0') != std::string::npos ||
      !g_utf8_validate(value.data(), value.size(), nullptr)) return false;
  glong length = 0;
  g_autofree auto* units = g_utf8_to_utf16(value.data(), value.size(), nullptr, &length, nullptr);
  return units && length > 0 && length <= 256;
}
std::string Digest(const std::string& text) {
  g_autofree auto* digest = g_compute_checksum_for_data(G_CHECKSUM_SHA256,
      reinterpret_cast<const guchar*>(text.data()), text.size());
  return digest ? digest : "";
}
struct Binding {
  std::int32_t id;
  std::string token, file;
  LinuxRecordingDisclosure disclosure;
  std::string kind;
  bool operator==(const Binding& other) const {
    return id == other.id && token == other.token && file == other.file && disclosure == other.disclosure && kind == other.kind;
  }
  Map Proof(bool released = false) const {
    return {{Value("version"), Value(4)}, {Value("recorderId"), Value(id)},
      {Value("nonetToken"), Value(token)}, {Value("fileId"), Value(file)},
      {Value("recordingKind"), Value(kind)},
      {Value("localMediaToken"), Value(disclosure.token)},
      {Value("localMediaAccount"), Value(disclosure.account)},
      {Value("localRecordingToken"), Value(disclosure.recording)},
      {Value("released"), Value(released)}};
  }
};
std::optional<Binding> Parse(const Map& map) {
  const auto id = Integer(map, "recorderId");
  Binding result{0, Text(map, "nonetToken"), Text(map, "fileId"),
      {Text(map, "localMediaToken"), Text(map, "localMediaAccount"), Text(map, "localRecordingToken")}, Text(map, "recordingKind")};
  if (Integer(map, "version") != 4 || result.kind.empty() || !id || *id < 0 ||
      *id >= std::numeric_limits<std::int32_t>::max() || !Token(result.token) || !Token(result.file) ||
      !Token(result.disclosure.token) || !Token(result.disclosure.recording) || !Account(result.disclosure.account)) return {};
  result.disclosure.kind = result.kind;
  result.id = static_cast<std::int32_t>(*id);
  return result;
}
struct ReadBinding {
  std::string token, file, kind;
  bool memo = false, recover_memo = false;
  bool operator==(const ReadBinding& other) const {
    return token == other.token && file == other.file && kind == other.kind &&
        memo == other.memo && recover_memo == other.recover_memo;
  }
  Map Proof(bool released = false) const {
    Map proof{{Value("version"), Value(3)}, {Value("requestToken"), Value(token)},
      {Value("fileId"), Value(file)}, {Value("recordingKind"), Value(kind)}, {Value("released"), Value(released)}};
    if (memo) proof[Value("filePurpose")] = Value("voiceMemo");
    if (recover_memo) proof[Value("recoverMemoPrefix")] = Value(true);
    return proof;
  }
};
std::optional<ReadBinding> ParseRead(const Map& map) {
  ReadBinding value{Text(map, "requestToken"), Text(map, "fileId"), Text(map, "recordingKind")};
  if (Integer(map, "version") != 3 || !Token(value.token) || !Token(value.file) ||
      (value.kind != "audio" && value.kind != "audioVideo")) return {};
  if (Field(map, "filePurpose")) {
    if (Text(map, "filePurpose") != "voiceMemo" || value.kind != "audio") return {};
    value.memo = true;
  }
  if (const auto* recovery = Field(map, "recoverMemoPrefix")) {
    const auto* requested = std::get_if<bool>(recovery);
    if (!value.memo || !requested || !*requested) return {};
    value.recover_memo = true;
  }
  return value;
}
void ReadError(std::unique_ptr<Result>& reply, const ReadBinding& binding, bool released) noexcept {
  if (!reply) return;
  auto call = std::move(reply);
  try { call->Error("nonet_inspection_unavailable", "Local inspection unavailable", Value(binding.Proof(released))); }
  catch (...) {}
}
void Error(std::unique_ptr<Result>& reply, const Binding& binding, bool released) noexcept {
  if (!reply) return;
  auto call = std::move(reply);
  try { call->Error("nonet_recording_unavailable", "Local recording unavailable", Value(binding.Proof(released))); }
  catch (...) {}
}
void Success(std::unique_ptr<Result>& reply, Map value) noexcept {
  if (!reply) return;
  auto call = std::move(reply);
  try { call->Success(Value(std::move(value))); } catch (...) {}
}

struct Work {
  MonitorCodecProgram program;
  MonitorMediaOutput output;
  std::optional<MonitorMediaInput> input;
  std::shared_ptr<MonitorReceivedMedia> media;
  MonitorCodecProcess process;
  std::function<void()> notify;
  std::mutex decision_mutex;
  std::condition_variable decision_changed;
  bool decided = false, admitted = false, recover_memo = false;
  std::atomic<bool> ready{false}, done{false}, failed{false};
  MonitorCodecFinished result;
  int ownership = -1;
  bool ownership_closed = true; // No borrowed description has been duplicated yet.
  pthread_t thread{};
  bool launched = false, joined = false, join_failed = false, retry_finish = false;

  void Notify() noexcept { try { const auto callback = notify; if (callback) callback(); } catch (...) {} }
  void Decide(bool value) noexcept {
    std::lock_guard<std::mutex> held(decision_mutex);
    if (!decided) { decided = true; admitted = value; }
    decision_changed.notify_all();
  }
  void Stop(bool cancel) noexcept {
    if (media) media->Seal();
    Decide(false);
    if (cancel) { failed.store(true); process.Interrupt(); }
  }
  void CloseOwnership() noexcept {
    const auto descriptor = std::exchange(ownership, -1);
    if (descriptor < 0) return;
    // Never retry this integer after close, including EINTR: it may be reused.
    ownership_closed = ::close(descriptor) == 0;
  }
  void Run() noexcept {
    try {
      if (!retry_finish) {
        if (input) {
          const auto opened = recover_memo ? process.InspectMemoPrefix(program, *input) :
                                            process.Inspect(program, *input);
          if (!opened) failed.store(true);
        } else {
          const bool opened = process.Start(program, output);
          ready.store(opened);
          if (opened) {
            Notify();
            std::unique_lock<std::mutex> held(decision_mutex);
            decision_changed.wait(held, [&] { return decided; });
            const bool run = admitted;
            held.unlock();
            if (run) {
              if (!media->Drain(process)) failed.store(true);
            } else { failed.store(true); }
          } else { failed.store(true); }
        }
      }
    } catch (...) { failed.store(true); process.Interrupt(); }
    result = process.Finish();
    CloseOwnership();
    done.store(true); // Publish result/descriptor closure before notifying UI.
    Notify();
  }
  bool Launch() noexcept {
    if (::pthread_create(&thread, nullptr, [](void* data) -> void* {
          static_cast<Work*>(data)->Run(); return nullptr;
        }, this)) {
      failed.store(true);
      CloseOwnership();
      if (!retry_finish) result.released = true; // Initial launch submitted no helper authority.
      done.store(true);
      return false;
    }
    launched = true;
    return true;
  }
  bool Join() noexcept {
    if (!done.load()) return false;
    if (!launched) return ownership_closed;
    if (joined) return true;
    if (join_failed) return false;
    // No IO is pending after done. Join proves that the actual worker has left,
    // not just that it posted a reply or wrote a file.
    if (::pthread_join(thread, nullptr)) { join_failed = true; return false; }
    joined = true;
    return true;
  }
  bool RetryFinish() noexcept {
    // An explicit Stop/close can retry the original PIDFD drain, on a worker.
    // Never reopen the file, reattach the source, repeat a raw-fd close or
    // reuse an unproven pthread identity. There is no timer/retry spin.
    if (!done.load() || result.released || !Join()) return false;
    retry_finish = true;
    done.store(false);
    launched = joined = false;
    return Launch();
  }
};
struct Purpose {
  Binding binding;
  std::shared_ptr<void> engine;
  std::shared_ptr<LinuxRecordingPermission> permission;
  std::shared_ptr<Work> work;
  std::unique_ptr<MonitorReceivedSource> source;
  std::unique_ptr<Result> start, stop;
  bool deciding = false, started = false, stopping = false, failed = false, source_closed = false;
  // Exceptional drain keeps this original purpose/graph, not a raw fd retry.
  std::shared_ptr<Purpose> retained;
};
struct ReadPurpose {
  ReadBinding binding;
  std::shared_ptr<void> engine;
  std::shared_ptr<Work> work;
  std::unique_ptr<Result> start, stop;
  bool stopping = false;
  std::shared_ptr<ReadPurpose> retained;
};
}  // namespace

struct LinuxMonitorRecordingBridge::Impl : std::enable_shared_from_this<Impl> {
  FlBinaryMessenger* messenger;
  GMainContext* context;
  const std::thread::id ui = std::this_thread::get_id();
  MonitorReceivedSource::PeerForId resolver;
  EngineOwner retain_engine;
  MonitorCodecProgram program;
  Support support;
  std::shared_ptr<Purpose> purpose;
  std::shared_ptr<ReadPurpose> reader;
  std::function<void()> retirement_ready;
  std::mutex post_mutex;
  GSource* scheduled = nullptr;
  bool retired = false;
  Impl(FlBinaryMessenger* core, MonitorReceivedSource::PeerForId lookup, EngineOwner owner,
       MonitorCodecProgram binary, Support directory)
      : messenger(FL_BINARY_MESSENGER(g_object_ref(core))),
        context(g_main_context_ref_thread_default()), resolver(std::move(lookup)),
        retain_engine(std::move(owner)), program(std::move(binary)),
        support(directory ? std::move(directory) : Support(MonitorRecordingSupportDirectory)) {}
  ~Impl() {
    if (scheduled) { g_source_destroy(scheduled); g_source_unref(scheduled); }
    g_main_context_unref(context); g_object_unref(messenger);
  }
  bool OnThread() const noexcept { return std::this_thread::get_id() == ui; }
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
      g_source_attach(scheduled, context);
    } catch (...) { /* No reply or release proof is fabricated on failure. */ }
  }
  bool Available() {
    return !retired && resolver && retain_engine && !program.path.empty() &&
        program.bytes && MonitorCodecProcess::Available() && LinuxRecordingPermissionFor(messenger);
  }
  bool ReadAvailable() {
    return !retired && retain_engine && !program.path.empty() && program.bytes && MonitorCodecProcess::Available();
  }
  bool ReadReleased(const std::shared_ptr<ReadPurpose>& selected) {
    if (!selected->work->done.load() || !selected->work->Join()) return false;
    const bool released = selected->work->result.released && selected->work->ownership_closed;
    if (released) { selected->engine.reset(); selected->retained.reset(); }
    return released;
  }
  void StopRead(const std::shared_ptr<ReadPurpose>& selected) {
    selected->stopping = true;
    selected->work->Stop(true);
    selected->work->RetryFinish();
    if (!ReadReleased(selected)) selected->retained = selected;
  }
  void DrainRead() {
    const auto selected = reader;
    if (!selected || !selected->work->done.load()) return;
    const bool released = ReadReleased(selected);
    const auto& result = selected->work->result;
    if (selected->start) {
      if (released && !retired && !selected->stopping && !selected->work->failed.load() && result.received &&
          result.failure == MonitorCodecProcessFailure::none && result.inspected && result.inspected->valid &&
          result.inspected->file.released && result.inspected->file.valid) {
        const auto& value = *result.inspected;
        auto proof = selected->binding.Proof(true);
        proof[Value("codec")] = Value("audio/mp4a-latm");
        proof[Value("bytes")] = Value(static_cast<std::int64_t>(
            selected->binding.recover_memo ? value.recovered_bytes : value.file.bytes));
        proof[Value("durationUs")] = Value(value.duration_us);
        proof[Value("sampleRate")] = Value(static_cast<std::int64_t>(value.sample_rate));
        proof[Value("channels")] = Value(static_cast<std::int64_t>(value.channels));
        proof[Value("firstSampleUs")] = Value(value.first_audio_us);
        proof[Value("secondSampleUs")] = Value(value.second_audio_us);
        proof[Value("endSampleUs")] = Value(value.last_audio_us);
        proof[Value("sha256")] = Value(value.sha256);
        if (selected->binding.recover_memo) {
          proof[Value("sourceBytes")] = Value(static_cast<std::int64_t>(value.file.bytes));
          proof[Value("recoveredSha256")] = Value(value.recovered_sha256);
          proof[Value("repairFormat")] = Value("prefixOnly");
        }
        if (selected->binding.kind == "audioVideo") {
          proof[Value("videoCodec")] = Value("video/vp8");
          proof[Value("videoFrames")] = Value(static_cast<std::int64_t>(value.video_frames));
          proof[Value("firstFrameUs")] = Value(value.first_video_us);
          proof[Value("secondFrameUs")] = Value(value.second_video_us);
          proof[Value("endFrameUs")] = Value(value.last_video_us);
        }
        Success(selected->start, std::move(proof));
      } else ReadError(selected->start, selected->binding, released);
    }
    Success(selected->stop, selected->binding.Proof(released));
    if (!released) selected->retained = selected;
  }
  void StartRead(const Map& args, const ReadBinding& binding, std::unique_ptr<Result>& reply) {
    if (!ReadAvailable()) { ReadError(reply, binding, true); return; }
    if (reader) {
      if (reader->binding == binding) { ReadError(reply, binding, ReadReleased(reader)); return; }
      if (!ReadReleased(reader)) { ReadError(reply, binding, true); return; }
    }
    const auto budget = Integer(args, "fileBudget"), fd = Integer(args, "fileLock"), bytes = Integer(args, "bytes");
    const auto account = Text(args, "fileAccount"), digest = Text(args, "fileBinding"),
        hash = Text(args, "sha256"), path = Text(args, "path");
    if (!budget || *budget <= 0 || static_cast<std::uint64_t>(*budget) > MonitorRecordingFile::max_bytes ||
        !bytes || *bytes <= 0 || *bytes > *budget || !fd || *fd < 0 || *fd > std::numeric_limits<int>::max() ||
        !Hash(account) || !Hash(digest) || !Hash(hash) || path.empty() || path.front() != '/' ||
        path.size() >= PATH_MAX || path.find('\0') != std::string::npos) {
      ReadError(reply, binding, true); return;
    }
    auto selected = std::make_shared<ReadPurpose>();
    selected->binding = binding; selected->engine = retain_engine();
    const auto root = support();
    if (!selected->engine || root.empty()) { ReadError(reply, binding, true); return; }
    selected->work = std::make_shared<Work>();
    selected->work->program = program;
    selected->work->recover_memo = binding.recover_memo;
    const auto container = binding.memo ? MonitorRecordingContainer::voice_memo_m4a :
        binding.kind == "audioVideo" ? MonitorRecordingContainer::audio_video_matroska :
                                       MonitorRecordingContainer::audio_m4a;
    selected->work->output = {root, account, binding.file, digest, path, container,
                              static_cast<std::uint64_t>(*budget), -1};
    selected->work->input = MonitorMediaInput{selected->work->output, static_cast<std::uint64_t>(*bytes), hash};
    const auto weak = weak_from_this();
    selected->work->notify = [weak] { if (const auto self = weak.lock()) self->Post(); };
    const auto flags = ::fcntl(static_cast<int>(*fd), F_GETFD);
    if (flags < 0 || !(flags & FD_CLOEXEC)) { ReadError(reply, binding, true); return; }
    // Own the exact original lock description before asynchronous read/exec.
    const int owned = ::fcntl(static_cast<int>(*fd), F_DUPFD_CLOEXEC, 5);
    if (owned < 0) { ReadError(reply, binding, true); return; }
    selected->work->ownership = owned; selected->work->ownership_closed = false;
    selected->work->input->file.borrowed_ownership = owned;
    reader = selected; // Index before starting, even for a failing read.
    selected->start = std::move(reply);
    if (!selected->work->Launch()) Drain();
  }
  bool Permitted(const std::shared_ptr<Purpose>& selected) {
    return !retired && !selected->stopping && selected->permission &&
        selected->permission->Current(selected->binding.disclosure);
  }
  bool CloseSource(const std::shared_ptr<Purpose>& selected) {
    if (!selected->source_closed) selected->source_closed = !selected->source || selected->source->Close();
    return selected->source_closed;
  }
  bool Released(const std::shared_ptr<Purpose>& selected) {
    if (!selected->work->done.load() || !CloseSource(selected) || !selected->work->Join()) return false;
    const bool released = selected->work->result.released && selected->work->ownership_closed;
    if (released) {
      selected->source.reset();
      selected->engine.reset();
      selected->retained.reset();
    }
    return released;
  }
  bool Finalized(const std::shared_ptr<Purpose>& selected) {
    if (!selected->work->done.load()) return false;
    const auto& result = selected->work->result;
    return !selected->failed && !selected->work->failed.load() && result.received &&
        result.failure == MonitorCodecProcessFailure::none && result.written.file.released &&
        result.written.file.valid && result.written.failure == MonitorMediaWriteFailure::none;
  }
  const char* Completion(const std::shared_ptr<Purpose>& selected) {
    if (!selected->started || !Finalized(selected)) return nullptr;
    const auto& written = selected->work->result.written;
    if (written.byte_limit_reached) return "byteLimit";
    if (written.duration_limit_reached) return "durationLimit";
    if (written.queue_limit_reached) return "queueLimit";
    return nullptr;
  }
  void Stop(const std::shared_ptr<Purpose>& selected, bool cancel) {
    selected->stopping = true;
    if (cancel) selected->failed = true;
    CloseSource(selected);
    selected->work->Stop(cancel || !selected->started);
    selected->work->RetryFinish();
    if (!selected->source_closed) selected->retained = selected;
  }
  void Changed(const std::weak_ptr<LinuxRecordingPermission>& expected) {
    if (!OnThread()) return;
    const auto selected = purpose;
    if (!selected || selected->permission != expected.lock()) return;
    if (selected->stopping) {
      if (retired && selected->work->RetryFinish()) Post();
      return;
    }
    if (!Permitted(selected)) { Stop(selected, true); Post(); }
  }
  void DrainRecording() {
    if (!OnThread()) return;
    try {
      const auto selected = purpose;
      if (!selected) return;
      if (selected->work->done.load()) {
        CloseSource(selected);
        const bool released = Released(selected);
        Error(selected->start, selected->binding, released);
        if (selected->stop) {
          auto proof = selected->binding.Proof(released);
          proof[Value("finalized")] = Value(released && Finalized(selected));
          if (released) {
            if (const auto* reason = Completion(selected)) proof[Value("completion")] = Value(reason);
          }
          Success(selected->stop, std::move(proof));
        }
        if (!released) selected->retained = selected;
        return;
      }
      if (!selected->work->ready.load() || selected->deciding || selected->started || selected->stopping) return;
      if (!Permitted(selected)) { Stop(selected, true); return; }
      selected->deciding = true;
      const auto self = shared_from_this();
      selected->permission->ConfirmCurrent(selected->binding.disclosure, [self, selected](bool valid) {
        // GDBus completion is UI-bound; wrong-thread providers cannot reach SDK.
        if (!self->OnThread()) { selected->work->Stop(true); self->Post(); return; }
        selected->deciding = false;
        bool attached = false;
        try {
          attached = valid && self->purpose == selected && self->Permitted(selected) &&
              selected->source && selected->source->Current() && selected->source->Attach();
        } catch (...) {}
        if (!attached) { self->Stop(selected, true); return; }
        selected->started = true;
        selected->work->Decide(true);
        auto proof = selected->binding.Proof();
        proof[Value("started")] = Value(true);
        Success(selected->start, std::move(proof));
      });
    } catch (...) {
      if (purpose) Stop(purpose, true);
    }
  }
  void Drain() noexcept {
    if (!OnThread()) return;
    try {
      DrainRecording(); DrainRead();
      if (retired && (!purpose || Released(purpose)) && (!reader || ReadReleased(reader))) {
        const auto callback = retirement_ready;
        if (callback) callback();
      }
    } catch (...) {
      if (purpose) Stop(purpose, true);
      if (reader) StopRead(reader);
    }
  }
  void Start(const Map& args, const Binding& binding, std::unique_ptr<Result>& reply) {
    if (!Available()) { Error(reply, binding, true); return; }
    if (purpose) {
      if (purpose->binding == binding) { Error(reply, binding, Released(purpose)); return; }
      if (!Released(purpose)) { Error(reply, binding, true); return; }
    }
    const auto kind = Text(args, "recordingKind");
    const bool video = kind == "audioVideo";
    if ((!kind.empty() && kind != "audio" && !video) ||
        (video && (Text(args,"videoReceiverId").empty() || Text(args,"videoTrackId").empty())) ||
        (!video && (!Text(args,"videoReceiverId").empty() || !Text(args,"videoTrackId").empty()))) {
      Error(reply,binding,true); return;
    }
    const auto budget = Integer(args, "fileBudget"), descriptor = Integer(args, "fileLock");
    const auto account = Text(args, "fileAccount"), digest = Text(args, "fileBinding"), path = Text(args, "path");
    if (!budget || *budget <= 0 || static_cast<std::uint64_t>(*budget) > MonitorRecordingFile::max_bytes ||
        !descriptor || *descriptor < 0 || *descriptor > std::numeric_limits<int>::max() ||
        !Hash(account) || !Hash(digest) || account != Digest(binding.disclosure.account) ||
        path.empty() || path.front() != '/' || path.size() >= PATH_MAX || path.find('\0') != std::string::npos) {
      Error(reply, binding, true); return;
    }
    auto selected = std::make_shared<Purpose>();
    selected->binding = binding;
    selected->permission = LinuxRecordingPermissionFor(messenger);
    selected->engine = retain_engine();
    selected->work = std::make_shared<Work>();
    selected->work->program = program;
    selected->work->media = std::make_shared<MonitorReceivedMedia>();
    const auto weak = weak_from_this();
    const auto weak_purpose = std::weak_ptr<Purpose>(selected);
    selected->work->notify = [weak] { if (const auto self = weak.lock()) self->Post(); };
    selected->source = MonitorReceivedSource::Select(
        {Text(args, "peerConnectionId"), Text(args, "receiverId"), Text(args, "trackId"),
         video ? Text(args, "videoReceiverId") : "", video ? Text(args, "videoTrackId") : ""},
        resolver, [weak, weak_purpose] {
          const auto self = weak.lock(); const auto value = weak_purpose.lock();
          return self && value && self->Permitted(value);
        }, selected->engine, selected->work->media);
    if (!selected->source) { Error(reply, binding, true); return; }
    const auto support_root = support();
    if (support_root.empty()) { Error(reply, binding, true); return; }
    const auto fd = static_cast<int>(*descriptor);
    const auto flags = ::fcntl(fd, F_GETFD);
    if (flags < 0 || !(flags & FD_CLOEXEC)) { Error(reply, binding, true); return; }
    // Finish all potentially allocating preparation before owning a raw fd.
    selected->work->output = {support_root, account, binding.file, digest, path,
        video ? MonitorRecordingContainer::audio_video_matroska : MonitorRecordingContainer::audio_m4a, static_cast<std::uint64_t>(*budget), -1};
    selected->permission->on_changed = [weak, permission = std::weak_ptr<LinuxRecordingPermission>(selected->permission)] {
      if (const auto self = weak.lock()) self->Changed(permission);
    };
    // Duplicate while the synchronous handler still owns the loan. Reserved
    // child descriptors 0..4 follow MonitorCodecProcess's existing ABI.
    const int owned = ::fcntl(fd, F_DUPFD_CLOEXEC, 5);
    if (owned < 0) { Error(reply, binding, true); return; }
    selected->work->ownership = owned;
    selected->work->ownership_closed = false;
    selected->work->output.borrowed_ownership = owned;
    purpose = selected; // Index before any asynchronous native acquisition.
    selected->start = std::move(reply);
    if (!selected->work->Launch()) Drain();
  }
  bool Retire() noexcept {
    if (!OnThread()) return false;
    retired = true;
    try {
      bool write_closed = true, read_closed = true;
      if (purpose) {
        Stop(purpose, true); write_closed = Released(purpose);
        if (!write_closed) purpose->retained = purpose;
      }
      if (reader) { StopRead(reader); read_closed = ReadReleased(reader); }
      return write_closed && read_closed;
    } catch (...) { return false; }
  }
};

LinuxMonitorRecordingBridge::LinuxMonitorRecordingBridge(FlBinaryMessenger* messenger,
    MonitorReceivedSource::PeerForId resolver, EngineOwner owner, MonitorCodecProgram program, Support support) {
  if (FL_IS_BINARY_MESSENGER(messenger)) impl_ = std::make_shared<Impl>(messenger,
      std::move(resolver), std::move(owner), std::move(program), std::move(support));
}
LinuxMonitorRecordingBridge::~LinuxMonitorRecordingBridge() {
  if (!Retire() && impl_) {
    // Retained purposes own the original engine; never destroy its SDK under
    // a callback or pretend an uncertain fd/process is released.
    impl_->retirement_ready = {};
  }
}
bool LinuxMonitorRecordingBridge::Retire() noexcept {
  const auto self = impl_;
  if (!self) return true;
  self->retirement_ready = on_retirement_ready;
  return self->Retire();
}
void LinuxMonitorRecordingBridge::EngineDrained() noexcept {
  const auto self = impl_;
  if (!self || !self->OnThread()) return;
  try {
    const auto permission = LinuxRecordingPermissionFor(self->messenger);
    if (permission) permission->EngineDrained();
  } catch (...) {}
}
bool LinuxMonitorRecordingBridge::Handle(const flutter::MethodCall<Value>& call,
                                       std::unique_ptr<Result>& reply) noexcept {
  const auto self = impl_;
  const auto& method = call.method_name();
  if (method != "nonetLinuxRecordingCapabilities" && method != "nonetLinuxRecordingStart" &&
      method != "nonetLinuxRecordingState" && method != "nonetLinuxRecordingStop" &&
      method != "nonetLinuxInspectCapabilities" && method != "nonetLinuxInspectMedia" &&
      method != "nonetLinuxInspectMemoPrefix" && method != "nonetLinuxInspectStop") return false;
  if (!self || !self->OnThread()) {
    if (reply) { auto owned = std::move(reply); owned->Error("nonet_recording_unavailable", "Local recording unavailable"); }
    return true;
  }
  try {
    if (method == "nonetLinuxInspectCapabilities") {
      if (reply) { auto owned = std::move(reply); owned->Success(Value(self->ReadAvailable() ? 3 : 0)); }
      return true;
    }
    if (method == "nonetLinuxRecordingCapabilities") {
      if (reply) { auto owned = std::move(reply); owned->Success(Value(self->Available() ? 4 : 0)); }
      return true;
    }
    const auto* args = call.arguments() ? std::get_if<Map>(call.arguments()) : nullptr;
    if (method == "nonetLinuxInspectMedia" || method == "nonetLinuxInspectMemoPrefix" ||
        method == "nonetLinuxInspectStop") {
      const auto read = args ? ParseRead(*args) : std::nullopt;
      if (!read) {
        if (reply) { auto owned = std::move(reply); owned->Error("nonet_inspection_unavailable", "Local inspection unavailable"); }
        return true;
      }
      if (method != "nonetLinuxInspectStop") {
        if (read->recover_memo != (method == "nonetLinuxInspectMemoPrefix")) {
          ReadError(reply, *read, true);
        } else self->StartRead(*args, *read, reply);
        return true;
      }
      const auto selected = self->reader;
      if (!selected || !(selected->binding == *read)) { Success(reply, read->Proof(true)); return true; }
      if (selected->stop) { ReadError(reply, *read, self->ReadReleased(selected)); return true; }
      selected->stop = std::move(reply);
      self->StopRead(selected);
      if (selected->work->done.load()) self->Drain();
      return true;
    }
    const auto binding = args ? Parse(*args) : std::nullopt;
    if (!binding) {
      if (reply) { auto owned = std::move(reply); owned->Error("nonet_recording_unavailable", "Local recording unavailable"); }
      return true;
    }
    if (method == "nonetLinuxRecordingStart") { self->Start(*args, *binding, reply); return true; }
    const auto selected = self->purpose;
    if (!selected || !(selected->binding == *binding)) {
      if (method == "nonetLinuxRecordingStop") {
        auto proof = binding->Proof(true); proof[Value("finalized")] = Value(false); Success(reply, std::move(proof));
      } else Error(reply, *binding, true);
      return true;
    }
    if (method == "nonetLinuxRecordingStop") {
      if (selected->stop) { Error(reply, *binding, self->Released(selected)); return true; }
      selected->stop = std::move(reply);
      self->Stop(selected, false);
      if (selected->work->done.load()) self->Drain();
      return true;
    }
    const bool done = selected->work->done.load();
    const auto* completion = done ? self->Completion(selected) : nullptr;
    // A normally completed writer may already have drained/reset its source.
    // Its admission result remains readable; only Stop grants file closure.
    const bool current = self->Permitted(selected) &&
        (completion || (selected->source && selected->source->Current()));
    if (!current && !selected->stopping && !done) self->Stop(selected, true);
    const bool released = self->Released(selected);
    auto proof = binding->Proof(released);
    proof[Value("active")] = Value(current && selected->started && !selected->stopping && !done);
    proof[Value("failed")] = Value(selected->failed || selected->work->failed.load() || !current);
    proof[Value("finalized")] = Value(done && self->Finalized(selected));
    if (completion) proof[Value("completion")] = Value(completion);
    Success(reply, std::move(proof));
  } catch (...) {
    if (method.rfind("nonetLinuxInspect", 0) == 0) {
      if (self->reader) self->StopRead(self->reader);
    } else if (self->purpose) self->Stop(self->purpose, true);
    if (reply) { auto owned = std::move(reply); owned->Error("nonet_recording_unavailable", "Local recording unavailable"); }
  }
  return true;
}

}  // namespace nonet
