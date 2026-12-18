#include "monitor_preview_output.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cerrno>
#include <condition_variable>
#include <cstdlib>
#include <fcntl.h>
#include <limits>
#include <mutex>
#include <pthread.h>
#include <sys/eventfd.h>
#include <unistd.h>
#include <utility>

#ifdef NONET_MONITOR_PULSE
#include <dlfcn.h>
#include <pulse/pulseaudio.h>
#include <pulse/rtclock.h>
#endif

namespace nonet {
namespace {
#ifdef NONET_MONITOR_PULSE
// Public API only. A missing system library disables this optional preview,
// never app startup. No private ABI or bundled replacement of the audio server.
#define NONET_PULSE_FUNCTIONS(X) \
  X(pa_mainloop_new) X(pa_mainloop_free) X(pa_mainloop_get_api) \
  X(pa_mainloop_run) X(pa_mainloop_quit) \
  X(pa_context_new) X(pa_context_unref) X(pa_context_set_state_callback) \
  X(pa_context_get_state) X(pa_context_connect) X(pa_context_disconnect) \
  X(pa_stream_new) X(pa_stream_unref) X(pa_stream_set_state_callback) \
  X(pa_stream_set_moved_callback) X(pa_stream_set_suspended_callback) \
  X(pa_stream_get_device_index) X(pa_stream_is_suspended) \
  X(pa_stream_set_write_callback) X(pa_stream_get_state) \
  X(pa_stream_connect_playback) X(pa_stream_disconnect) X(pa_stream_write) \
  X(pa_stream_writable_size) X(pa_stream_cork) X(pa_stream_flush) \
  X(pa_stream_drain) X(pa_stream_get_latency) X(pa_stream_get_timing_info) X(pa_stream_update_timing_info) \
  X(pa_operation_cancel) X(pa_operation_unref) \
  X(pa_context_rttime_new) X(pa_rtclock_now)
struct Pulse {
  void* library = nullptr;
  decltype(&::pa_stream_update_sample_rate) update_rate = nullptr;
#define NONET_PULSE_DECLARE(name) decltype(&::name) name = nullptr;
  NONET_PULSE_FUNCTIONS(NONET_PULSE_DECLARE)
#undef NONET_PULSE_DECLARE
  Pulse() noexcept {
    library = ::dlopen("libpulse.so.0", RTLD_NOW | RTLD_LOCAL);
    if (!library) return;
#define NONET_PULSE_LOAD(name) \
    name = reinterpret_cast<decltype(name)>(::dlsym(library, #name)); \
    if (!name) { ::dlclose(library); library = nullptr; return; }
    NONET_PULSE_FUNCTIONS(NONET_PULSE_LOAD)
#undef NONET_PULSE_LOAD
    update_rate = reinterpret_cast<decltype(update_rate)>(
        ::dlsym(library, "pa_stream_update_sample_rate"));
  }
  ~Pulse() { if (library) ::dlclose(library); }
};
#undef NONET_PULSE_FUNCTIONS
#endif
}  // namespace

struct MonitorPreviewOutput::Impl {
  enum class Kind { play, pause, seek, rate };
  struct Command { Kind kind; std::int64_t position; std::uint64_t id; };
  explicit Impl(Changed value, Image output, RetireImage retirement) : changed(std::move(value)), image(std::move(output)), retire_image(std::move(retirement)) {}
  const Changed changed;
  const Image image;
  const RetireImage retire_image;
  std::optional<MonitorDecodedVideo> future_video;
  std::shared_ptr<const MonitorDecodedVideo> shown_video;
  bool audio_video = false, video_eof = false, audio_drained = false, poster = false;
  bool variable_rate = false, rate_timing_pending = false;
  std::uint32_t audio_rate = 16000;
  std::int64_t audio_origin = 0, output_sample = 0, output_end_sample = 0;
  mutable std::mutex mutex;
  MonitorPreviewState state, local;
  std::optional<Command> pending, active;
  std::atomic<bool> stopping{false}, paused{true};
  int signal = -1, ownership = -1;
  bool ran = false, ownership_closed = true, signal_closed = true;
  std::atomic<bool> run_finished{false};
  Impl* retained_next = nullptr;
  MonitorCodecProcess decoder;
  MonitorCodecProgram program;
  MonitorMediaInput input;
  std::mutex decoder_mutex;
  std::condition_variable decoder_changed;
  enum class Decode { open, pull, seek, video };
  struct Decoded { Decode operation; MonitorCodecMediaRead reply; };
  std::optional<Decode> decoder_command;
  std::optional<Decoded> decoded;
  std::int64_t decoder_position = 0;
  bool decoder_stopping = false, decoder_busy = false;
  pthread_t decoder_thread{};
  bool decoder_started = false, decoder_joined = false, decoder_join_failed = false;
  MonitorCodecFinished finished;
  std::optional<MonitorDecodedAudio> block;
  std::size_t offset = 0;
  bool decoder_ready = false, output_ready = false, seeking = false;
  bool flushed = false, resume = false, eof = false;
  std::int64_t base_us = 0;

#ifdef NONET_MONITOR_PULSE
  Pulse pulse;
  pa_mainloop* loop = nullptr;
  pa_mainloop_api* api = nullptr;
  pa_io_event* wake_event = nullptr;
  pa_context* context = nullptr;
  pa_stream* stream = nullptr;
  pa_operation *control = nullptr, *drain = nullptr, *timing = nullptr;
  pa_time_event* presentation_timer = nullptr;
  std::uint32_t device = PA_INVALID_INDEX;
#endif

  void Notify() noexcept { try { if (changed) changed(); } catch (...) {} }
  void Publish() noexcept {
    {
      std::lock_guard<std::mutex> held(mutex);
      local.command = state.command;
      local.stopping = stopping.load();
      state = local;
    }
    Notify();
  }
  void Wake() noexcept {
    // Keep the original descriptor pinned until this write returns. Close must
    // hold the same mutex; no stale integer can wake an unrelated successor.
    std::lock_guard<std::mutex> held(mutex);
    if (signal < 0) return;
    const std::uint64_t value = 1;
    while (::write(signal, &value, sizeof(value)) < 0 && errno == EINTR) {}
  }
  std::optional<std::uint64_t> Request(Kind kind, std::int64_t position = 0) noexcept {
    std::optional<std::uint64_t> id;
    {
      std::lock_guard<std::mutex> held(mutex);
      if (!state.ready || state.drained || stopping.load() ||
          state.failure != MonitorPreviewFailure::none || pending ||
          state.command != state.acknowledged ||
          state.command == std::numeric_limits<std::uint64_t>::max() ||
          (kind == Kind::play && state.completed) ||
          (kind == Kind::rate && (!variable_rate || position < 50 || position > 200)) ||
          (kind == Kind::seek && (position < 0 || position > state.duration_us))) return {};
      id = ++state.command;
      pending = Command{kind, position, *id};
      if (kind == Kind::pause || kind == Kind::seek)
        paused.store(true); // Fence before the UI returns.
    }
    Wake();
    return id;
  }
  void Stop() noexcept {
    stopping.store(true);
    paused.store(true);
    decoder.Interrupt();
    {
      std::lock_guard<std::mutex> held(decoder_mutex);
      decoder_stopping = true;
    }
    decoder_changed.notify_all();
    Wake();
  }
  void Fail(MonitorPreviewFailure reason) noexcept {
    if (local.failure == MonitorPreviewFailure::none) local.failure = reason;
    Stop();
    Publish();
#ifdef NONET_MONITOR_PULSE
    if (loop) pulse.pa_mainloop_quit(loop, 1);
#endif
  }
  void Schedule(Decode operation, std::int64_t position = 0) {
    if (stopping.load()) return;
    if (decoder_busy) { Fail(MonitorPreviewFailure::codec); return; }
    decoder_busy = true;
    {
      std::lock_guard<std::mutex> held(decoder_mutex);
      if (decoder_stopping) return;
      decoder_command = operation;
      decoder_position = position;
    }
    decoder_changed.notify_one();
  }
  void DecodeLoop() noexcept {
    for (;;) {
      Decode operation;
      std::int64_t position;
      {
        std::unique_lock<std::mutex> held(decoder_mutex);
        decoder_changed.wait(held, [&] { return decoder_stopping || decoder_command.has_value(); });
        if (decoder_stopping) break;
        operation = *decoder_command;
        decoder_command.reset();
        position = decoder_position;
      }
      MonitorCodecMediaRead reply;
      if (audio_video) {
        reply = operation == Decode::open ? decoder.OpenMedia(program, input) :
            operation == Decode::video ? decoder.PullMediaVideo() :
            operation == Decode::pull ? decoder.PullMediaAudio() : decoder.SeekMedia(position);
      } else {
        auto audio = operation == Decode::open ? decoder.OpenAudio(program, input) :
            operation == Decode::pull ? decoder.PullAudio() : decoder.SeekAudio(position);
        reply.received = audio.received;
        reply.state.ready = audio.state.ready; reply.state.audio_eof = audio.state.eof;
        reply.state.video_eof = true; reply.state.failure = audio.state.failure;
        reply.state.duration_us = reply.state.audio_end_us = audio.state.duration_us;
        reply.state.revision = audio.state.revision; reply.audio = std::move(audio.block);
      }
      {
        std::lock_guard<std::mutex> held(decoder_mutex);
        if (decoder_stopping) break;
        decoded = Decoded{operation, std::move(reply)};
      }
      Wake();
    }
    finished = decoder.Finish();
  }

#ifdef NONET_MONITOR_PULSE
  void Cancel(pa_operation*& operation) noexcept {
    if (!operation) return;
    pulse.pa_operation_cancel(operation);
    pulse.pa_operation_unref(operation);
    operation = nullptr;
  }
  void Drop(pa_operation*& operation) noexcept {
    if (operation) pulse.pa_operation_unref(operation);
    operation = nullptr;
  }
  void Ack() noexcept {
    if (!active) { Fail(MonitorPreviewFailure::output); return; }
    local.acknowledged = active->id;
    active.reset();
    Publish();
  }
  void Ready() noexcept {
    if (decoder_ready && output_ready && !stopping.load()) {
      local.ready = true; // Stream remains corked until explicit Play.
      Publish();
      if (audio_video && poster && !decoder_busy && !future_video && !video_eof) Schedule(Decode::video);
    }
  }
  std::optional<std::int64_t> BytesUsec(std::int64_t bytes) const noexcept {
    const auto bytes_per_second = audio_rate * sizeof(std::int16_t);
    const auto seconds = bytes/static_cast<std::int64_t>(bytes_per_second);
    const auto tail = bytes%static_cast<std::int64_t>(bytes_per_second);
    if (seconds > INT64_MAX/1000000 || seconds < INT64_MIN/1000000) return {};
    const auto whole = seconds*1000000;
    const auto fraction = tail*1000000/static_cast<std::int64_t>(bytes_per_second);
    if ((fraction > 0 && whole > INT64_MAX-fraction) || (fraction < 0 && whole < INT64_MIN-fraction)) return {};
    return whole+fraction;
  }
  std::optional<std::int64_t> MediaUsec(std::uint64_t elapsed) const noexcept {
    if (elapsed > static_cast<std::uint64_t>(INT64_MAX) / local.rate_percent) return {};
    return static_cast<std::int64_t>(elapsed * local.rate_percent / 100);
  }
  void Position() noexcept {
    if (!stream || !local.ready || seeking || local.completed || rate_timing_pending ||
        (active && active->kind == Kind::rate)) return;
    // A completed flush followed by an empty seek has no server audio queue
    // to time. Pulse need not publish timing indices for an unwritten stream.
    if (audio_drained && !local.submitted_samples) {
      local.position_us = std::max(local.position_us,std::min(local.duration_us,base_us));
      return;
    }
    const auto* info = pulse.pa_stream_get_timing_info(stream);
    if (!info || info->read_index_corrupt || info->write_index_corrupt || info->read_index < 0 ||
        info->write_index < 0 || info->since_underrun < 0 || info->sink_usec > INT64_MAX ||
        info->transport_usec > INT64_MAX) return;
    const auto buffered = BytesUsec(info->write_index-info->read_index);
    const auto since = BytesUsec(info->since_underrun);
    const auto transport = MediaUsec(info->transport_usec);
    const auto sink_delay = MediaUsec(info->sink_usec);
    if (!buffered || !since || !transport || !sink_delay || *buffered < INT64_MIN+*transport) return;
    const auto buffered_after_transport = *buffered-*transport;
    const auto sink = std::max<std::int64_t>(0,*sink_delay-(info->playing?0:*since));
    if (buffered_after_transport > INT64_MAX-sink) return;
    const auto delay = std::max<std::int64_t>(0,buffered_after_transport+sink);
    const auto submitted = static_cast<std::int64_t>((local.submitted_samples*1000000+audio_rate/2)/audio_rate);
    const auto position = base_us+submitted-std::min(submitted,delay);
    local.position_us = std::max(local.position_us,std::min(local.duration_us,position));
  }
  void UpdateTiming() {
    if (timing || stopping || !stream) return;
    timing = pulse.pa_stream_update_timing_info(stream, [](pa_stream*, int success, void* data) {
      auto* self = static_cast<Impl*>(data); self->Drop(self->timing);
      if (self->stopping) return;
      if (!success) { self->Fail(MonitorPreviewFailure::output); return; }
      self->rate_timing_pending = false;
      try { self->Write(); } catch (...) { self->Fail(MonitorPreviewFailure::output); }
    }, this);
    if (!timing) Fail(MonitorPreviewFailure::output);
  }
  void ClearImage(bool publish = true) {
    future_video.reset(); shown_video.reset();
    if (publish && image) image({}, local.position_us, false);
    if (presentation_timer) { api->time_free(presentation_timer); presentation_timer = nullptr; }
  }
  void Complete() {
    if (!audio_drained || !video_eof || future_video || decoder_busy || seeking || stopping || local.position_us < local.duration_us) return;
    local.completed = true; local.playing = false; paused = true;
    local.position_us = local.duration_us; Publish();
  }
  void Present() {
    Position();
    if (future_video && (poster || (local.playing && !paused && future_video->presentation_us <= local.position_us))) {
      shown_video = std::make_shared<const MonitorDecodedVideo>(std::move(*future_video));
      future_video.reset(); const bool is_poster = poster; poster = false;
      if (image) image(shown_video, local.position_us, is_poster);
    }
    if (local.playing && !paused && !seeking && !presentation_timer &&
        (future_video || (audio_drained && video_eof))) {
      const auto target = future_video ? future_video->presentation_us : local.duration_us;
      const auto delta = target - local.position_us;
      if (delta > 0) {
        const auto now = pulse.pa_rtclock_now();
        presentation_timer = pulse.pa_context_rttime_new(context, now + delta,
            [](pa_mainloop_api* api, pa_time_event* event, const timeval*, void* data) {
          auto* self = static_cast<Impl*>(data);
          self->presentation_timer = nullptr; api->time_free(event);
          if (self->stopping) return;
          try { self->UpdateTiming(); } catch (...) { self->Fail(MonitorPreviewFailure::output); }
        }, this);
        if (!presentation_timer) { Fail(MonitorPreviewFailure::output); return; }
      }
    }
    if (audio_video && !future_video && !video_eof && !decoder_busy && !seeking && ((local.playing && !paused) || poster)) Schedule(Decode::video);
    Complete();
  }
  void Write() {
    if (stopping || !local.ready || seeking || local.completed || !stream) return;
    Present();
    if (paused || !local.playing || audio_drained || drain) return;
    auto writable = pulse.pa_stream_writable_size(stream);
    if (writable == static_cast<std::size_t>(-1)) { Fail(MonitorPreviewFailure::output); return; }
    std::array<std::int16_t,1024> silence{};
    while (writable >= sizeof(std::int16_t) && output_sample < output_end_sample) {
      const auto first = block ? block->first_sample + static_cast<std::int64_t>(offset) :
          eof ? output_end_sample : audio_origin;
      const std::int16_t* samples = nullptr;
      std::size_t count = 0;
      if (output_sample < first) {
        count = std::min<std::uint64_t>({writable/2, silence.size(), static_cast<std::uint64_t>(first-output_sample)});
        samples = silence.data();
      } else if (block) {
        if (output_sample != first) { Fail(MonitorPreviewFailure::codec); return; }
        count = std::min(writable/2, block->pcm.samples.size()-offset);
        samples = block->pcm.samples.data()+offset;
      } else break;
      if (!count || pulse.pa_stream_write(stream,samples,count*2,nullptr,0,PA_SEEK_RELATIVE)<0) {
        Fail(MonitorPreviewFailure::output); return;
      }
      output_sample += count; local.submitted_samples += count; writable -= count*2;
      if (block && samples != silence.data()) {
        offset += count;
        if (offset == block->pcm.samples.size()) { block.reset();offset=0; }
      }
    }
    if (!block && !eof && !decoder_busy) Schedule(Decode::pull);
    if (!block && eof && output_sample == output_end_sample && !drain) {
      drain = pulse.pa_stream_drain(stream, [](pa_stream*,int success,void* data) {
        auto* self = static_cast<Impl*>(data); self->Drop(self->drain);
        if (self->stopping) return;
        if (!success) {self->Fail(MonitorPreviewFailure::output);return;}
        self->audio_drained = true;
        try {self->UpdateTiming();} catch (...) {self->Fail(MonitorPreviewFailure::output);}
      },this);
      if (!drain) {Fail(MonitorPreviewFailure::output);return;}
    }
    Position();Publish();
  }
  void Cork(bool value) {
    if (stopping.load()) return;
    if (control) { Fail(MonitorPreviewFailure::output); return; }
    control = pulse.pa_stream_cork(stream, value ? 1 : 0, [](pa_stream*, int success, void* data) {
      auto* self = static_cast<Impl*>(data);
      self->Drop(self->control);
      if (self->stopping.load()) return;
      if (!success) { self->Fail(MonitorPreviewFailure::output); return; }
      try {
        if (self->seeking && !self->flushed) { self->Flush(); return; }
        if (!self->active) { self->Fail(MonitorPreviewFailure::output); return; }
        const bool play = self->active->kind == Kind::play ||
            (self->active->kind == Kind::seek && self->resume && !self->local.completed);
        self->local.playing = play;
        self->paused.store(!play);
        self->Ack();
        if (play) self->Write();
        else if (self->presentation_timer) {self->api->time_free(self->presentation_timer);self->presentation_timer=nullptr;}
      } catch (...) { self->Fail(MonitorPreviewFailure::output); }
    }, this);
    if (!control) Fail(MonitorPreviewFailure::output);
  }
  void ChangeRate() {
    if (!active || active->kind != Kind::rate || !variable_rate || !pulse.update_rate) {
      Fail(MonitorPreviewFailure::output); return;
    }
    const auto sample_rate = static_cast<std::uint32_t>(audio_rate * active->position / 100);
    control = pulse.update_rate(stream, sample_rate, [](pa_stream*, int success, void* data) {
      auto* self = static_cast<Impl*>(data);
      self->Drop(self->control);
      if (self->stopping.load()) return;
      if (!success || !self->active || self->active->kind != Kind::rate) {
        self->Fail(MonitorPreviewFailure::output); return;
      }
      self->local.rate_percent = static_cast<std::int32_t>(self->active->position);
      self->rate_timing_pending = true;
      self->Cancel(self->timing);
      self->Ack();
      self->UpdateTiming();
    }, this);
    if (!control) Fail(MonitorPreviewFailure::output);
  }
  void BeginSeek() {
    if (seeking && flushed && !decoder_busy && active) Schedule(Decode::seek, active->position);
  }
  void Flush() {
    control = pulse.pa_stream_flush(stream, [](pa_stream*, int success, void* data) {
      auto* self = static_cast<Impl*>(data);
      self->Drop(self->control);
      if (self->stopping.load()) return;
      if (!success) { self->Fail(MonitorPreviewFailure::output); return; }
      self->block.reset();
      self->offset = 0;
      self->Cancel(self->timing);
      self->ClearImage();
      self->flushed = true;
      try { self->BeginSeek(); } catch (...) { self->Fail(MonitorPreviewFailure::codec); }
    }, this);
    if (!control) Fail(MonitorPreviewFailure::output);
  }
  void OnDecoded(Decoded value) {
    decoder_busy = false;
    if (stopping.load()) return;
    auto& reply = value.reply;
    if (!reply.received || !reply.state.ready || reply.state.failure != MonitorMediaInspectFailure::none) {
      Fail(MonitorPreviewFailure::codec); return;
    }
    if (value.operation == Decode::open) {
      local.duration_us = reply.state.duration_us;
      local.revision = reply.state.revision;
      decoder_ready = true;
      audio_origin = reply.state.audio_origin_sample;
      output_end_sample = (local.duration_us*audio_rate+(audio_video?999999:500000))/1000000;
      video_eof = reply.state.video_eof;
      Ready();
      return;
    }
    if ((value.operation == Decode::pull || value.operation == Decode::video) && seeking) { BeginSeek(); return; }
    if (value.operation == Decode::seek) {
      if (!active || active->kind != Kind::seek) { Fail(MonitorPreviewFailure::codec); return; }
      local.revision = reply.state.revision;
      eof = reply.state.audio_eof;
      seeking = false;
      local.completed = active->position == local.duration_us;
      video_eof = reply.state.video_eof;
      output_sample = (active->position*audio_rate+999999)/1000000;
      audio_drained = local.completed || (eof && output_sample == output_end_sample);
      poster = audio_video && !local.completed;
      // Native seek rounds upward to a sample. Keep the user's target until
      // the next clock observation, then use that actual sample origin. A
      // target inside the final partial sample may already be audio EOF.
      base_us = std::min(local.duration_us,(output_sample*1000000+audio_rate/2)/audio_rate);
      local.position_us = active->position;
      local.submitted_samples = 0;
      if (resume && !local.completed) Cork(false); else {Ack();if (poster) Schedule(Decode::video);}
      return;
    }
    if (reply.state.revision != local.revision) { Fail(MonitorPreviewFailure::codec); return; }
    if (value.operation == Decode::video) {
      if (reply.video) {
        if (future_video || reply.video->revision != local.revision) {Fail(MonitorPreviewFailure::codec);return;}
        future_video = std::move(reply.video);
      } else if (!reply.state.video_eof) {Fail(MonitorPreviewFailure::codec);return;}
      video_eof = reply.state.video_eof; Write(); return;
    }
    if (reply.audio) {
      if (block || reply.audio->revision != local.revision || reply.audio->pcm.rate != audio_rate ||
          reply.audio->pcm.channels != 1 || reply.audio->pcm.samples.empty() ||
          reply.audio->pcm.samples.size() > 1024 ||
          reply.audio->pcm.frames != reply.audio->pcm.samples.size()) {
        Fail(MonitorPreviewFailure::codec); return;
      }
      block = std::move(reply.audio);
      offset = 0;
    } else if (!reply.state.audio_eof) { Fail(MonitorPreviewFailure::codec); return; }
    eof = reply.state.audio_eof;
    Write();
  }
  void OnWake() noexcept {
    std::uint64_t value;
    while (::read(signal, &value, sizeof(value)) < 0 && errno == EINTR) {}
    if (stopping.load()) { pulse.pa_mainloop_quit(loop, 0); return; }
    try {
      {
        std::lock_guard<std::mutex> held(mutex);
        if (pending) { active = std::move(pending); pending.reset(); }
      }
      if (active && !control && !seeking) {
        if (active->kind == Kind::seek) {
          // mpv ao_pulse.c:reset: cork before flush. An older pull can finish
          // meanwhile, but cannot be emitted or survive the new revision.
          resume = local.playing;
          seeking = true;
          flushed = false;
          local.playing = false;
          Cancel(drain);
          Cork(true);
        } else if (active->kind == Kind::rate) {
          ChangeRate();
        } else {
          if (active->kind == Kind::pause) { local.playing = false; Cancel(drain); }
          Cork(active->kind == Kind::pause);
        }
      }
      std::optional<Decoded> response;
      {
        std::lock_guard<std::mutex> held(decoder_mutex);
        response = std::move(decoded);
        decoded.reset();
      }
      if (response) OnDecoded(std::move(*response));
      Position();
      Publish();
    } catch (...) { Fail(MonitorPreviewFailure::output); }
  }
  void ContextState() noexcept {
    if (stopping.load()) return;
    switch (pulse.pa_context_get_state(context)) {
      case PA_CONTEXT_READY: {
        const pa_sample_spec spec{PA_SAMPLE_S16LE, audio_rate, 1};
        stream = pulse.pa_stream_new(context, "NoNetChat recording", &spec, nullptr);
        if (!stream) { Fail(MonitorPreviewFailure::output); return; }
        pulse.pa_stream_set_state_callback(stream, [](pa_stream*, void* data) {
          auto* self = static_cast<Impl*>(data);
          if (self->stopping.load()) return;
          switch (self->pulse.pa_stream_get_state(self->stream)) {
            case PA_STREAM_READY:
              self->device = self->pulse.pa_stream_get_device_index(self->stream);
              if (self->device == PA_INVALID_INDEX) { self->Fail(MonitorPreviewFailure::output); break; }
              self->output_ready = true; self->Ready(); break;
            case PA_STREAM_FAILED:
            case PA_STREAM_TERMINATED: self->Fail(MonitorPreviewFailure::output); break;
            default: break;
          }
        }, this);
        pulse.pa_stream_set_moved_callback(stream, [](pa_stream*, void* data) {
          auto* self = static_cast<Impl*>(data);
          if (!self->stopping.load() && self->output_ready &&
              self->pulse.pa_stream_get_device_index(self->stream) != self->device)
            self->Fail(MonitorPreviewFailure::output);
        }, this);
        pulse.pa_stream_set_suspended_callback(stream, [](pa_stream*, void* data) {
          auto* self = static_cast<Impl*>(data);
          // An idle, initially corked sink may legitimately be suspended.
          // During playback suspension retires the output, never auto-resumes.
          if (!self->stopping.load() && self->local.playing &&
              self->pulse.pa_stream_is_suspended(self->stream) > 0)
            self->Fail(MonitorPreviewFailure::output);
        }, this);
        pulse.pa_stream_set_write_callback(stream, [](pa_stream*, std::size_t, void* data) {
          auto* self = static_cast<Impl*>(data);
          try { self->Write(); } catch (...) { self->Fail(MonitorPreviewFailure::output); }
        }, this);
        // Existing LocalPcmQueue/GStreamer one-second bound, not a new latency
        // threshold. pacat leaves prebuf at the server default so short tails
        // drain; START_CORKED prevents any playback before explicit Play.
        const auto unset = std::numeric_limits<std::uint32_t>::max();
        const auto queue_bytes = audio_rate * static_cast<std::uint32_t>(sizeof(std::int16_t));
        const pa_buffer_attr buffers{queue_bytes, queue_bytes, unset, unset, unset};
        const auto flags = static_cast<pa_stream_flags_t>(PA_STREAM_START_CORKED |
            PA_STREAM_AUTO_TIMING_UPDATE | PA_STREAM_DONT_MOVE |
            (variable_rate ? PA_STREAM_VARIABLE_RATE : 0));
        if (pulse.pa_stream_connect_playback(stream, nullptr, &buffers, flags, nullptr, nullptr) < 0)
          Fail(MonitorPreviewFailure::output);
        break;
      }
      case PA_CONTEXT_FAILED:
      case PA_CONTEXT_TERMINATED: Fail(MonitorPreviewFailure::unavailable); break;
      default: break;
    }
  }
  void ClosePulse() noexcept {
    ClearImage(false);
    Cancel(control);
    Cancel(drain);
    Cancel(timing);
    Cancel(timing);
    if (wake_event) { api->io_free(wake_event); wake_event = nullptr; }
    if (stream) {
      pulse.pa_stream_set_write_callback(stream, nullptr, nullptr);
      pulse.pa_stream_set_state_callback(stream, nullptr, nullptr);
      pulse.pa_stream_set_moved_callback(stream, nullptr, nullptr);
      pulse.pa_stream_set_suspended_callback(stream, nullptr, nullptr);
      pulse.pa_stream_disconnect(stream);
      pulse.pa_stream_unref(stream);
      stream = nullptr;
    }
    if (context) {
      pulse.pa_context_set_state_callback(context, nullptr, nullptr);
      pulse.pa_context_disconnect(context);
      pulse.pa_context_unref(context);
      context = nullptr;
    }
    if (loop) { pulse.pa_mainloop_free(loop); loop = nullptr; api = nullptr; }
  }
#endif

  void RetireImagePurpose() noexcept {
    if (local.image_retirement == MonitorPreviewImageRetirement::released) return;
    try {
      local.image_retirement = retire_image ? retire_image() : MonitorPreviewImageRetirement::failed;
      if (local.image_retirement != MonitorPreviewImageRetirement::released &&
          local.image_retirement != MonitorPreviewImageRetirement::pending)
        local.image_retirement = MonitorPreviewImageRetirement::failed;
    } catch (...) { local.image_retirement = MonitorPreviewImageRetirement::failed; }
  }
  void Close() noexcept {
    Stop();
#ifdef NONET_MONITOR_PULSE
    ClosePulse();
#endif
    if (decoder_started && !decoder_joined && !decoder_join_failed) {
      decoder_joined = ::pthread_join(decoder_thread, nullptr) == 0;
      decoder_join_failed = !decoder_joined;
    }
    const bool codec_closed = !decoder_started || (decoder_joined && finished.released);
    if (codec_closed) {
      const auto fd = std::exchange(ownership, -1);
      if (fd >= 0) ownership_closed = ::close(fd) == 0; // Never retry an integer.
    }
    {
      std::lock_guard<std::mutex> held(mutex);
      const auto fd = std::exchange(signal, -1);
      if (fd >= 0) signal_closed = ::close(fd) == 0;
    }
    RetireImagePurpose();
    local.ready = local.playing = false;
    local.drained = codec_closed;
    local.released = codec_closed && ownership_closed && signal_closed &&
        local.image_retirement == MonitorPreviewImageRetirement::released;
    if (!local.released && local.image_retirement != MonitorPreviewImageRetirement::pending &&
        local.failure == MonitorPreviewFailure::none)
      local.failure = MonitorPreviewFailure::drain;
    Publish();
  }
  void Run(const MonitorCodecProgram& selected, const MonitorMediaInput& file,
           bool allow_rate) noexcept {
    {
      std::lock_guard<std::mutex> held(mutex);
      if (ran) return;
      ran = true;
      local.started = true;
      audio_video = file.file.container == MonitorRecordingContainer::audio_video_matroska;
#ifdef NONET_MONITOR_PULSE
      variable_rate = allow_rate && !audio_video && pulse.update_rate;
#else
      (void)allow_rate;
#endif
      poster = audio_video;
      video_eof = !audio_video;
      local.image_retirement = image || retire_image ? MonitorPreviewImageRetirement::pending : MonitorPreviewImageRetirement::released;
    }
    struct Finished {
      Impl& self;
      ~Finished() { self.run_finished.store(true); }
    } finish{*this};
    try {
      if (stopping.load()) { Close(); return; }
#ifdef NONET_MONITOR_PULSE
      const auto endpoint = LocalMonitorPulseServer([](const char* name) {
        const auto* value = std::getenv(name);
        return value ? value : std::string();
      });
      if (!pulse.library || !endpoint || !MonitorCodecProcess::Available()) {
        Fail(MonitorPreviewFailure::unavailable); Close(); return;
      }
      const bool memo = file.file.container == MonitorRecordingContainer::voice_memo_m4a;
      audio_rate = memo ? 44100 : 16000;
      if ((audio_video && (!image || !retire_image)) ||
          (file.file.container != MonitorRecordingContainer::audio_m4a && !audio_video && !memo) ||
          file.file.borrowed_ownership < 0) {
        Fail(MonitorPreviewFailure::input); Close(); return;
      }
      // Duplicate before worker/IO. The catalogue retains its original flock;
      // neither this duplicate nor its child may LOCK_UN that original lease.
      ownership = ::fcntl(file.file.borrowed_ownership, F_DUPFD_CLOEXEC, 0);
      ownership_closed = ownership < 0;
      if (ownership < 0) { Fail(MonitorPreviewFailure::input); Close(); return; }
      program = selected;
      input = file;
      input.file.borrowed_ownership = ownership;
      {
        std::lock_guard<std::mutex> held(mutex);
        signal = ::eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
        signal_closed = signal < 0;
      }
      if (signal < 0) { Fail(MonitorPreviewFailure::unavailable); Close(); return; }
      loop = pulse.pa_mainloop_new();
      if (!loop) { Fail(MonitorPreviewFailure::unavailable); Close(); return; }
      api = pulse.pa_mainloop_get_api(loop);
      wake_event = api->io_new(api, signal, PA_IO_EVENT_INPUT,
          [](pa_mainloop_api*, pa_io_event*, int, pa_io_event_flags_t, void* data) {
            static_cast<Impl*>(data)->OnWake();
          }, this);
      if (!wake_event) { Fail(MonitorPreviewFailure::unavailable); Close(); return; }
      decoder_started = ::pthread_create(&decoder_thread, nullptr, [](void* data) -> void* {
        static_cast<Impl*>(data)->DecodeLoop(); return nullptr;
      }, this) == 0;
      if (!decoder_started) { Fail(MonitorPreviewFailure::unavailable); Close(); return; }
      Schedule(Decode::open);
      context = pulse.pa_context_new(api, "NoNetChat");
      if (!context) { Fail(MonitorPreviewFailure::unavailable); Close(); return; }
      pulse.pa_context_set_state_callback(context, [](pa_context*, void* data) {
        static_cast<Impl*>(data)->ContextState();
      }, this);
      if (pulse.pa_context_connect(context, endpoint->c_str(), PA_CONTEXT_NOAUTOSPAWN, nullptr) < 0) {
        Fail(MonitorPreviewFailure::unavailable); Close(); return;
      }
      Publish();
      if (!stopping.load()) { int result = 0; pulse.pa_mainloop_run(loop, &result); }
#else
      (void)selected;
      (void)file;
      Fail(MonitorPreviewFailure::unavailable);
#endif
    } catch (...) { Fail(MonitorPreviewFailure::output); }
    Close();
  }
  bool Drain() noexcept {
    if (!run_finished.load()) return false;
    if (decoder_started && decoder_joined && !finished.released) finished = decoder.Finish();
    Close();
    return local.released;
  }
  static void Retain(Impl* value) noexcept {
    // Emergency ownership if an outer caller destroys a graph despite an
    // uncertain drain. Keep roots reachable for the process lifetime; never
    // destruct a live worker or retry an ambiguously closed descriptor.
    static std::atomic<Impl*> retained{nullptr};
    value->retained_next = retained.load();
    while (!retained.compare_exchange_weak(value->retained_next, value)) {}
  }
};

MonitorPreviewOutput::MonitorPreviewOutput(Changed changed, Image image, RetireImage retire) : impl_(new Impl(std::move(changed),std::move(image),std::move(retire))) {}
MonitorPreviewOutput::~MonitorPreviewOutput() {
  impl_->Stop();
  // The ordinary outer owner joins Run before destruction. On misuse/uncertain
  // drain retain the original graph, never free data touched by a live worker.
  std::lock_guard<std::mutex> held(impl_->mutex);
  if (impl_->ran && (!impl_->state.released || !impl_->run_finished.load())) Impl::Retain(impl_.release());
}
bool MonitorPreviewOutput::Available() noexcept {
#ifdef NONET_MONITOR_PULSE
  Pulse pulse;
  return pulse.library && MonitorCodecProcess::Available();
#else
  return false;
#endif
}
bool MonitorPreviewOutput::RateAvailable() noexcept {
#ifdef NONET_MONITOR_PULSE
  Pulse pulse;
  return pulse.library && pulse.update_rate;
#else
  return false;
#endif
}
void MonitorPreviewOutput::Run(const MonitorCodecProgram& program, const MonitorMediaInput& input,
                               bool variable_rate) noexcept {
  impl_->Run(program, input, variable_rate);
}
bool MonitorPreviewOutput::Drain() noexcept { return impl_->Drain(); }
std::optional<std::uint64_t> MonitorPreviewOutput::Play() noexcept { return impl_->Request(Impl::Kind::play); }
std::optional<std::uint64_t> MonitorPreviewOutput::Pause() noexcept { return impl_->Request(Impl::Kind::pause); }
std::optional<std::uint64_t> MonitorPreviewOutput::Seek(std::int64_t position) noexcept {
  return impl_->Request(Impl::Kind::seek, position);
}
std::optional<std::uint64_t> MonitorPreviewOutput::SetRate(std::int32_t percent) noexcept {
  return impl_->Request(Impl::Kind::rate, percent);
}
void MonitorPreviewOutput::Refresh() noexcept { impl_->Wake(); }
void MonitorPreviewOutput::Stop() noexcept { impl_->Stop(); }
MonitorPreviewState MonitorPreviewOutput::State() const noexcept {
  std::lock_guard<std::mutex> held(impl_->mutex);
  auto state = impl_->state;
  state.stopping = impl_->stopping.load();
  return state;
}
}  // namespace nonet
