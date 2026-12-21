#include "engine/update/macos_self_updater.h"

#ifdef __APPLE__

#include <QCoreApplication>
#include <QProcess>
#include <QString>
#include <QStringList>

#include <filesystem>
#include <system_error>

#include "engine/log/logger.h"
#include "engine/update/update_download.h"
#include "engine/update/self_updater_p.h"

namespace engine::update {

namespace fs = std::filesystem;

namespace {

  // Argument-list process run: nothing is ever passed through a shell.
  bool run_tool(const QString &program, const QStringList &args, int timeout_ms,
                QString *err = nullptr) {
    QProcess p;
    p.start(program, args);
    if (!p.waitForFinished(timeout_ms)) {
      p.kill();
      p.waitForFinished(2000);
      if (err)
        *err = QStringLiteral("timed out");
      return false;
    }
    if (p.exitStatus() != QProcess::NormalExit || p.exitCode() != 0) {
      if (err)
        *err = QString::fromUtf8(p.readAllStandardError()).trimmed();
      return false;
    }
    return true;
  }

  // Detaches the image on scope exit, whatever path leaves the install.
  struct MountGuard {
    QString mount_point;
    ~MountGuard() {
      if (!mount_point.isEmpty() &&
          !run_tool(QStringLiteral("hdiutil"), {"detach", mount_point}, 30000))
        run_tool(QStringLiteral("hdiutil"), {"detach", "-force", mount_point}, 30000);
    }
  };

}  // namespace

std::unique_ptr<SelfUpdater> create_macos_updater() {
  return std::make_unique<MacOSSelfUpdater>();
}

UpdateInfo MacOSSelfUpdater::check_for_update() {
  return fetch_update_info(".dmg");
}

InstallResult
MacOSSelfUpdater::install_update(const UpdateInfo &info,
                                 std::function<void(float progress)> progress_cb) {
  InstallResult result;
  if (!info.error_message.empty()) {
    result.error_message = info.error_message;
    return result;
  }

  // Downloaded into a private directory and signature-checked before anything
  // below touches it.
  auto dl = download_verified_update(info, "GameModManager.dmg", progress_cb);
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

  // Mount read-only inside the private directory, not at a fixed /Volumes name.
  const fs::path mount_dir = dl.staging_dir / "mnt";
  std::error_code ec;
  fs::create_directory(mount_dir, ec);
  if (ec) {
    result.error_message = "Could not prepare the update: " + ec.message();
    return result;
  }
  QString tool_err;
  if (!run_tool(QStringLiteral("hdiutil"),
                {"attach", "-nobrowse", "-readonly", "-noautoopen", "-mountpoint",
                 QString::fromStdString(mount_dir.string()),
                 QString::fromStdString(dl.file.string())},
                120000, &tool_err)) {
    result.error_message = "Failed to mount the update image: " + tool_err.toStdString();
    return result;
  }
  MountGuard mounted{QString::fromStdString(mount_dir.string())};

  fs::path app_src;
  for (const auto &entry : fs::directory_iterator(mount_dir, ec)) {
    if (entry.path().extension() == ".app") {
      app_src = entry.path();
      break;
    }
  }
  if (app_src.empty()) {
    result.error_message = "No application found in the update image.";
    return result;
  }

  // Copy beside the target first, then swap by rename: the installed app is
  // only moved aside once a complete new copy exists, and put back if the
  // swap fails.
  const fs::path app_dst = fs::path("/Applications") / app_src.filename();
  fs::path app_new       = app_dst;
  app_new += ".update";
  fs::remove_all(app_new, ec);
  if (!run_tool(QStringLiteral("ditto"),
                {QString::fromStdString(app_src.string()),
                 QString::fromStdString(app_new.string())},
                300000, &tool_err)) {
    fs::remove_all(app_new, ec);
    result.error_message = "Failed to copy the new version: " + tool_err.toStdString();
    return result;
  }

  const fs::path app_old = dl.staging_dir / "previous.app";
  const bool had_old     = fs::exists(app_dst);
  if (had_old) {
    fs::rename(app_dst, app_old, ec);
    if (ec) {
      fs::remove_all(app_new, ec);
      result.error_message = "Could not replace the installed application: " + ec.message();
      return result;
    }
  }
  fs::rename(app_new, app_dst, ec);
  if (ec) {
    const std::string why = ec.message();
    if (had_old)
      fs::rename(app_old, app_dst, ec);
    fs::remove_all(app_new, ec);
    result.error_message = "Could not install the new version: " + why;
    return result;
  }

  installed_app_          = app_dst;
  result.success          = true;
  result.requires_restart = true;
  return result;
}

void MacOSSelfUpdater::restart() {
  if (installed_app_.empty()) {
    Logger::instance().warn("SelfUpdater: restart requested before an install.");
    return;
  }
  QProcess::startDetached(QStringLiteral("open"),
                          {"-n", QString::fromStdString(installed_app_.string())});
  QCoreApplication::quit();
}

}  // namespace engine::update

#endif  // __APPLE__
