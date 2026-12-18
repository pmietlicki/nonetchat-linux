#include "voice_memo_input.h"
#include "local_monitor_pulse_server.h"
#include <chrono>

#include <algorithm>
#include <cerrno>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <string>
#include <sys/eventfd.h>
#include <unistd.h>
#include <utility>

#ifdef NONET_MONITOR_PULSE
#include <dlfcn.h>
#include <pulse/pulseaudio.h>
#endif

namespace nonet {
namespace {
#ifdef NONET_MONITOR_PULSE
constexpr unsigned kRate = 44100;
constexpr unsigned kBytesPerFrame = sizeof(std::int16_t);

// Use the same optional, public client library as the playback owner.
#define NONET_MEMO_PULSE_FUNCTIONS(X) \
  X(pa_mainloop_new) X(pa_mainloop_free) X(pa_mainloop_get_api) \
  X(pa_mainloop_run) X(pa_mainloop_quit) \
  X(pa_context_new) X(pa_context_unref) X(pa_context_connect) \
  X(pa_context_disconnect) X(pa_context_set_state_callback) \
  X(pa_context_get_state) X(pa_context_set_subscribe_callback) \
  X(pa_context_subscribe) X(pa_context_get_server_info) \
  X(pa_context_get_source_info_by_name) X(pa_operation_unref) \
  X(pa_stream_new) X(pa_stream_unref) X(pa_stream_connect_record) \
  X(pa_stream_disconnect) X(pa_stream_get_state) X(pa_stream_get_device_index) \
  X(pa_stream_get_sample_spec) X(pa_stream_is_suspended) X(pa_stream_cork) \
  X(pa_stream_set_state_callback) X(pa_stream_set_moved_callback) \
  X(pa_stream_set_suspended_callback) X(pa_stream_set_read_callback) \
  X(pa_stream_set_overflow_callback) X(pa_stream_peek) X(pa_stream_drop)

struct Pulse {
  void* library = nullptr;
#define NONET_MEMO_DECLARE(name) decltype(&::name) name = nullptr;
  NONET_MEMO_PULSE_FUNCTIONS(NONET_MEMO_DECLARE)
#undef NONET_MEMO_DECLARE

  Pulse() noexcept {
    library = ::dlopen("libpulse.so.0", RTLD_NOW | RTLD_LOCAL);
    if (!library) return;
#define NONET_MEMO_LOAD(name) \
    name = reinterpret_cast<decltype(name)>(::dlsym(library, #name)); \
    if (!name) { ::dlclose(library); library = nullptr; return; }
    NONET_MEMO_PULSE_FUNCTIONS(NONET_MEMO_LOAD)
#undef NONET_MEMO_LOAD
  }
  ~Pulse() { if (library) ::dlclose(library); }
};
#undef NONET_MEMO_PULSE_FUNCTIONS
#endif
}  // namespace

struct VoiceMemoInput::Impl {
  Impl(std::shared_ptr<LocalPcmQueue> queue, Changed changed)
      : queue(std::move(queue)), changed(std::move(changed)) {}

  const std::shared_ptr<LocalPcmQueue> queue;
  const Changed changed;
  mutable std::mutex mutex;
  VoiceMemoInputState state;
  int signal = -1;
  bool authorized = false;

#ifdef NONET_MONITOR_PULSE
  Pulse pulse;
  pa_mainloop* loop = nullptr;
  pa_mainloop_api* api = nullptr;
  pa_io_event* wake = nullptr;
  pa_context* context = nullptr;
  pa_stream* stream = nullptr;
  std::string source_name;
  std::uint32_t source_index = PA_INVALID_INDEX;
  bool subscribed = false, checking_default = false, check_again = false;
  bool stream_ready = false, uncork_requested = false, uncorked = false;
  std::chrono::steady_clock::time_point next_level;
#endif

  VoiceMemoInputState State() const noexcept {
    std::lock_guard<std::mutex> held(mutex);
    return state;
  }

  void Notify() noexcept {
    try { if (changed) changed(); } catch (...) {}
  }

  void WakeLocked() noexcept {
    if (signal >= 0) {
      const std::uint64_t one = 1;
      while (::write(signal, &one, sizeof(one)) < 0 && errno == EINTR) {}
    }
  }

  bool Admit() noexcept {
    const std::lock_guard<std::mutex> held(mutex);
    if (state.stopped || !state.prepared || authorized) return false;
    authorized = true;
    WakeLocked();
    return true;
  }

  void Stop(VoiceMemoInputFailure failure = VoiceMemoInputFailure::none) noexcept {
    const std::lock_guard<std::mutex> held(mutex);
    if (state.stopped) return;
    state.stopped = true;
    state.prepared = state.ready = false;
    state.peak = 0;
    state.failure = failure;
    WakeLocked();
  }

#ifdef NONET_MONITOR_PULSE
  bool Live() const noexcept { return !State().stopped; }

  void Operation(pa_operation* operation) noexcept {
    if (operation) pulse.pa_operation_unref(operation);
    else Stop(VoiceMemoInputFailure::capture);
  }

  void Read() noexcept {
    while (State().ready) {
      const void* pcm = nullptr;
      std::size_t bytes = 0;
      if (pulse.pa_stream_peek(stream, &pcm, &bytes) < 0) {
        Stop(VoiceMemoInputFailure::capture);
        return;
      }
      if (!bytes) return;
      auto failure = VoiceMemoInputFailure::none;
      bool measured = false;
      if (!pcm) {
        // Pulse uses a null pointer with positive length to report a hole.
        failure = VoiceMemoInputFailure::interrupted;
      } else if (bytes % kBytesPerFrame || bytes > kRate * kBytesPerFrame) {
        failure = VoiceMemoInputFailure::capture;
      } else {
        const std::lock_guard<std::mutex> held(mutex);
        if (!state.stopped) {
          if (queue->Push(pcm, 16, kRate, 1, bytes / kBytesPerFrame) !=
              LocalPcmAdmission::accepted) {
            failure = VoiceMemoInputFailure::queue;
          } else {
            const auto* raw = static_cast<const std::uint8_t*>(pcm);
            int peak = 0;
            for (std::size_t index = 0; index < bytes; index += kBytesPerFrame) {
              std::int16_t sample = 0;
              std::memcpy(&sample, raw + index, sizeof(sample));
              peak = std::max(peak, std::abs(int(sample)));
            }
            state.peak = peak;
            measured = true;
          }
        }
      }
      if (pulse.pa_stream_drop(stream) < 0 &&
          failure == VoiceMemoInputFailure::none)
        failure = VoiceMemoInputFailure::capture;
      if (failure != VoiceMemoInputFailure::none) {
        Stop(failure);
        return;
      }
      if (measured) {
        const auto now = std::chrono::steady_clock::now();
        if (now >= next_level) {
          next_level = now + std::chrono::milliseconds(100);
          Notify();
        }
      }
    }
  }

  void OpenStream(const pa_source_info* info, int terminal) noexcept {
    if (!Live()) return;
    if (terminal < 0 || (terminal > 0 && !stream)) {
      Stop(VoiceMemoInputFailure::unavailable);
      return;
    }
    if (terminal > 0) return;
    if (!info || !info->name || info->name != source_name || stream ||
        info->index == PA_INVALID_INDEX || info->monitor_of_sink != PA_INVALID_INDEX) {
      Stop(VoiceMemoInputFailure::unavailable);
      return;
    }
    source_index = info->index;
    const pa_sample_spec sample{PA_SAMPLE_S16NE, kRate, 1};
    stream = pulse.pa_stream_new(context, "NoNetChat recording", &sample, nullptr);
    if (!stream) { Stop(VoiceMemoInputFailure::unavailable); return; }
    pulse.pa_stream_set_state_callback(stream, [](pa_stream*, void* data) {
      static_cast<Impl*>(data)->StreamState();
    }, this);
    pulse.pa_stream_set_moved_callback(stream, [](pa_stream* stream, void* data) {
      auto& self = *static_cast<Impl*>(data);
      if (self.pulse.pa_stream_get_device_index(stream) != self.source_index)
        self.Stop(VoiceMemoInputFailure::source_changed);
    }, this);
    pulse.pa_stream_set_suspended_callback(stream, [](pa_stream* stream, void* data) {
      auto& self = *static_cast<Impl*>(data);
      if (self.State().ready && self.pulse.pa_stream_is_suspended(stream) != 0)
        self.Stop(VoiceMemoInputFailure::interrupted);
    }, this);
    pulse.pa_stream_set_overflow_callback(stream, [](pa_stream*, void* data) {
      static_cast<Impl*>(data)->Stop(VoiceMemoInputFailure::interrupted);
    }, this);
    pulse.pa_stream_set_read_callback(stream, [](pa_stream*, std::size_t, void* data) {
      static_cast<Impl*>(data)->Read();
    }, this);
    const auto unset = std::numeric_limits<std::uint32_t>::max();
    const pa_buffer_attr buffers{kRate * kBytesPerFrame, unset, unset, unset, unset};
    const auto flags = static_cast<pa_stream_flags_t>(PA_STREAM_START_CORKED | PA_STREAM_DONT_MOVE);
    if (pulse.pa_stream_connect_record(stream, source_name.c_str(), &buffers, flags) < 0)
      Stop(VoiceMemoInputFailure::unavailable);
  }

  void CheckDefault() noexcept {
    if (!subscribed || !Live()) return;
    if (checking_default) { check_again = true; return; }
    checking_default = true;
    Operation(pulse.pa_context_get_server_info(context, [](pa_context*, const pa_server_info* info,
                                                          void* data) {
      static_cast<Impl*>(data)->DefaultChecked(info);
    }, this));
  }

  void DefaultChecked(const pa_server_info* info) noexcept {
    checking_default = false;
    if (!Live()) return;
    if (!info || !info->default_source_name || !*info->default_source_name) {
      Stop(VoiceMemoInputFailure::unavailable);
      return;
    }
    if (!source_name.empty() && source_name != info->default_source_name) {
      Stop(VoiceMemoInputFailure::source_changed);
      return;
    }
    if (source_name.empty()) {
      try { source_name = info->default_source_name; }
      catch (...) { Stop(VoiceMemoInputFailure::capture); return; }
      Operation(pulse.pa_context_get_source_info_by_name(context, source_name.c_str(),
          [](pa_context*, const pa_source_info* source, int terminal, void* data) {
            static_cast<Impl*>(data)->OpenStream(source, terminal);
          }, this));
    }
    if (std::exchange(check_again, false)) { CheckDefault(); return; }
    if (!stream_ready) return;
    if (!uncork_requested) {
      bool prepared_now, admit;
      {
        const std::lock_guard<std::mutex> held(mutex);
        if (state.stopped) return;
        prepared_now = !std::exchange(state.prepared, true);
        admit = authorized;
      }
      if (prepared_now) Notify();
      if (!admit) return;
      uncork_requested = true;
      Operation(pulse.pa_stream_cork(stream, 0, [](pa_stream*, int ok, void* data) {
        auto& self = *static_cast<Impl*>(data);
        if (!ok) { self.Stop(VoiceMemoInputFailure::capture); return; }
        self.uncorked = true;
        self.CheckDefault();
      }, this));
    } else if (uncorked) {
      {
        const std::lock_guard<std::mutex> held(mutex);
        if (state.stopped || state.ready) return;
        state.ready = true;
      }
      Notify();
      Read();
    }
  }

  void StreamState() noexcept {
    if (!Live()) return;
    switch (pulse.pa_stream_get_state(stream)) {
      case PA_STREAM_READY: {
        const auto* sample = pulse.pa_stream_get_sample_spec(stream);
        if (!sample || sample->format != PA_SAMPLE_S16NE ||
            sample->rate != kRate || sample->channels != 1 ||
            pulse.pa_stream_get_device_index(stream) != source_index) {
          Stop(VoiceMemoInputFailure::unavailable);
          return;
        }
        stream_ready = true;
        CheckDefault();
        break;
      }
      case PA_STREAM_FAILED:
      case PA_STREAM_TERMINATED: Stop(VoiceMemoInputFailure::interrupted); break;
      default: break;
    }
  }

  void ContextState() noexcept {
    if (!Live()) return;
    switch (pulse.pa_context_get_state(context)) {
      case PA_CONTEXT_READY: {
        pulse.pa_context_set_subscribe_callback(context,
            [](pa_context*, pa_subscription_event_type_t event, std::uint32_t index, void* data) {
              auto& self = *static_cast<Impl*>(data);
              const auto facility = event & PA_SUBSCRIPTION_EVENT_FACILITY_MASK;
              const auto type = event & PA_SUBSCRIPTION_EVENT_TYPE_MASK;
              if (facility == PA_SUBSCRIPTION_EVENT_SERVER) self.CheckDefault();
              if (facility == PA_SUBSCRIPTION_EVENT_SOURCE && type == PA_SUBSCRIPTION_EVENT_REMOVE &&
                  index == self.source_index) self.Stop(VoiceMemoInputFailure::source_changed);
            }, this);
        const auto mask = static_cast<pa_subscription_mask_t>(
            PA_SUBSCRIPTION_MASK_SERVER | PA_SUBSCRIPTION_MASK_SOURCE);
        Operation(pulse.pa_context_subscribe(context, mask, [](pa_context*, int ok, void* data) {
          auto& self = *static_cast<Impl*>(data);
          if (ok) {
            self.subscribed = true;
            self.CheckDefault();
          } else self.Stop(VoiceMemoInputFailure::unavailable);
        }, this));
        break;
      }
      case PA_CONTEXT_FAILED:
      case PA_CONTEXT_TERMINATED: Stop(VoiceMemoInputFailure::unavailable); break;
      default: break;
    }
  }

  void Capture() {
    const auto endpoint = LocalMonitorPulseServer([](const char* key) {
      const auto* value = ::getenv(key);
      return value ? std::string(value) : std::string();
    });
    if (!endpoint || !pulse.library || !queue) {
      Stop(VoiceMemoInputFailure::unavailable);
      return;
    }
    {
      const std::lock_guard<std::mutex> held(mutex);
      if (state.stopped) return;
      signal = ::eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
    }
    if (signal < 0 || !(loop = pulse.pa_mainloop_new())) {
      Stop(VoiceMemoInputFailure::unavailable);
      return;
    }
    api = pulse.pa_mainloop_get_api(loop);
    wake = api->io_new(api, signal, PA_IO_EVENT_INPUT,
        [](pa_mainloop_api*, pa_io_event*, int fd, pa_io_event_flags_t, void* data) {
          auto& self = *static_cast<Impl*>(data);
          std::uint64_t events;
          ssize_t count;
          do { count = ::read(fd, &events, sizeof(events)); } while (count < 0 && errno == EINTR);
          if (!self.Live()) self.pulse.pa_mainloop_quit(self.loop, 0);
          else if (count == static_cast<ssize_t>(sizeof(events))) self.CheckDefault();
          else if (count >= 0 || errno != EAGAIN) self.Stop(VoiceMemoInputFailure::capture);
        }, this);
    if (!wake || !(context = pulse.pa_context_new(api, "NoNetChat"))) {
      Stop(VoiceMemoInputFailure::unavailable);
      return;
    }
    pulse.pa_context_set_state_callback(context, [](pa_context*, void* data) {
      static_cast<Impl*>(data)->ContextState();
    }, this);
    if (!Live()) return;
    if (pulse.pa_context_connect(context, endpoint->c_str(), PA_CONTEXT_NOAUTOSPAWN, nullptr) < 0) {
      Stop(VoiceMemoInputFailure::unavailable);
      return;
    }
    int result = 0;
    if (pulse.pa_mainloop_run(loop, &result) < 0 || result || Live())
      Stop(VoiceMemoInputFailure::capture);
  }

  void ClosePulse() noexcept {
    if (stream) {
      pulse.pa_stream_set_read_callback(stream, nullptr, nullptr);
      pulse.pa_stream_set_state_callback(stream, nullptr, nullptr);
      pulse.pa_stream_set_moved_callback(stream, nullptr, nullptr);
      pulse.pa_stream_set_suspended_callback(stream, nullptr, nullptr);
      pulse.pa_stream_set_overflow_callback(stream, nullptr, nullptr);
      pulse.pa_stream_disconnect(stream);
      pulse.pa_stream_unref(stream);
    }
    if (context) {
      pulse.pa_context_set_state_callback(context, nullptr, nullptr);
      pulse.pa_context_set_subscribe_callback(context, nullptr, nullptr);
      pulse.pa_context_disconnect(context);
      pulse.pa_context_unref(context);
    }
    if (wake) api->io_free(wake);
    if (loop) pulse.pa_mainloop_free(loop);
  }
#endif

  void Run() noexcept {
    {
      const std::lock_guard<std::mutex> held(mutex);
      if (state.started) return;
      state.started = true;
    }
#ifdef NONET_MONITOR_PULSE
    try { if (Live()) Capture(); }
    catch (...) { Stop(VoiceMemoInputFailure::capture); }
    ClosePulse();
#else
    Stop(VoiceMemoInputFailure::unavailable);
#endif
    {
      const std::lock_guard<std::mutex> held(mutex);
      const int original = std::exchange(signal, -1);
      const bool closed = original < 0 || ::close(original) == 0;
      state.released = closed;
      if (!closed && state.failure == VoiceMemoInputFailure::none)
        state.failure = VoiceMemoInputFailure::drain;
    }
    Notify();
  }
};

VoiceMemoInput::VoiceMemoInput(std::shared_ptr<LocalPcmQueue> queue, Changed changed)
    : impl_(std::make_shared<Impl>(std::move(queue), std::move(changed))) {}
VoiceMemoInput::~VoiceMemoInput() { impl_->Stop(); }

bool VoiceMemoInput::Available() noexcept {
#ifdef NONET_MONITOR_PULSE
  return Pulse{}.library != nullptr;
#else
  return false;
#endif
}

void VoiceMemoInput::Run() noexcept {
  const auto original = impl_;  // Keep the callback target and its queue alive through closure.
  original->Run();
}
bool VoiceMemoInput::Admit() noexcept { return impl_->Admit(); }
void VoiceMemoInput::Stop() noexcept { impl_->Stop(); }
VoiceMemoInputState VoiceMemoInput::State() const noexcept { return impl_->State(); }
}  // namespace nonet
