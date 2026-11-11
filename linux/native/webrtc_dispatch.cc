#include "webrtc_dispatch.h"

#include <atomic>
#include <deque>
#include <map>
#include <mutex>
#include <utility>
#include <vector>

namespace nonet {
namespace {
constexpr char kLifetime[] = "fr.pmietlicki.nonetchat/webrtc-engine-lifetime";
using Bytes = std::shared_ptr<GBytes>;
Bytes CopyBytes(const uint8_t* data, size_t length) {
  return Bytes(g_bytes_new(data, length), g_bytes_unref);
}
}  // namespace

struct LinuxWebRtcDispatch::State : std::enable_shared_from_this<State> {
  struct Reply;
  struct Handler {
    std::weak_ptr<State> state;
    std::string channel;
    flutter::BinaryMessageHandler call;
  };
  struct Lifetime {
    std::weak_ptr<State> state;
  };
  struct Outgoing {
    std::shared_ptr<State> state;
    flutter::BinaryReply call;
  };
  struct Reply {
    std::weak_ptr<State> state;
    FlBinaryMessengerResponseHandle* handle;
    std::atomic<bool> claimed{false};
    bool done = false;  // Platform thread only.
    Reply(const std::shared_ptr<State>& state_, FlBinaryMessengerResponseHandle* handle_)
        : state(state_), handle(FL_BINARY_MESSENGER_RESPONSE_HANDLE(g_object_ref(handle_))) {}
    ~Reply() { if (handle) g_object_unref(handle); }
    void Complete(const Bytes& bytes) {
      const auto current = state.lock();
      if (!current || done || !current->OnThread()) return;
      done = true;
      g_autoptr(GError) error = nullptr;
      // Also consume the handle during engine shutdown. Flutter's API clears
      // its native response capability even when the engine is already gone.
      fl_binary_messenger_send_response(current->messenger, handle,
                                        bytes ? bytes.get() : nullptr, &error);
      g_clear_object(&handle);
      current->pending.erase(this);
    }
  };

  FlBinaryMessenger* const messenger;
  GMainContext* const context;
  GThread* const thread;
  GCancellable* const cancellation;
  mutable std::mutex mutex;
  bool live = true, bound = false, retiring = false;
  GSource* scheduled = nullptr;
  std::deque<TaskClosure> tasks;
  std::map<std::string, Handler*> channels;
  std::map<Reply*, std::shared_ptr<Reply>> pending;
  std::function<void()> shutdown;
  std::shared_ptr<void> owner;
  std::shared_ptr<State> uncertain;

  State(FlBinaryMessenger* value, GMainContext* target)
      : messenger(FL_BINARY_MESSENGER(g_object_ref(value))),
        context(target ? g_main_context_ref(target) : g_main_context_ref_thread_default()),
        thread(g_thread_self()), cancellation(g_cancellable_new()) {}
  ~State() {
    g_object_unref(cancellation);
    g_main_context_unref(context);
    g_object_unref(messenger);
  }
  bool OnThread() const { return g_thread_self() == thread; }
  bool Active() const { std::lock_guard<std::mutex> lock(mutex); return live; }

  void Post(TaskClosure task) {
    std::lock_guard<std::mutex> lock(mutex);
    if (!live || !task) return;
    tasks.push_back(std::move(task));
    if (scheduled) return;
    scheduled = g_idle_source_new();
    auto* keep = new std::shared_ptr<State>(shared_from_this());
    g_source_set_callback(scheduled, [](gpointer data) -> gboolean {
      const auto state = *static_cast<std::shared_ptr<State>*>(data);
      // A context may be iterated by somebody else; never run an SDK closure
      // on that thread. Keep the original source for its platform owner.
      if (!state->OnThread()) return G_SOURCE_CONTINUE;
      TaskClosure next;
      GSource* release = nullptr;
      {
        std::lock_guard<std::mutex> lock(state->mutex);
        if (!state->live || state->tasks.empty()) {
          release = std::exchange(state->scheduled, nullptr);
        } else {
          next = std::move(state->tasks.front());
          state->tasks.pop_front();
        }
      }
      if (!next) {
        if (release) g_source_unref(release);
        return G_SOURCE_REMOVE;
      }
      // One SDK closure per idle dispatch lets GTK input/timers run between
      // callbacks even when a media producer keeps the queue nonempty.
      try { next(); }
      catch (...) { state->Retire(); return G_SOURCE_REMOVE; }
      {
        std::lock_guard<std::mutex> lock(state->mutex);
        if (state->live && !state->tasks.empty()) return G_SOURCE_CONTINUE;
        release = std::exchange(state->scheduled, nullptr);
      }
      if (release) g_source_unref(release);
      return G_SOURCE_REMOVE;
    }, keep, [](gpointer data) { delete static_cast<std::shared_ptr<State>*>(data); });
    g_source_attach(scheduled, context);
  }

  bool Retire(bool native = false) {
    if (!OnThread()) return false;
    if (native) bound = false; // This native slot is already being removed.
    std::deque<TaskClosure> discard;
    GSource* source = nullptr;
    {
      std::lock_guard<std::mutex> lock(mutex);
      live = false;
      source = std::exchange(scheduled, nullptr);
      discard.swap(tasks);
    }
    // Destroy queued closures while the native owner still exists.
    if (source) { g_source_destroy(source); g_source_unref(source); }
    discard.clear();
    g_cancellable_cancel(cancellation);
    auto responses = std::move(pending);
    pending.clear();
    for (const auto& item : responses) item.second->Complete({});
    const auto installed = std::move(channels);
    channels.clear();
    for (const auto& channel : installed) {
      fl_binary_messenger_set_message_handler_on_channel(messenger, channel.first.c_str(),
                                                        nullptr, nullptr, nullptr);
    }
    if (retiring) return false;
    retiring = true;
    try { if (shutdown) shutdown(); }
    catch (...) {
      retiring = false;
      uncertain = shared_from_this();
      return false;
    }
    shutdown = {};
    auto released_owner = std::move(owner);
    uncertain.reset();
    retiring = false;
    if (std::exchange(bound, false) && !native) {
      fl_binary_messenger_set_message_handler_on_channel(messenger, kLifetime,
                                                        nullptr, nullptr, nullptr);
    }
    return true;
  }

  static void Incoming(FlBinaryMessenger* core, const gchar*, GBytes* bytes,
                       FlBinaryMessengerResponseHandle* handle, gpointer data) {
    const auto* installed = static_cast<Handler*>(data);
    const auto current = installed->state.lock();
    if (!current || !current->OnThread()) {
      fl_binary_messenger_send_response(core, handle, nullptr, nullptr);
      return;
    }
    auto response = std::make_shared<Reply>(current, handle);
    current->pending.emplace(response.get(), response);
    if (!current->Active()) { response->Complete({}); return; }
    // The handler can replace/remove itself. Keep its function independent
    // from the native slot's destroy_notify before entering SDK code.
    const auto call = installed->call;
    try {
      call(bytes ? static_cast<const uint8_t*>(g_bytes_get_data(bytes, nullptr)) : nullptr,
           bytes ? g_bytes_get_size(bytes) : 0, [response](const uint8_t* data, size_t length) {
        if (response->claimed.exchange(true)) return;
        const auto current = response->state.lock();
        if (!current) return;
        const auto bytes = CopyBytes(data, length);
        current->Post([response, bytes] { response->Complete(bytes); });
      });
    } catch (...) { response->Complete({}); }
  }
};

LinuxWebRtcDispatch::LinuxWebRtcDispatch(FlBinaryMessenger* messenger, GMainContext* context) {
  if (FL_IS_BINARY_MESSENGER(messenger)) state_ = std::make_shared<State>(messenger, context);
}
LinuxWebRtcDispatch::~LinuxWebRtcDispatch() { Retire(); }

bool LinuxWebRtcDispatch::BindOwner(std::shared_ptr<void> owner, std::function<void()> shutdown) {
  const auto state = state_;
  if (!state || !state->OnThread() || !state->Active() || state->bound || !owner) return false;
  state->bound = true;
  state->owner = std::move(owner);
  state->shutdown = std::move(shutdown);
  auto* binding = new State::Lifetime{state};
  fl_binary_messenger_set_message_handler_on_channel(state->messenger, kLifetime,
      [](FlBinaryMessenger* core, const gchar*, GBytes*, FlBinaryMessengerResponseHandle* response, gpointer) {
        // The lifecycle sentinel has no command or capture surface.
        fl_binary_messenger_send_response(core, response, nullptr, nullptr);
      }, binding, [](gpointer data) {
        std::unique_ptr<State::Lifetime> binding(static_cast<State::Lifetime*>(data));
        if (const auto state = binding->state.lock()) state->Retire(true);
      });
  return state->Active();
}
bool LinuxWebRtcDispatch::Retire() {
  const auto state = state_;
  return !state || state->Retire();
}
bool LinuxWebRtcDispatch::active() const { return state_ && state_->Active(); }

void LinuxWebRtcDispatch::EnqueueTask(TaskClosure task) {
  if (const auto state = state_) state->Post(std::move(task));
}

void LinuxWebRtcDispatch::Send(const std::string& channel, const uint8_t* message,
                              size_t length, flutter::BinaryReply reply) const {
  const auto state = state_;
  if (!state || !state->Active() || (length && !message)) return;
  const auto bytes = CopyBytes(message, length);
  state->Post([state, channel, bytes, reply = std::move(reply)]() mutable {
    if (!state->Active()) return;
    if (!reply) {
      fl_binary_messenger_send_on_channel(state->messenger, channel.c_str(), bytes.get(),
                                         state->cancellation, nullptr, nullptr);
      return;
    }
    auto* outgoing = new State::Outgoing{state, std::move(reply)};
    fl_binary_messenger_send_on_channel(state->messenger, channel.c_str(), bytes.get(),
        state->cancellation, [](GObject* object, GAsyncResult* result, gpointer data) {
          std::unique_ptr<State::Outgoing> reply(static_cast<State::Outgoing*>(data));
          g_autoptr(GError) error = nullptr;
          g_autoptr(GBytes) bytes = fl_binary_messenger_send_on_channel_finish(
              FL_BINARY_MESSENGER(object), result, &error);
          if (!reply->state->Active() || !reply->state->OnThread()) return;
          reply->call(bytes ? static_cast<const uint8_t*>(g_bytes_get_data(bytes, nullptr)) : nullptr,
                      bytes ? g_bytes_get_size(bytes) : 0);
        }, outgoing);
  });
}

void LinuxWebRtcDispatch::SetMessageHandler(const std::string& channel,
                                            flutter::BinaryMessageHandler handler) {
  const auto state = state_;
  if (!state || !state->OnThread() || !state->Active() || channel == kLifetime) return;
  if (!handler) {
    if (!state->channels.erase(channel)) return;
    fl_binary_messenger_set_message_handler_on_channel(state->messenger, channel.c_str(),
                                                       nullptr, nullptr, nullptr);
    return;
  }
  auto* binding = new State::Handler{state, channel, std::move(handler)};
  state->channels[channel] = binding;
  fl_binary_messenger_set_message_handler_on_channel(state->messenger, channel.c_str(),
      State::Incoming, binding, [](gpointer data) {
        std::unique_ptr<State::Handler> old(static_cast<State::Handler*>(data));
        if (const auto state = old->state.lock()) {
          const auto found = state->channels.find(old->channel);
          if (found != state->channels.end() && found->second == old.get()) state->channels.erase(found);
        }
      });
}

}  // namespace nonet
