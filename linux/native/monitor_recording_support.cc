#include "monitor_recording_support.h"

#include <gio/gio.h>
#include <sys/stat.h>
#include <unistd.h>

#include <cstdlib>
#include <cstring>
#include <memory>

namespace nonet {
std::string MonitorRecordingSupportDirectory() noexcept {
  try {
    auto* application = g_application_get_default();
    if (!application) return {};
    const auto* id = g_application_get_application_id(application);
    if (!id || (std::strcmp(id, "com.nonetchat.app") &&
                std::strcmp(id, "fr.pmietlicki.nonetchat.fieldtest"))) return {};
    const auto* data = g_get_user_data_dir();
    if (!data || !g_path_is_absolute(data)) return {};
    std::unique_ptr<gchar, decltype(&g_free)> path(g_build_filename(data, id, nullptr), g_free);
    if (!path) return {};
    struct stat before{}, after{};
    if (::lstat(path.get(), &before) || !S_ISDIR(before.st_mode) || before.st_uid != ::geteuid()) return {};
    std::unique_ptr<char, decltype(&std::free)> resolved(::realpath(path.get(), nullptr), std::free);
    if (!resolved || ::lstat(resolved.get(), &after) || !S_ISDIR(after.st_mode) ||
        after.st_uid != ::geteuid() || before.st_dev != after.st_dev || before.st_ino != after.st_ino) return {};
    return resolved.get();
  } catch (...) { return {}; }
}
}  // namespace nonet
