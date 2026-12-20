#include "engine/update/windows_self_updater.h"

#ifdef _WIN32

#include <Windows.h>
#include <shellapi.h>

#include <cstdlib>
#include <filesystem>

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

void WindowsSelfUpdater::restart() {
  // The installer is expected to have placed the new binary. Exit and let
  // the user re-launch, or attempt to re-execute the current binary path.
  const auto exe = std::filesystem::current_path() / "gamemodmanager.exe";
  if (std::filesystem::exists(exe)) {
    ShellExecuteA(nullptr, "open", exe.string().c_str(), nullptr, nullptr, SW_SHOW);
  }
  std::exit(0);
}

}  // namespace engine::update

#endif  // _WIN32
