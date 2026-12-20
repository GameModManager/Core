#include "engine/update/appimage_updater.h"

#ifdef __linux__

#include <cstdlib>
#include <unistd.h>
#include <sys/stat.h>

#include "engine/update/self_updater_p.h"

namespace engine::update {

std::unique_ptr<SelfUpdater> create_appimage_updater() {
  return std::make_unique<AppImageUpdater>();
}

UpdateInfo AppImageUpdater::check_for_update() {
  return fetch_update_info(".AppImage");
}

InstallResult AppImageUpdater::install_update(
    const UpdateInfo &info, std::function<void(float)> /*progress_cb*/) {
  InstallResult result;
  if (!info.available || info.download_url.empty()) {
    result.error_message = "No update available or download URL missing.";
    return result;
  }

  // Re-enable only with fresh private staging and authenticated artifacts.
  result.error_message =
      "Automatic installation is unsupported because the update's authenticity "
      "cannot be verified.";
  return result;
}

void AppImageUpdater::restart() {
  const char *appimage_path = std::getenv("APPIMAGE");
  if (appimage_path && appimage_path[0] != '\0') {
    std::string executable = appimage_path;
    ::unsetenv("APPDIR");
    ::unsetenv("APPIMAGE");
    ::unsetenv("ARGV0");
    ::unsetenv("OWD");
    ::unsetenv("LD_LIBRARY_PATH");
    ::unsetenv("QT_PLUGIN_PATH");
    pid_t pid = ::fork();
    if (pid == 0) {
      char *argv[] = {executable.data(), nullptr};
      ::execv(executable.c_str(), argv);
      _exit(127);
    }
  }
  std::exit(0);
}

}  // namespace engine::update

#endif  // __linux__
