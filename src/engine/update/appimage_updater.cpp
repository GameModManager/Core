#include "engine/update/appimage_updater.h"

#ifdef __linux__

#include "engine/log/logger.h"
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
  if (!info.error_message.empty()) {
    result.error_message = info.error_message;
    return result;
  }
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
  Logger::instance().warn("SelfUpdater: restart is unsupported because automatic "
                          "installation is disabled.");
}

}  // namespace engine::update

#endif  // __linux__
