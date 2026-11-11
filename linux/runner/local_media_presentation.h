#ifndef NONET_LINUX_LOCAL_MEDIA_PRESENTATION_H_
#define NONET_LINUX_LOCAL_MEDIA_PRESENTATION_H_

#include "../../native/local_media_async_host.h"
#include <gio/gio.h>
#include <gtk/gtk.h>

namespace nonet {

// No bus connection, notification, permission or media acquisition at startup.
std::shared_ptr<AsyncMediaPresentation> MakeLinuxMediaPresentation(GtkWindow* window);

// Same production GDBus implementation on an explicitly supplied connection.
// Native tests use a private bus/service; they never publish on the user's bus.
std::shared_ptr<AsyncMediaPresentation> MakeLinuxMediaPresentationForBus(
    GDBusConnection* connection, std::function<bool()> foreground,
    AsyncMediaOwner::Clock clock);

}  // namespace nonet
#endif
