#include "my_application.h"

#include <flutter_linux/flutter_linux.h>
#include <fcntl.h>
#include <glib-unix.h>
#include <sys/stat.h>
#include <unistd.h>

#include <cerrno>
#include <functional>
#include <memory>
#include <string>
#include <utility>
#ifdef GDK_WINDOWING_X11
#include <gdk/gdkx.h>
#endif
#ifdef GDK_WINDOWING_WAYLAND
#include <gdk/gdkwayland.h>
#endif

#include "flutter/generated_plugin_registrant.h"
#include "local_media_indicator.h"
#include "local_media_presentation.h"
#include "../native/monitor_recording_program.h"

class RelayPortalRequest;

struct _MyApplication {
  GtkApplication parent_instance;
  char** dart_entrypoint_arguments;
  GtkWindow* window;
  GDBusConnection* session_bus;
  gchar* session_name;
  guint session_object;
  gboolean owns_session_name;
  gboolean first_frame;
  gboolean start_hidden;
  gboolean relay_window_hidden;
  gboolean hidden_exit_claimed;
  guint background_stop_signal;
  guint hidden_exit_idle;
  std::shared_ptr<RelayPortalRequest>* portal_request;
  FlMethodChannel* relay_channel;
  GDBusProxy* power;
  GCancellable* power_request;
  guint relay_inhibit;
  gboolean relay_live;
};

G_DEFINE_TYPE(MyApplication, my_application, GTK_TYPE_APPLICATION)

namespace {
void schedule_hidden_close(MyApplication* self) {
  if (!self->first_frame || !self->hidden_exit_claimed ||
      !self->window || self->hidden_exit_idle) return;
  self->hidden_exit_idle = g_idle_add([](gpointer data) -> gboolean {
    auto* app = MY_APPLICATION(data);
    app->hidden_exit_idle = 0;
    if (app->hidden_exit_claimed && app->window) gtk_window_close(app->window);
    return G_SOURCE_REMOVE;
  }, self);
}
}  // namespace

static void first_frame_cb(MyApplication* self, FlView* view) {
  // Realize the engine's state monitor before showing the toplevel.
  self->first_frame = TRUE;
  if (!self->start_hidden)
    gtk_widget_show(gtk_widget_get_toplevel(GTK_WIDGET(view)));
  schedule_hidden_close(self);
}

namespace {
constexpr char kRelayLaunchArgument[] = "--nonetchat-relay";
constexpr char kSessionObject[] = "/com/nonetchat/RelayWindow";
constexpr char kSessionInterface[] = "com.nonetchat.RelayWindow";
constexpr char kRelayDesktopFile[] = APPLICATION_ID ".Relay.desktop";

bool inside_flatpak() {
  return g_file_test("/.flatpak-info", G_FILE_TEST_EXISTS);
}

void release_background_stop_signal(MyApplication* self) {
  if (!self->background_stop_signal) return;
  g_source_remove(self->background_stop_signal);
  self->background_stop_signal = 0;
}

void hold_background_stop_signal(MyApplication* self) {
  if (self->background_stop_signal) return;
  self->background_stop_signal = g_unix_signal_add(
      SIGTERM, [](gpointer data) -> gboolean {
        auto* app = MY_APPLICATION(data);
        app->hidden_exit_claimed = TRUE;
        schedule_hidden_close(app);
        return G_SOURCE_CONTINUE;
      }, self);
}

gchar* session_name() {
  g_autofree gchar* data_root =
      g_canonicalize_filename(g_get_user_data_dir(), nullptr);
  g_autofree gchar* config_root =
      g_canonicalize_filename(g_get_user_config_dir(), nullptr);
  g_autoptr(GChecksum) scope = g_checksum_new(G_CHECKSUM_SHA256);
  g_checksum_update(scope, reinterpret_cast<const guchar*>(data_root),
                    strlen(data_root) + 1);
  g_checksum_update(scope, reinterpret_cast<const guchar*>(config_root),
                    strlen(config_root) + 1);
  const char installation = inside_flatpak() ? 'f' : 'n';
  g_checksum_update(scope, reinterpret_cast<const guchar*>(&installation), 1);
  return g_strdup_printf("%s.RelayWindow.p%s", APPLICATION_ID,
                         g_checksum_get_string(scope));
}

void present_window(MyApplication* self) {
  self->start_hidden = FALSE;
  self->relay_window_hidden = FALSE;
  release_background_stop_signal(self);
  if (self->window && self->first_frame) gtk_window_present(self->window);
}

void session_call(GDBusConnection*, const gchar*, const gchar*, const gchar*,
                  const gchar* method, GVariant*,
                  GDBusMethodInvocation* invocation, gpointer data) {
  auto* self = MY_APPLICATION(data);
  if (g_strcmp0(method, "Present") == 0 && self->owns_session_name &&
      !self->hidden_exit_claimed) {
    present_window(self);
    g_dbus_method_invocation_return_value(invocation, g_variant_new("()"));
    return;
  }
  g_dbus_method_invocation_return_error_literal(
      invocation, G_DBUS_ERROR, G_DBUS_ERROR_UNKNOWN_METHOD, "Window unavailable");
}

const GDBusInterfaceVTable kSessionMethods = {session_call, nullptr, nullptr, {}};

enum class SessionRoute { owner, forwarded, unavailable, refused };

SessionRoute open_session(MyApplication* self) {
  self->session_bus = g_bus_get_sync(G_BUS_TYPE_SESSION, nullptr, nullptr);
  if (!self->session_bus) return SessionRoute::unavailable;
  self->session_name = session_name();
  g_autoptr(GDBusNodeInfo) node = g_dbus_node_info_new_for_xml(
      "<node><interface name='com.nonetchat.RelayWindow'>"
      "<method name='Present'/></interface></node>", nullptr);
  self->session_object = g_dbus_connection_register_object(
      self->session_bus, kSessionObject, node->interfaces[0], &kSessionMethods,
      self, nullptr, nullptr);
  if (!self->session_object) return SessionRoute::unavailable;
  // RequestName(DO_NOT_QUEUE) never promotes the losing launch later.
  g_autoptr(GVariant) claimed = g_dbus_connection_call_sync(
      self->session_bus, "org.freedesktop.DBus", "/org/freedesktop/DBus",
      "org.freedesktop.DBus", "RequestName",
      g_variant_new("(su)", self->session_name, 4u), G_VARIANT_TYPE("(u)"),
      G_DBUS_CALL_FLAGS_NONE, 5000, nullptr, nullptr);
  if (!claimed) return SessionRoute::unavailable;
  guint32 result = 0;
  g_variant_get(claimed, "(u)", &result);
  if (result == 1) {
    self->owns_session_name = TRUE;
    return SessionRoute::owner;
  }
  if (result != 3) return SessionRoute::refused;
  if (self->start_hidden) return SessionRoute::forwarded;
  g_autoptr(GVariant) owner = g_dbus_connection_call_sync(
      self->session_bus, "org.freedesktop.DBus", "/org/freedesktop/DBus",
      "org.freedesktop.DBus", "GetNameOwner",
      g_variant_new("(s)", self->session_name), G_VARIANT_TYPE("(s)"),
      G_DBUS_CALL_FLAGS_NONE, 5000, nullptr, nullptr);
  if (!owner) return SessionRoute::refused;
  const gchar* original = nullptr;
  g_variant_get(owner, "(&s)", &original);
  g_autoptr(GVariant) presented = g_dbus_connection_call_sync(
      self->session_bus, original, kSessionObject, kSessionInterface, "Present",
      nullptr, G_VARIANT_TYPE("()"), G_DBUS_CALL_FLAGS_NO_AUTO_START, 5000,
      nullptr, nullptr);
  return presented ? SessionRoute::forwarded : SessionRoute::refused;
}

void close_session(MyApplication* self) {
  if (self->session_object)
    g_dbus_connection_unregister_object(self->session_bus, self->session_object);
  if (self->owns_session_name && !g_dbus_connection_is_closed(self->session_bus)) {
    auto* release = g_dbus_connection_call_sync(
        self->session_bus, "org.freedesktop.DBus", "/org/freedesktop/DBus",
        "org.freedesktop.DBus", "ReleaseName",
        g_variant_new("(s)", self->session_name), G_VARIANT_TYPE("(u)"),
        G_DBUS_CALL_FLAGS_NONE, 5000, nullptr, nullptr);
    if (release) g_variant_unref(release);
  }
  self->session_object = 0;
  self->owns_session_name = FALSE;
  g_clear_pointer(&self->session_name, g_free);
  g_clear_object(&self->session_bus);
}

struct FileDescriptor {
  const int value;
  explicit FileDescriptor(int descriptor) : value(descriptor) {}
  FileDescriptor(const FileDescriptor&) = delete;
  ~FileDescriptor() { if (value >= 0) close(value); }
};

gchar* relay_desktop_entry() {
  g_autofree gchar* path = g_file_read_link("/proc/self/exe", nullptr);
  if (!path || !g_path_is_absolute(path) || !g_utf8_validate(path, -1, nullptr) ||
      !g_file_test(path, G_FILE_TEST_IS_EXECUTABLE)) return nullptr;
  std::string command;
  if (strchr(path, '%')) {
    // GLib checks that argv[0] exists before it expands desktop field codes.
    if (!g_file_test("/usr/bin/env", G_FILE_TEST_IS_EXECUTABLE)) return nullptr;
    command = "/usr/bin/env -- ";
  }
  command += '"';
  for (const auto* next = path; *next; ++next) {
    if (*next == '\\' || *next == '"' || *next == '$' || *next == '`')
      command += '\\';
    if (*next == '%') command += '%';
    command += *next;
  }
  command += "\" ";
  command += kRelayLaunchArgument;

  g_autoptr(GKeyFile) entry = g_key_file_new();
  g_key_file_set_string(entry, "Desktop Entry", "Type", "Application");
  g_key_file_set_string(entry, "Desktop Entry", "Name", "NoNetChat");
  g_key_file_set_boolean(entry, "Desktop Entry", "NoDisplay", TRUE);
  g_key_file_set_string(entry, "Desktop Entry", "Exec", command.c_str());
  return g_key_file_to_data(entry, nullptr, nullptr);
}

enum class DesktopEntry { absent, owned, conflict };

DesktopEntry inspect_desktop_entry(int directory, const char* name,
                                   const char* expected, struct stat* info) {
  const FileDescriptor file(openat(directory, name,
      O_RDONLY | O_NONBLOCK | O_NOFOLLOW | O_CLOEXEC));
  if (file.value < 0)
    return errno == ENOENT ? DesktopEntry::absent : DesktopEntry::conflict;
  std::string actual(strlen(expected), '\0');
  if (fstat(file.value, info) != 0 || !S_ISREG(info->st_mode) ||
      info->st_uid != geteuid() || info->st_nlink != 1 ||
      info->st_size != static_cast<off_t>(actual.size()))
    return DesktopEntry::conflict;
  const auto size = read(file.value, actual.data(), actual.size());
  return size == static_cast<ssize_t>(actual.size()) && actual == expected
      ? DesktopEntry::owned : DesktopEntry::conflict;
}

bool publish_desktop_entry(int directory, const char* expected) {
  g_autofree gchar* nonce = g_uuid_string_random();
  g_autofree gchar* temporary = g_strconcat(".nonetchat-relay-", nonce, nullptr);
  const FileDescriptor draft(openat(directory, temporary,
      O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600));
  if (draft.value < 0) return false;
  const auto size = strlen(expected);
  const bool published =
      write(draft.value, expected, size) == static_cast<ssize_t>(size) &&
      fsync(draft.value) == 0 &&
      linkat(directory, temporary, directory, kRelayDesktopFile, 0) == 0;
  const bool removed = unlinkat(directory, temporary, 0) == 0;
  return published && removed && fsync(directory) == 0;
}

bool remove_desktop_entry(int directory, const char* expected,
                          const struct stat& original) {
  g_autofree gchar* nonce = g_uuid_string_random();
  g_autofree gchar* temporary = g_strconcat(".nonetchat-relay-", nonce, nullptr);
  if (mkdirat(directory, temporary, 0700) != 0) return false;
  const FileDescriptor retired(openat(directory, temporary,
      O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC));
  if (retired.value < 0) return false;
  bool removed = false;
  // Check identity again after moving the entry out of the public name.
  if (renameat2(directory, kRelayDesktopFile, retired.value, "entry",
                RENAME_NOREPLACE) == 0) {
    struct stat moved{};
    if (inspect_desktop_entry(retired.value, "entry", expected, &moved) ==
            DesktopEntry::owned &&
        moved.st_dev == original.st_dev && moved.st_ino == original.st_ino) {
      removed = unlinkat(retired.value, "entry", 0) == 0;
    } else {
      renameat2(retired.value, "entry", directory, kRelayDesktopFile,
                RENAME_NOREPLACE);
    }
  }
  const bool cleared = unlinkat(directory, temporary, AT_REMOVEDIR) == 0;
  return removed && cleared && fsync(directory) == 0;
}

bool set_desktop_autostart(bool enabled) {
  g_autofree gchar* folder =
      g_build_filename(g_get_user_config_dir(), "autostart", nullptr);
  if (enabled && g_mkdir_with_parents(folder, 0700) != 0) return false;
  const FileDescriptor directory(open(folder,
      O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC));
  if (directory.value < 0) return !enabled && errno == ENOENT;
  g_autofree gchar* expected = relay_desktop_entry();
  if (!expected) return false;
  struct stat original{};
  const auto state = inspect_desktop_entry(directory.value, kRelayDesktopFile,
                                           expected, &original);
  if (state == DesktopEntry::conflict) return false;
  if (state == DesktopEntry::absent)
    return !enabled || publish_desktop_entry(directory.value, expected);
  return enabled || remove_desktop_entry(directory.value, expected, original);
}

bool desktop_autostart_registered() {
  g_autofree gchar* folder =
      g_build_filename(g_get_user_config_dir(), "autostart", nullptr);
  const FileDescriptor directory(open(folder,
      O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC));
  g_autofree gchar* expected = relay_desktop_entry();
  struct stat original{};
  return directory.value >= 0 && expected &&
      inspect_desktop_entry(directory.value, kRelayDesktopFile, expected,
                            &original) == DesktopEntry::owned;
}

constexpr char kPortalName[] = "org.freedesktop.portal.Desktop";
constexpr char kPortalObject[] = "/org/freedesktop/portal/desktop";
constexpr char kPortalBackground[] = "org.freedesktop.portal.Background";
constexpr char kPortalRequest[] = "org.freedesktop.portal.Request";
}  // namespace

// Keep the original connection, portal owner and request through its reply and
// Close. A replacement portal cannot complete this settings gesture.
class RelayPortalRequest : public std::enable_shared_from_this<RelayPortalRequest> {
 public:
  RelayPortalRequest(MyApplication* app, bool enabled, const char* reason,
                     std::function<void(bool)> on_finished)
      : app_(MY_APPLICATION(g_object_ref(app))),
        bus_(G_DBUS_CONNECTION(g_object_ref(app->session_bus))),
        enabled_(enabled), reason_(reason ? reason : ""),
        on_finished_(std::move(on_finished)) {}

  ~RelayPortalRequest() {
    g_object_unref(bus_);
    g_object_unref(app_);
  }

  bool enabling() const { return enabled_; }

  void Start() {
    if (!enabled_) {
      Watch();
      return;
    }
    window_ = gtk_widget_get_window(GTK_WIDGET(app_->window));
    if (!window_) {
      Finish(false);
      return;
    }
    g_object_ref(window_);
#ifdef GDK_WINDOWING_X11
    if (GDK_IS_X11_WINDOW(window_)) {
      g_autofree gchar* parent =
          g_strdup_printf("x11:%lx", gdk_x11_window_get_xid(window_));
      parent_ = parent;
      Watch();
      return;
    }
#endif
#ifdef GDK_WINDOWING_WAYLAND
    if (GDK_IS_WAYLAND_WINDOW(window_)) {
      auto* hold = Hold();
      exported_ = gdk_wayland_window_export_handle(
          window_, [](GdkWindow*, const char* handle, gpointer data) {
            const auto request = *static_cast<Pointer*>(data);
            if (request->finished_) return;
            if (!handle || !*handle) {
              request->Finish(false);
              return;
            }
            request->parent_ = std::string("wayland:") + handle;
            request->Watch();
          }, hold, Release);
      if (exported_) return;
      delete hold;
    }
#endif
    Finish(false);
  }

  void Cancel() {
    if (finished_ || cancelled_) return;
    cancelled_ = true;
    if (!submitted_) Finish(false);
    else if (method_returned_) Close();
  }

 private:
  using Pointer = std::shared_ptr<RelayPortalRequest>;
  Pointer* Hold() { return new Pointer(shared_from_this()); }
  static void Release(gpointer data) { delete static_cast<Pointer*>(data); }

  void Watch() {
    watch_ = g_bus_watch_name_on_connection(
        bus_, kPortalName, G_BUS_NAME_WATCHER_FLAGS_AUTO_START,
        [](GDBusConnection*, const char*, const char* owner, gpointer data) {
          const auto request = *static_cast<Pointer*>(data);
          if (request->finished_ || request->submitted_) return;
          request->owner_ = owner;
          request->Submit();
        },
        [](GDBusConnection*, const char*, gpointer data) {
          const auto request = *static_cast<Pointer*>(data);
          if (!request->finished_) request->Finish(false);
        }, Hold(), Release);
  }

  bool OriginalWindow() const {
    return !enabled_ || (app_->window &&
        gtk_widget_get_visible(GTK_WIDGET(app_->window)) &&
        gtk_widget_get_window(GTK_WIDGET(app_->window)) == window_);
  }

  void Submit() {
    const auto* sender = g_dbus_connection_get_unique_name(bus_);
    if (!sender || *sender != ':' || !OriginalWindow()) {
      Finish(false);
      return;
    }
    g_autofree gchar* component = g_strdup(sender + 1);
    g_strdelimit(component, ".", '_');
    g_autofree gchar* nonce = g_uuid_string_random();
    g_strdelimit(nonce, "-", '_');
    g_autofree gchar* token = g_strconcat("nonetchat_", nonce, nullptr);
    path_ = std::string(kPortalObject) + "/request/" + component + "/" + token;
    response_ = g_dbus_connection_signal_subscribe(
        bus_, owner_.c_str(), kPortalRequest, "Response", path_.c_str(),
        nullptr, G_DBUS_SIGNAL_FLAGS_NONE,
        [](GDBusConnection*, const char*, const char*, const char*, const char*,
           GVariant* parameters, gpointer data) {
          const auto request = *static_cast<Pointer*>(data);
          if (request->finished_ || request->responded_ ||
              !g_variant_is_of_type(parameters, G_VARIANT_TYPE("(ua{sv})"))) return;
          guint32 code = 0;
          g_autoptr(GVariant) details = nullptr;
          g_variant_get(parameters, "(u@a{sv})", &code, &details);
          gboolean background = FALSE, autostart = FALSE;
          request->accepted_ = code == 0 &&
              g_variant_lookup(details, "background", "b", &background) &&
              g_variant_lookup(details, "autostart", "b", &autostart) &&
              background && (autostart == request->enabled_);
          request->responded_ = true;
          request->Settle();
        }, Hold(), Release);

    GVariantBuilder options;
    g_variant_builder_init(&options, G_VARIANT_TYPE_VARDICT);
    g_variant_builder_add(&options, "{sv}", "handle_token", g_variant_new_string(token));
    g_variant_builder_add(&options, "{sv}", "autostart", g_variant_new_boolean(enabled_));
    if (enabled_) {
      const char* command[] = {"nonetchat", kRelayLaunchArgument, nullptr};
      g_variant_builder_add(&options, "{sv}", "commandline", g_variant_new_strv(command, -1));
      if (!reason_.empty())
        g_variant_builder_add(&options, "{sv}", "reason", g_variant_new_string(reason_.c_str()));
    }
    submitted_ = true;
    g_dbus_connection_call(bus_, owner_.c_str(), kPortalObject, kPortalBackground,
        "RequestBackground",
        g_variant_new("(s@a{sv})", parent_.c_str(), g_variant_builder_end(&options)),
        G_VARIANT_TYPE("(o)"), G_DBUS_CALL_FLAGS_NO_AUTO_START, -1, nullptr,
        [](GObject* bus, GAsyncResult* result, gpointer data) {
          const std::unique_ptr<Pointer> hold(static_cast<Pointer*>(data));
          auto& request = **hold;
          g_autoptr(GVariant) reply =
              g_dbus_connection_call_finish(G_DBUS_CONNECTION(bus), result, nullptr);
          if (request.finished_) return;
          const char* handle = nullptr;
          if (reply) g_variant_get(reply, "(&o)", &handle);
          if (!handle || request.path_ != handle) {
            request.cancelled_ = true;
            if (handle) request.path_ = handle;
          }
          request.method_returned_ = true;
          request.Settle();
        }, Hold());
  }

  void Settle() {
    if (finished_ || !method_returned_) return;
    if (cancelled_ || !OriginalWindow()) Close();
    else if (responded_) Finish(accepted_);
  }

  void Close() {
    if (closing_ || finished_) return;
    closing_ = true;
    g_dbus_connection_call(bus_, owner_.c_str(), path_.c_str(), kPortalRequest,
        "Close", nullptr, G_VARIANT_TYPE("()"), G_DBUS_CALL_FLAGS_NO_AUTO_START,
        -1, nullptr, [](GObject* bus, GAsyncResult* result, gpointer data) {
          const std::unique_ptr<Pointer> hold(static_cast<Pointer*>(data));
          if (auto* reply = g_dbus_connection_call_finish(
                  G_DBUS_CONNECTION(bus), result, nullptr))
            g_variant_unref(reply);
          (*hold)->Finish(false);
        }, Hold());
  }

  void Finish(bool accepted) {
    if (finished_) return;
    finished_ = true;
    if (response_) g_dbus_connection_signal_unsubscribe(bus_, response_);
    if (watch_) g_bus_unwatch_name(watch_);
#ifdef GDK_WINDOWING_WAYLAND
    if (exported_ && !gdk_window_is_destroyed(window_))
      gdk_wayland_window_unexport_handle(window_);
#endif
    g_clear_object(&window_);
    if (app_->portal_request && app_->portal_request->get() == this)
      delete std::exchange(app_->portal_request, nullptr);
    std::exchange(on_finished_, {})(accepted);
  }

  MyApplication* const app_;
  GDBusConnection* const bus_;
  const bool enabled_;
  const std::string reason_;
  std::function<void(bool)> on_finished_;
  std::string parent_, path_, owner_;
  GdkWindow* window_ = nullptr;
  guint watch_ = 0, response_ = 0;
  bool exported_ = false, submitted_ = false, method_returned_ = false;
  bool responded_ = false, accepted_ = false, cancelled_ = false;
  bool closing_ = false, finished_ = false;
};

namespace {
void window_destroyed(GtkWidget*, gpointer data) {
  MY_APPLICATION(data)->window = nullptr;
}
}  // namespace

// UPower is read asynchronously; GTK owns a session suspend inhibitor only.
// No sleep, screen-lock or system policy is changed, including under WSL.
static gboolean externally_powered(MyApplication* self, gboolean* known) {
  g_autofree gchar* owner = self->power ? g_dbus_proxy_get_name_owner(self->power) : nullptr;
  g_autoptr(GVariant) battery = owner
      ? g_dbus_proxy_get_cached_property(self->power, "OnBattery") : nullptr;
  *known = battery != nullptr && g_variant_is_of_type(battery, G_VARIANT_TYPE_BOOLEAN);
  return *known && !g_variant_get_boolean(battery);
}
static void release_relay(MyApplication* self) {
  if (self->relay_inhibit) gtk_application_uninhibit(GTK_APPLICATION(self), self->relay_inhibit);
  self->relay_inhibit = 0;
}
static void power_changed(GDBusProxy*, GVariant*, const gchar* const*, gpointer data) {
  auto* self = MY_APPLICATION(data);
  gboolean known;
  if (!externally_powered(self, &known)) release_relay(self);
  if (self->relay_channel) fl_method_channel_invoke_method(self->relay_channel, "changed", nullptr, nullptr, nullptr, nullptr);
}
static void power_owner_changed(GObject*, GParamSpec*, gpointer data) {
  power_changed(nullptr, nullptr, nullptr, data);
}
static void power_ready(GObject*, GAsyncResult* result, gpointer data) {
  auto* self = MY_APPLICATION(data);
  g_autoptr(GError) error = nullptr;
  GDBusProxy* power = g_dbus_proxy_new_for_bus_finish(result, &error);
  if (self->relay_live && power) {
    self->power = power;
    g_signal_connect(power, "g-properties-changed", G_CALLBACK(power_changed), self);
    g_signal_connect(power, "notify::g-name-owner", G_CALLBACK(power_owner_changed), self);
    power_changed(power, nullptr, nullptr, self);
  } else if (power) g_object_unref(power);
  g_object_unref(self);
}
static void relay_call(FlMethodChannel*, FlMethodCall* call, gpointer data) {
  auto* self = MY_APPLICATION(data);
  const gchar* name = fl_method_call_get_name(call);
  gboolean known;
  const gboolean powered = externally_powered(self, &known);
  const bool session_available = self->owns_session_name &&
      !g_dbus_connection_is_closed(self->session_bus);
  const bool foreground = self->window && self->first_frame &&
      gtk_widget_get_visible(GTK_WIDGET(self->window)) &&
      gtk_window_is_active(self->window) && !self->hidden_exit_claimed;
  g_autoptr(FlValue) value = nullptr;
  if (strcmp(name, "state") == 0) {
    value = fl_value_new_map();
    fl_value_set_string_take(value, "powered", known ? fl_value_new_bool(powered) : fl_value_new_null());
    fl_value_set_string_take(value, "backgroundAvailable",
        fl_value_new_bool(session_available));
  } else if (strcmp(name, "setBackground") == 0) {
    FlValue* args = fl_method_call_get_args(call);
    FlValue* enabled = fl_value_get_type(args) == FL_VALUE_TYPE_MAP
        ? fl_value_lookup_string(args, "enabled") : nullptr;
    const bool valid = enabled && fl_value_get_type(enabled) == FL_VALUE_TYPE_BOOL;
    const bool activate = valid && fl_value_get_bool(enabled);
    const bool admissible = valid && (!activate || (foreground && session_available));
    if (admissible && inside_flatpak()) {
      if (session_available && !self->portal_request) {
        FlValue* reason = fl_value_lookup_string(args, "reason");
        const char* explanation = reason && fl_value_get_type(reason) == FL_VALUE_TYPE_STRING
            ? fl_value_get_string(reason) : nullptr;
        const auto reply = std::shared_ptr<FlMethodCall>(
            FL_METHOD_CALL(g_object_ref(call)), g_object_unref);
        const auto request = std::make_shared<RelayPortalRequest>(
            self, activate, explanation, [reply](bool approved) {
              g_autoptr(FlValue) result = fl_value_new_bool(approved);
              fl_method_call_respond_success(reply.get(), result, nullptr);
            });
        self->portal_request = new std::shared_ptr<RelayPortalRequest>(request);
        request->Start();
        return;
      }
      value = fl_value_new_bool(false);
    } else {
      value = fl_value_new_bool(admissible && set_desktop_autostart(activate));
    }
  } else if (strcmp(name, "cancelBackgroundEnable") == 0) {
    if (self->portal_request) {
      const auto request = *self->portal_request;
      if (request->enabling()) request->Cancel();
    }
  } else if (strcmp(name, "hideForRelay") == 0) {
    const bool hide = foreground && session_available;
    if (hide) {
      hold_background_stop_signal(self);
      self->relay_window_hidden = TRUE;
      gtk_widget_hide(GTK_WIDGET(self->window));
    }
    value = fl_value_new_bool(hide);
  } else if (strcmp(name, "hiddenLaunch") == 0) {
    value = fl_value_new_bool(self->start_hidden);
  } else if (strcmp(name, "backgroundLaunchRegistered") == 0) {
    value = fl_value_new_bool(session_available &&
        (inside_flatpak() || desktop_autostart_registered()));
  } else if (strcmp(name, "claimHiddenExit") == 0) {
    const bool claim = (self->start_hidden || self->relay_window_hidden) &&
                       !self->hidden_exit_claimed;
    if (claim) {
      self->hidden_exit_claimed = TRUE;
      schedule_hidden_close(self);
    }
    value = fl_value_new_bool(claim);
  } else if (strcmp(name, "cancelHiddenExit") == 0) {
    self->hidden_exit_claimed = FALSE;
  } else if (strcmp(name, "active") == 0) {
    FlValue* args = fl_method_call_get_args(call);
    FlValue* enabled = fl_value_get_type(args) == FL_VALUE_TYPE_MAP ? fl_value_lookup_string(args, "enabled") : nullptr;
    const bool active = powered && enabled && fl_value_get_type(enabled) == FL_VALUE_TYPE_BOOL && fl_value_get_bool(enabled);
    if (!active) release_relay(self);
    else if (!self->relay_inhibit) self->relay_inhibit = gtk_application_inhibit(GTK_APPLICATION(self),
        gtk_application_get_active_window(GTK_APPLICATION(self)), GTK_APPLICATION_INHIBIT_SUSPEND,
        "NoNetChat relay mode");
    value = fl_value_new_bool(self->relay_inhibit != 0);
  } else { fl_method_call_respond_not_implemented(call, nullptr); return; }
  fl_method_call_respond_success(call, value, nullptr);
}
static void stop_relay(MyApplication* self) {
  self->relay_live = FALSE;
  release_background_stop_signal(self);
  if (self->hidden_exit_idle) {
    g_source_remove(self->hidden_exit_idle);
    self->hidden_exit_idle = 0;
  }
  release_relay(self);
  if (self->power_request) g_cancellable_cancel(self->power_request);
  if (self->power) g_signal_handlers_disconnect_by_data(self->power, self);
  if (self->relay_channel) fl_method_channel_set_method_call_handler(self->relay_channel, nullptr, nullptr, nullptr);
  g_clear_object(&self->relay_channel);
  g_clear_object(&self->power);
  g_clear_object(&self->power_request);
}

// Implements GApplication::activate.
static void my_application_activate(GApplication* application) {
  MyApplication* self = MY_APPLICATION(application);
  if (self->window) {
    present_window(self);
    return;
  }
  GtkWindow* window =
      GTK_WINDOW(gtk_application_window_new(GTK_APPLICATION(application)));
  self->window = window;
  g_signal_connect(window, "destroy", G_CALLBACK(window_destroyed), self);
  if (self->start_hidden) hold_background_stop_signal(self);

  // Use a header bar when running in GNOME as this is the common style used
  // by applications and is the setup most users will be using (e.g. Ubuntu
  // desktop).
  // If running on X and not using GNOME then just use a traditional title bar
  // in case the window manager does more exotic layout, e.g. tiling.
  // If running on Wayland assume the header bar will work (may need changing
  // if future cases occur).
  gboolean use_header_bar = TRUE;
#ifdef GDK_WINDOWING_X11
  GdkScreen* screen = gtk_window_get_screen(window);
  if (GDK_IS_X11_SCREEN(screen)) {
    const gchar* wm_name = gdk_x11_screen_get_window_manager_name(screen);
    if (g_strcmp0(wm_name, "GNOME Shell") != 0) {
      use_header_bar = FALSE;
    }
  }
#endif
  if (use_header_bar) {
    GtkHeaderBar* header_bar = GTK_HEADER_BAR(gtk_header_bar_new());
    gtk_widget_show(GTK_WIDGET(header_bar));
    gtk_header_bar_set_title(header_bar, "NoNetChat");
    gtk_header_bar_set_show_close_button(header_bar, TRUE);
    gtk_window_set_titlebar(window, GTK_WIDGET(header_bar));
  } else {
    gtk_window_set_title(window, "NoNetChat");
  }

  g_autoptr(GdkPixbuf) icon = gdk_pixbuf_new_from_resource(
      "/fr/pmietlicki/nonetchat/icon.png", nullptr);
  if (icon != nullptr) gtk_window_set_icon(window, icon);
  gtk_window_set_default_size(window, 1280, 720);

  g_autoptr(FlDartProject) project = fl_dart_project_new();
  fl_dart_project_set_dart_entrypoint_arguments(project, self->dart_entrypoint_arguments);

  FlView* view = fl_view_new(project);
  gtk_widget_show(GTK_WIDGET(view));
  gtk_container_add(GTK_CONTAINER(window), GTK_WIDGET(view));
  g_signal_connect_swapped(view, "first-frame", G_CALLBACK(first_frame_cb), self);
  gtk_widget_realize(GTK_WIDGET(view));

  fl_register_plugins(FL_PLUGIN_REGISTRY(view));
  const auto media = nonet::LinuxLocalMediaIndicator::Create(
      fl_engine_get_binary_messenger(fl_view_get_engine(view)),
      nonet::MakeLinuxMediaPresentation(window), nonet::LinuxMonitorCodecProgram());
  nonet::BindLinuxMediaWindow(window, media);
  self->relay_live = TRUE;
  g_autoptr(FlStandardMethodCodec) codec = fl_standard_method_codec_new();
  self->relay_channel = fl_method_channel_new(fl_engine_get_binary_messenger(fl_view_get_engine(view)),
      "com.nonetchat/relay", FL_METHOD_CODEC(codec));
  fl_method_channel_set_method_call_handler(self->relay_channel, relay_call, self, nullptr);
  self->power_request = g_cancellable_new();
  g_dbus_proxy_new_for_bus(G_BUS_TYPE_SYSTEM, G_DBUS_PROXY_FLAGS_DO_NOT_AUTO_START,
      nullptr, "org.freedesktop.UPower", "/org/freedesktop/UPower", "org.freedesktop.UPower",
      self->power_request, power_ready, g_object_ref(self));

  gtk_widget_grab_focus(GTK_WIDGET(view));
}

// Implements GApplication::local_command_line.
static gboolean my_application_local_command_line(GApplication* application, gchar*** arguments, int* exit_status) {
  MyApplication* self = MY_APPLICATION(application);
  self->start_hidden = g_strv_length(*arguments) == 2 &&
      g_strcmp0((*arguments)[1], kRelayLaunchArgument) == 0;
  const auto route = open_session(self);
  if (route == SessionRoute::forwarded) {
    *exit_status = 0;
    return TRUE;
  }
  if (route == SessionRoute::refused ||
      (route == SessionRoute::unavailable && self->start_hidden)) {
    *exit_status = 1;
    return TRUE;
  }
  // Strip out the first argument as it is the binary name.
  self->dart_entrypoint_arguments = g_strdupv(*arguments + 1);

  g_autoptr(GError) error = nullptr;
  if (!g_application_register(application, nullptr, &error)) {
     g_warning("Failed to register: %s", error->message);
     *exit_status = 1;
     return TRUE;
  }

  g_application_activate(application);
  *exit_status = 0;

  return TRUE;
}

// Implements GApplication::startup.
static void my_application_startup(GApplication* application) {
  //MyApplication* self = MY_APPLICATION(object);

  // Perform any actions required at application startup.

  G_APPLICATION_CLASS(my_application_parent_class)->startup(application);
}

// Implements GApplication::shutdown.
static void my_application_shutdown(GApplication* application) {
  auto* self = MY_APPLICATION(application);
  stop_relay(self);
  // Flutter has authorized exit and detached the GtkWindow. Dispose its hidden
  // view so the engine releases the original renderer before process teardown.
  if (self->hidden_exit_claimed && self->window)
    gtk_widget_destroy(GTK_WIDGET(self->window));
  close_session(self);
  //MyApplication* self = MY_APPLICATION(object);

  // Perform any actions required at application shutdown.

  G_APPLICATION_CLASS(my_application_parent_class)->shutdown(application);
}

// Implements GObject::dispose.
static void my_application_dispose(GObject* object) {
  MyApplication* self = MY_APPLICATION(object);
  stop_relay(self);
  close_session(self);
  g_clear_pointer(&self->dart_entrypoint_arguments, g_strfreev);
  G_OBJECT_CLASS(my_application_parent_class)->dispose(object);
}

static void my_application_class_init(MyApplicationClass* klass) {
  G_APPLICATION_CLASS(klass)->activate = my_application_activate;
  G_APPLICATION_CLASS(klass)->local_command_line = my_application_local_command_line;
  G_APPLICATION_CLASS(klass)->startup = my_application_startup;
  G_APPLICATION_CLASS(klass)->shutdown = my_application_shutdown;
  G_OBJECT_CLASS(klass)->dispose = my_application_dispose;
}

static void my_application_init(MyApplication* self) {}

MyApplication* my_application_new() {
  // Set the program name to the application ID, which helps various systems
  // like GTK and desktop environments map this running application to its
  // corresponding .desktop file. This ensures better integration by allowing
  // the application to be recognized beyond its binary name.
  g_set_prgname(APPLICATION_ID);

  return MY_APPLICATION(g_object_new(my_application_get_type(),
                                     "application-id", APPLICATION_ID,
                                     "flags", G_APPLICATION_NON_UNIQUE,
                                     nullptr));
}
