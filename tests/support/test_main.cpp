// Shared Catch2 runner for every Core test target (Workspace-2zm).
//
// Settings and PluginSettingsRegistry use QSettings::defaultFormat().
// Force IniFormat because NativeFormat paths cannot be redirected on macOS
// or Windows. Redirect both INI scopes to keep fallback reads isolated too.
// A later XDG_CONFIG_HOME override can redirect direct file consumers, but
// QSettings keeps the paths configured here.
//
// CTest runs one case per process. Cases run together by hand share a sandbox.

#include <QDir>
#include <QSettings>
#include <QTemporaryDir>

#include <catch2/catch_session.hpp>

#include <cstdio>
#include <cstdlib>

namespace {

bool sandbox_settings() {
  // Construct before any settings singletons so they sync before cleanup.
  static QTemporaryDir sandbox(QDir::tempPath() + "/gmm_qsettings_XXXXXX");
  if (!sandbox.isValid())
    return false;

  // Set the environment before Qt caches paths on its first QSettings call.
  const QString dir = sandbox.path();
  if (!qputenv("XDG_CONFIG_HOME", dir.toLocal8Bit()))
    return false;

  QSettings::setPath(QSettings::NativeFormat, QSettings::UserScope, dir);
  QSettings::setPath(QSettings::IniFormat, QSettings::UserScope, dir);
  QSettings::setPath(QSettings::IniFormat, QSettings::SystemScope, dir);
  QSettings::setDefaultFormat(QSettings::IniFormat);

  // Check the production store before any test can write through the facade.
  const QSettings settings(QSettings::defaultFormat(), QSettings::UserScope,
                           "GameModManager", "GameModManager");
  return settings.format() == QSettings::IniFormat &&
         settings.fileName().startsWith(dir + '/');
}

}  // namespace

int main(int argc, char *argv[]) {
  if (!sandbox_settings()) {
    std::fputs("Failed to isolate QSettings. Refusing to run tests.\n", stderr);
    return EXIT_FAILURE;
  }
  return Catch::Session().run(argc, argv);
}
