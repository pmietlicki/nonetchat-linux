#include "my_application.h"

#include <flutter_linux/flutter_linux.h>
#ifdef GDK_WINDOWING_X11
#include <gdk/gdkx.h>
#endif

#include "flutter/generated_plugin_registrant.h"
#include "local_media_indicator.h"
#include "local_media_presentation.h"

struct _MyApplication {
  GtkApplication parent_instance;
  char** dart_entrypoint_arguments;
  FlMethodChannel* relay_channel;
  GDBusProxy* power;
  GCancellable* power_request;
  guint relay_inhibit;
  gboolean relay_live;
};

G_DEFINE_TYPE(MyApplication, my_application, GTK_TYPE_APPLICATION)

// Match Flutter's Linux runner template: create/realize the view and its window
// state monitor before showing the toplevel. Showing it first can lose the
// initial visible/focused transition and leave Dart's lifecycle state unknown.
static void first_frame_cb(MyApplication*, FlView* view) {
  gtk_widget_show(gtk_widget_get_toplevel(GTK_WIDGET(view)));
}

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
  g_autoptr(FlValue) value = nullptr;
  if (strcmp(name, "state") == 0) {
    value = fl_value_new_map();
    fl_value_set_string_take(value, "powered", known ? fl_value_new_bool(powered) : fl_value_new_null());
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
  GtkWindow* window =
      GTK_WINDOW(gtk_application_window_new(GTK_APPLICATION(application)));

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
      nonet::MakeLinuxMediaPresentation(window));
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
  stop_relay(MY_APPLICATION(application));
  //MyApplication* self = MY_APPLICATION(object);

  // Perform any actions required at application shutdown.

  G_APPLICATION_CLASS(my_application_parent_class)->shutdown(application);
}

// Implements GObject::dispose.
static void my_application_dispose(GObject* object) {
  MyApplication* self = MY_APPLICATION(object);
  stop_relay(self);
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
