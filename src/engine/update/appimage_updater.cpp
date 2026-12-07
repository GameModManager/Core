#include "engine/update/appimage_updater.h"

#ifdef __linux__

#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <array>
#include <unistd.h>
#include <sys/stat.h>

#include "engine/log/logger.h"
#include "engine/source/download/curl_download.h"
#include "engine/network/network_manager.h"
#include "engine/update/self_updater_p.h"

namespace engine::update {

std::unique_ptr<SelfUpdater> create_appimage_updater() {
  return std::make_unique<AppImageUpdater>();
}

UpdateInfo AppImageUpdater::check_for_update() {
  return fetch_update_info(".AppImage");
}

InstallResult
AppImageUpdater::install_update(const UpdateInfo &info,
                                std::function<void(float progress)> progress_cb) {
  InstallResult result;

  if (!info.available || info.download_url.empty()) {
    result.error_message = "No update available or download URL missing.";
    return result;
  }

  // The running AppImage path is in the APPIMAGE env var.
  const char *appimage_path = std::getenv("APPIMAGE");
  if (!appimage_path || appimage_path[0] == '\0') {
    result.error_message = "APPIMAGE environment variable not set.";
    return result;
  }
  const auto current_path = std::filesystem::path(appimage_path);

  // Stage beside the running AppImage so the final rename is same-filesystem.
  // Never copy over or truncate the live executable.
  std::error_code ec;
  const auto target_dir = current_path.parent_path();
  const auto staging_dir =
      target_dir / (".gmm-update-" + std::to_string(static_cast<long>(getpid())));
  std::filesystem::create_directories(staging_dir, ec);
  if (ec) {
    result.error_message = "Failed to create update staging directory: " + ec.message();
    return result;
  }
  if (::chmod(staging_dir.c_str(), 0700) != 0) {
    result.error_message = "Failed to secure update staging directory";
    std::filesystem::remove_all(staging_dir, ec);
    return result;
  }
  const auto tmp_path = staging_dir / "update.AppImage";

  if (progress_cb)
    progress_cb(0.0f);

  namespace dl   = engine::download;
  long http_code = 0;
  dl::Options opts;
  opts.user_agent = "GameModManager/SelfUpdater";

  dl::Progress dl_progress;
  dl_progress.callback = [&progress_cb](int64_t current, int64_t total,
                                        double /*speed*/) {
    if (total > 0 && progress_cb) {
      progress_cb(static_cast<float>(current) / static_cast<float>(total));
    }
  };
  dl_progress.start = std::chrono::steady_clock::now();

  bool ok = dl::curl_download(info.download_url, tmp_path, http_code, opts,
                              &dl_progress, 0, nullptr, NET_CALLER);
  if (!ok || http_code >= 400) {
    std::filesystem::remove_all(staging_dir, ec);
    result.error_message = "Download failed (HTTP " + std::to_string(http_code) + ")";
    return result;
  }

  std::ifstream image(tmp_path, std::ios::binary);
  std::array<unsigned char, 4> magic{};
  image.read(reinterpret_cast<char *>(magic.data()), magic.size());
  if (!image || magic != std::array<unsigned char, 4>{0x7f, 'E', 'L', 'F'}) {
    std::filesystem::remove_all(staging_dir, ec);
    result.error_message = "Downloaded update is not an ELF/AppImage";
    return result;
  }

  if (progress_cb)
    progress_cb(1.0f);

  // Make the new AppImage executable.
  std::filesystem::permissions(
      tmp_path, std::filesystem::perms::owner_exec | std::filesystem::perms::owner_read,
      std::filesystem::perm_options::add);

  // Move the new file into place (atomic on the same filesystem).
  std::filesystem::rename(tmp_path, current_path, ec);
  if (ec) {
    std::filesystem::remove_all(staging_dir, ec);
    result.error_message = "Failed to replace AppImage: " + ec.message();
    return result;
  }
  std::filesystem::remove_all(staging_dir, ec);

  result.success          = true;
  result.requires_restart = true;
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
