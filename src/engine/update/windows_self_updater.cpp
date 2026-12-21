#include "engine/update/windows_self_updater.h"

#ifdef _WIN32

#include "engine/log/logger.h"
#include "engine/update/self_updater_p.h"

namespace engine::update {

std::unique_ptr<SelfUpdater> create_windows_updater() {
  return std::make_unique<WindowsSelfUpdater>();
}

UpdateInfo WindowsSelfUpdater::check_for_update() {
  return fetch_update_info(".exe");
}

InstallResult WindowsSelfUpdater::install_update(
    const UpdateInfo &info, std::function<void(float)> /*progress_cb*/) {
  InstallResult result;
  if (!info.error_message.empty()) {
    result.error_message = info.error_message;
    return result;
  }
  if (!info.available || info.download_url.empty()) {
    result.error_message = "No update available or download URL missing.";
    return result;
  }

  // Verification and private staging now exist (download_verified_update); what
  // is missing is a Windows installer with a defined silent-install command.
  // Enable this once the packaging repo ships one.
  result.error_message =
      "Automatic installation is not available on Windows yet. Download the "
      "update from the release page.";
  return result;
}

void WindowsSelfUpdater::restart() {
  Logger::instance().warn("SelfUpdater: restart is unsupported because automatic "
                          "installation is disabled.");
}

}  // namespace engine::update

#endif  // _WIN32
