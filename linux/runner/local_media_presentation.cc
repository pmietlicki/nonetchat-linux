#include "local_media_presentation.h"

#include <time.h>
#include <map>
#include <set>
#include <thread>
#include <vector>

namespace nonet {
namespace {
constexpr const char* kService = "org.freedesktop.Notifications";
constexpr const char* kPath = "/org/freedesktop/Notifications";
constexpr const char* kBus = "org.freedesktop.DBus";
constexpr const char* kBusPath = "/org/freedesktop/DBus";
using Key = AsyncMediaKey;
using Done = MediaCompletion;

std::string Utf8(const std::u16string& text) {
  const std::vector<gunichar2> units(text.begin(), text.end());
  g_autoptr(GError) error = nullptr;
  g_autofree gchar* result = g_utf16_to_utf8(units.data(), static_cast<glong>(units.size()),
                                           nullptr, nullptr, &error);
  if (!result || error) throw std::invalid_argument("Invalid native media text");
  return result;
}

struct Completion {
  Done callback;
  bool completed = false;
  explicit Completion(Done value) : callback(std::move(value)) {}
  void Finish(bool value) noexcept {
    if (completed) return;
    completed = true;
    auto done = std::move(callback);
    try { if (done) done(value); } catch (...) {}
  }
};

class Presentation final : public AsyncMediaPresentation,
                           public std::enable_shared_from_this<Presentation> {
 public:
  Presentation(GDBusConnection* connection, std::function<bool()> foreground,
               AsyncMediaOwner::Clock clock)
      : connection_(connection ? G_DBUS_CONNECTION(g_object_ref(connection)) : nullptr),
        foreground_(std::move(foreground)), clock_(std::move(clock)),
        ui_thread_(std::this_thread::get_id()) {}
  ~Presentation() override {
    Unsubscribe();
    g_clear_object(&connection_); // Never close the shared session connection.
  }
  std::uint64_t Now() const override { return clock_(); }
  bool Foreground() const override { return OnThread() && foreground_(); }

  void Present(const AsyncMediaView& view, std::function<void()> stop, Done done) override {
    auto completion = std::make_shared<Completion>(std::move(done));
    if (!OnThread() || key_ || !Foreground()) { completion->Finish(false); return; }
    key_ = view.key; stop_ = std::move(stop);
    closed_ = false; server_dead_ = false; uncertain_ = false;
    g_autofree gchar* uuid = g_uuid_string_random();
    action_ = std::string("nonet.media.stop.") + uuid;
    const auto self = shared_from_this();
    Connected([self, view, completion](bool connected) {
      if (!connected || !self->Matches(view.key)) { completion->Finish(false); return; }
      self->ResolveServer(view, completion);
    });
  }

  void Update(const AsyncMediaView& view, Done done) override {
    auto completion = std::make_shared<Completion>(std::move(done));
    if (!OnThread() || !Matches(view.key) || !id_ || closed_ || uncertain_ || server_dead_) {
      completion->Finish(false); return;
    }
    Post(view, completion);
  }

  void Exists(const Key& key, Done done) override {
    auto completion = std::make_shared<Completion>(std::move(done));
    if (!OnThread() || !Matches(key) || !id_ || closed_ || uncertain_ || server_dead_ ||
        !connection_ || g_dbus_connection_is_closed(connection_)) {
      completion->Finish(false); return;
    }
    const auto self = shared_from_this();
    const auto server = server_;
    Call(kBus, kBusPath, kBus, "NameHasOwner", g_variant_new("(s)", server.c_str()),
         G_VARIANT_TYPE("(b)"), completion,
         [self, key, server, completion](GVariant* reply) {
      gboolean exists = FALSE; if (reply) g_variant_get(reply, "(b)", &exists);
      if (reply && !exists && self->Matches(key) && self->server_ == server) {
        self->server_dead_ = true; self->closed_ = true; self->uncertain_ = false;
      }
      completion->Finish(exists && self->Matches(key) && self->server_ == server &&
          !self->server_dead_ && !self->closed_ && !self->uncertain_ && self->id_.has_value());
    });
  }

  void Remove(const Key& key, Done done) override {
    auto completion = std::make_shared<Completion>(std::move(done));
    if (!OnThread()) { completion->Finish(false); return; }
    if (!key_) { completion->Finish(true); return; } // A rejected preflight allocated no UI.
    if (!Matches(key) || notifying_) { completion->Finish(false); return; }
    if (server_dead_ || (!id_ && !uncertain_) || (closed_ && !uncertain_)) {
      ClearPurpose(); completion->Finish(true); return;
    }
    // A timeout/malformed Notify reply cannot prove that the server posted
    // nothing. Retain this purpose; never hide uncertainty by admitting another.
    if (uncertain_ || !id_) { ConfirmAbsentServer(key, completion); return; }
    const auto self = shared_from_this();
    const auto expected = *id_;
    withdrawing_ = true;
    Call(server_.c_str(), kPath, kService, "CloseNotification", g_variant_new("(u)", expected),
         G_VARIANT_TYPE_UNIT, completion,
         [self, key, completion](GVariant* reply) {
      if (!self->Matches(key)) { completion->Finish(false); return; }
      self->withdrawing_ = false;
      // The standard explicitly confirms CloseNotification with a method
      // return; an absent-notification error is not an absence proof.
      if (reply || self->closed_ || self->server_dead_) {
        self->ClearPurpose(); completion->Finish(true);
      } else { self->ConfirmAbsentServer(key, completion); }
    });
  }

  void WithdrawRecording(const AsyncMediaView& view, Done done) override {
    const auto self = shared_from_this();
    Update(view, [self, key = view.key, done = std::move(done)](bool updated) mutable {
      if (updated) { done(true); return; }
      const auto stopping = self->stop_;
      self->Remove(key, [stopping, done = std::move(done)](bool removed) mutable {
        if (removed && stopping) stopping();
        done(removed);
      });
    });
  }

 private:
  struct CallData {
    std::shared_ptr<Presentation> owner;
    std::shared_ptr<Completion> completion;
    std::function<void(GVariant*)> receive;
  };
  struct SignalData {
    std::weak_ptr<Presentation> owner;
    Key key;
    std::string server;
  };
  bool OnThread() const noexcept { return std::this_thread::get_id() == ui_thread_; }
  bool Matches(const Key& key) const noexcept { return key_ && key_->SamePurpose(key); }

  void Connected(Done completion) {
    if (connection_) { completion(!g_dbus_connection_is_closed(connection_)); return; }
    struct ConnectData { std::shared_ptr<Presentation> owner; Done done; };
    auto* data = new ConnectData{shared_from_this(), std::move(completion)};
    g_bus_get(G_BUS_TYPE_SESSION, nullptr, [](GObject*, GAsyncResult* result, gpointer pointer) {
      std::unique_ptr<ConnectData> task(static_cast<ConnectData*>(pointer));
      g_autoptr(GError) error = nullptr;
      GDBusConnection* connection = g_bus_get_finish(result, &error);
      task->owner->connection_ = connection;
      try { task->done(connection && !error); } catch (...) {}
    }, data);
  }

  void Call(const char* destination, const char* path, const char* interface,
            const char* method, GVariant* parameters, const GVariantType* expected,
            const std::shared_ptr<Completion>& completion,
            std::function<void(GVariant*)> receive) {
    auto* data = new CallData{shared_from_this(), completion, std::move(receive)};
    // -1 is GIO's documented default IPC timeout, not a new protocol lifetime.
    // Do not cancel a pending Notify on local Stop: its returned ID is needed
    // to reconcile a post that may already have reached the system.
    g_dbus_connection_call(connection_, destination, path, interface, method, parameters,
        expected, G_DBUS_CALL_FLAGS_NO_AUTO_START, -1, nullptr,
        [](GObject* source, GAsyncResult* result, gpointer pointer) {
      std::unique_ptr<CallData> task(static_cast<CallData*>(pointer));
      g_autoptr(GError) error = nullptr;
      g_autoptr(GVariant) reply = g_dbus_connection_call_finish(G_DBUS_CONNECTION(source), result, &error);
      try { task->receive(reply); }
      catch (...) { task->completion->Finish(false); }
    }, data);
  }

  void ResolveServer(const AsyncMediaView& view, const std::shared_ptr<Completion>& completion) {
    const auto self = shared_from_this();
    Call(kBus, kBusPath, kBus, "GetNameOwner", g_variant_new("(s)", kService),
         G_VARIANT_TYPE("(s)"), completion, [self, view, completion](GVariant* reply) {
      if (!reply || !self->Matches(view.key)) { completion->Finish(false); return; }
      const gchar* name = nullptr; g_variant_get(reply, "(&s)", &name);
      if (!name || !g_dbus_is_unique_name(name)) { completion->Finish(false); return; }
      self->server_ = name; self->Subscribe(view.key);
      self->Capabilities(view, completion);
    });
  }

  void ConfirmAbsentServer(const Key& key, const std::shared_ptr<Completion>& completion) {
    if (!Matches(key) || server_.empty() || !connection_ || g_dbus_connection_is_closed(connection_)) {
      completion->Finish(false); return;
    }
    const auto self = shared_from_this();
    const auto server = server_;
    Call(kBus, kBusPath, kBus, "NameHasOwner", g_variant_new("(s)", server.c_str()),
         G_VARIANT_TYPE("(b)"), completion, [self, key, server, completion](GVariant* reply) {
      gboolean exists = TRUE; if (reply) g_variant_get(reply, "(b)", &exists);
      // A typed negative reply proves that this unique daemon is gone even
      // when its change signal was missed. A failed query proves nothing.
      if (reply && !exists && self->Matches(key) && self->server_ == server) {
        self->ClearPurpose(); completion->Finish(true);
      } else { completion->Finish(false); }
    });
  }

  void Capabilities(const AsyncMediaView& view, const std::shared_ptr<Completion>& completion) {
    const auto self = shared_from_this();
    Call(server_.c_str(), kPath, kService, "GetCapabilities", nullptr, G_VARIANT_TYPE("(as)"),
         completion, [self, view, completion](GVariant* reply) {
      if (!reply || !self->Matches(view.key) || self->server_dead_) { completion->Finish(false); return; }
      g_autoptr(GVariant) list = g_variant_get_child_value(reply, 0);
      GVariantIter iter; g_variant_iter_init(&iter, list);
      const gchar* value = nullptr; std::set<std::string> caps;
      while (g_variant_iter_next(&iter, "&s", &value)) caps.emplace(value);
      if (!caps.count("body") || !caps.count("persistence") || !caps.count("actions")) {
        completion->Finish(false); return;
      }
      self->markup_ = caps.count("body-markup") != 0;
      self->Post(view, completion);
    });
  }

  void Post(const AsyncMediaView& view, const std::shared_ptr<Completion>& completion) {
    if (!Matches(view.key) || server_dead_ || uncertain_ || closed_) { completion->Finish(false); return; }
    const auto self = shared_from_this();
    const auto replacing = id_;
    const auto title = Utf8(view.copy.title), body = Utf8(view.copy.body), stop = Utf8(view.copy.stop);
    g_autofree gchar* escaped = markup_ ? g_markup_escape_text(body.c_str(), -1) : nullptr;
    GVariantBuilder actions, hints;
    g_variant_builder_init(&actions, G_VARIANT_TYPE("as"));
    g_variant_builder_add(&actions, "s", action_.c_str()); g_variant_builder_add(&actions, "s", stop.c_str());
    g_variant_builder_init(&hints, G_VARIANT_TYPE("a{sv}"));
    g_variant_builder_add(&hints, "{sv}", "resident", g_variant_new_boolean(TRUE));
    g_variant_builder_add(&hints, "{sv}", "transient", g_variant_new_boolean(FALSE));
    g_variant_builder_add(&hints, "{sv}", "suppress-sound", g_variant_new_boolean(TRUE));
    notifying_ = true; uncertain_ = true;
    Call(server_.c_str(), kPath, kService, "Notify",
         g_variant_new("(susss@as@a{sv}i)", "NoNetChat", replacing.value_or(0), "audio-card",
                       title.c_str(), escaped ? escaped : body.c_str(),
                       g_variant_builder_end(&actions), g_variant_builder_end(&hints), 0),
         G_VARIANT_TYPE("(u)"), completion, [self, view, replacing, completion](GVariant* reply) {
      self->notifying_ = false;
      if (!self->Matches(view.key)) { completion->Finish(false); return; }
      if (self->server_dead_) { self->uncertain_ = false; completion->Finish(false); return; }
      if (!reply) { completion->Finish(false); return; }
      guint32 id = 0; g_variant_get(reply, "(u)", &id);
      if (!id) { completion->Finish(false); return; }
      self->id_ = id; self->uncertain_ = false;
      auto& used = self->used_ids_[self->server_];
      const bool reused = !replacing && used.count(id) != 0;
      used.insert(id);
      self->closed_ = self->early_closed_.count(id) != 0;
      self->early_closed_.clear();
      // A replacement must preserve its original server ID. Otherwise the old
      // UI may still exist; retain uncertainty rather than silently abandoning it.
      if (replacing && *replacing != id) self->uncertain_ = true;
      completion->Finish(!reused && !self->uncertain_ && !self->closed_);
    });
  }

  void Subscribe(const Key& key) {
    Unsubscribe();
    const auto weak = weak_from_this();
    const auto add = [&](const char* sender, const char* interface, const char* member,
                         const char* path, const char* arg0) {
      auto* data = new SignalData{weak, key, server_};
      const auto id = g_dbus_connection_signal_subscribe(connection_, sender, interface, member,
          path, arg0, G_DBUS_SIGNAL_FLAGS_NONE,
          [](GDBusConnection*, const gchar* sender_name, const gchar*, const gchar*,
             const gchar* signal, GVariant* args, gpointer pointer) {
        const auto* data = static_cast<SignalData*>(pointer);
        try {
          const auto self = data->owner.lock();
          if (!self || !self->OnThread() || !self->Matches(data->key) || self->server_ != data->server) return;
          self->Signal(data->key, sender_name, signal, args);
        } catch (...) {} // Never unwind through a GIO C callback.
      }, data, [](gpointer pointer) { delete static_cast<SignalData*>(pointer); });
      subscriptions_.push_back(id);
    };
    add(server_.c_str(), kService, "NotificationClosed", kPath, nullptr);
    add(server_.c_str(), kService, "ActionInvoked", kPath, nullptr);
    add(kBus, kBus, "NameOwnerChanged", kBusPath, kService);
  }

  void Signal(const Key& key, const char* sender, const char* name, GVariant* args) {
    if (g_strcmp0(name, "NameOwnerChanged") == 0) {
      if (!g_variant_is_of_type(args, G_VARIANT_TYPE("(sss)"))) return;
      const gchar *service, *before, *after; g_variant_get(args, "(&s&s&s)", &service, &before, &after);
      if (g_strcmp0(service, kService) || server_ != before || server_ == after) return;
      server_dead_ = true; closed_ = true; uncertain_ = false;
      const auto callback = stop_; if (callback) callback(); return;
    }
    if (server_ != sender || !Matches(key)) return;
    if (g_strcmp0(name, "NotificationClosed") == 0 && g_variant_is_of_type(args, G_VARIANT_TYPE("(uu)"))) {
      guint32 id, reason; g_variant_get(args, "(uu)", &id, &reason); (void)reason;
      if (notifying_ && !id_) early_closed_.insert(id);
      if (id_ && *id_ == id) {
        closed_ = true;
        const auto callback = stop_; if (!withdrawing_ && callback) callback();
      }
    } else if (g_strcmp0(name, "ActionInvoked") == 0 && g_variant_is_of_type(args, G_VARIANT_TYPE("(us)"))) {
      guint32 id; const gchar* action; g_variant_get(args, "(u&s)", &id, &action);
      if (id && action_ == action && ((!id_ && (notifying_ || uncertain_)) || (id_ && *id_ == id))) {
        if (!id_ && uncertain_ && !notifying_ && !server_dead_) {
          // Notify may have reached the daemon even when its reply was lost.
          // The original opaque action, from that unique daemon, binds its
          // real ID to this retired initial post. Reconcile only for Stop;
          // an ambiguous/reused ID remains owned and never grants capture.
          auto& used = used_ids_[server_];
          if (used.insert(id).second) { id_ = id; uncertain_ = false; }
        }
        const auto callback = stop_; if (callback) callback();
      }
    }
  }

  void Unsubscribe() noexcept {
    if (connection_) for (const auto id : subscriptions_) g_dbus_connection_signal_unsubscribe(connection_, id);
    subscriptions_.clear();
  }
  void ClearPurpose() {
    Unsubscribe(); key_.reset(); id_.reset(); stop_ = nullptr;
    action_.clear(); server_.clear(); early_closed_.clear();
    uncertain_ = false; closed_ = false; withdrawing_ = false;
  }

  GDBusConnection* connection_ = nullptr;
  std::function<bool()> foreground_;
  AsyncMediaOwner::Clock clock_;
  const std::thread::id ui_thread_;
  std::optional<Key> key_;
  std::optional<std::uint32_t> id_;
  std::function<void()> stop_;
  std::string server_, action_;
  std::vector<guint> subscriptions_;
  std::map<std::string, std::set<std::uint32_t>> used_ids_;
  std::set<std::uint32_t> early_closed_;
  bool closed_ = false, server_dead_ = false, uncertain_ = false;
  bool notifying_ = false, withdrawing_ = false, markup_ = false;
};

struct WindowReference {
  GWeakRef value;
  explicit WindowReference(GtkWindow* window) { g_weak_ref_init(&value, window); }
  ~WindowReference() { g_weak_ref_clear(&value); }
  bool Foreground() {
    g_autoptr(GObject) object = G_OBJECT(g_weak_ref_get(&value));
    return object && GTK_IS_WINDOW(object) && gtk_window_is_active(GTK_WINDOW(object));
  }
};
}  // namespace

std::shared_ptr<AsyncMediaPresentation> MakeLinuxMediaPresentationForBus(
    GDBusConnection* connection, std::function<bool()> foreground, AsyncMediaOwner::Clock clock) {
  return std::make_shared<Presentation>(connection, std::move(foreground), std::move(clock));
}
std::shared_ptr<AsyncMediaPresentation> MakeLinuxMediaPresentation(GtkWindow* window) {
  const auto reference = std::make_shared<WindowReference>(window);
  return MakeLinuxMediaPresentationForBus(nullptr, [reference] { return reference->Foreground(); }, [] {
    timespec time{};
    if (clock_gettime(CLOCK_BOOTTIME, &time) != 0 || time.tv_sec < 0) {
      throw std::runtime_error("Continuous native clock unavailable");
    }
    return std::uint64_t(time.tv_sec) * 1000 + std::uint64_t(time.tv_nsec) / 1'000'000;
  });
}
}  // namespace nonet
