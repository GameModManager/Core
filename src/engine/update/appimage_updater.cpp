#include "engine/update/appimage_updater.h"

#ifdef __linux__

#include <QCoreApplication>
#include <QProcess>
#include <QString>

#include <cstdlib>
#include <filesystem>
#include <system_error>

#include "engine/log/logger.h"
#include "engine/update/self_updater_p.h"
#include "engine/update/update_download.h"

namespace engine::update {

namespace fs = std::filesystem;

std::unique_ptr<SelfUpdater> create_appimage_updater() {
  return std::make_unique<AppImageUpdater>();
}

UpdateInfo AppImageUpdater::check_for_update() {
  return fetch_update_info(".AppImage");
}

InstallResult
AppImageUpdater::install_update(const UpdateInfo &info,
                                std::function<void(float)> progress_cb) {
  InstallResult result;
  if (!info.error_message.empty()) {
    result.error_message = info.error_message;
    return result;
  }

  // $APPIMAGE is set by the runtime and is the file we replace.
  const char *env = std::getenv("APPIMAGE");
  if (!env || !*env) {
    result.error_message = "Not running from an AppImage.";
    return result;
  }
  const fs::path target = env;

  auto dl = download_verified_update(info, "update.AppImage", progress_cb);
  if (!dl.ok) {
    result.error_message = dl.error_message;
    return result;
  }
  struct Cleanup {
    fs::path dir;
    ~Cleanup() {
      std::error_code ec;
      fs::remove_all(dir, ec);
    }
  } cleanup{dl.staging_dir};

  // The staging directory may be on another filesystem, and rename() only
  // swaps atomically within one. Copy the verified file beside the target and
  // rename from there; the running image keeps its old inode until it exits.
  fs::path staged = target;
  staged += ".update";
  std::error_code ec;
  fs::remove(staged, ec);
  fs::copy_file(dl.file, staged, fs::copy_options::overwrite_existing, ec);
  if (ec) {
    result.error_message = "Could not write next to the installed AppImage: " + ec.message();
    return result;
  }
  fs::permissions(staged,
                  fs::perms::owner_all | fs::perms::group_read | fs::perms::group_exec |
                      fs::perms::others_read | fs::perms::others_exec,
                  fs::perm_options::replace, ec);
  if (ec) {
    fs::remove(staged, ec);
    result.error_message = "Could not make the update executable.";
    return result;
  }
  fs::rename(staged, target, ec);
  if (ec) {
    const std::string why = ec.message();
    fs::remove(staged, ec);
    result.error_message = "Could not replace the installed AppImage: " + why;
    return result;
  }

  installed_image_        = target;
  result.success          = true;
  result.requires_restart = true;
  return result;
}

void AppImageUpdater::restart() {
  if (installed_image_.empty()) {
    Logger::instance().warn("SelfUpdater: restart requested before an install.");
    return;
  }
  QProcess::startDetached(QString::fromStdString(installed_image_.string()), {});
  QCoreApplication::quit();
}

}  // namespace engine::update

#endif  // __linux__
