#include "engine/update/self_updater.h"
#include "engine/update/self_updater_p.h"
#include "engine/update/install_method.h"
#include "engine/update/update_signature.h"

#include <QRegularExpression>
#include <QSysInfo>

#include <string>

#include "engine/github.h"
#include "engine/log/logger.h"

namespace engine::update {

namespace {

  // Release feed. 0 GitHub releases exist on this repo, so every query below
  // is currently a 404 - the feed is a prerequisite, not a tuning knob.
  constexpr const char *kFeedOwner = "GameModManager";
  constexpr const char *kFeedRepo  = "GMM";

  bool matches_build_architecture(const std::string &name) {
    // Match whole labels only. Multiple labels are ambiguous even if one
    // names our architecture. Keep x86_64 together across its underscore.
    static const QRegularExpression label(QStringLiteral(
        "(?:^|[._+-])(x86_64|amd64|x64|arm64|aarch64|x86|i[3-6]86|"
        "arm[a-z0-9]*|riscv[0-9]+|ppc[0-9a-z]*|s390x|universal2?)"
        "(?=$|[._+-])"));
    const auto stem = QString::fromStdString(name).toLower();
    auto matches = label.globalMatch(stem);
    if (!matches.hasNext())
      return false;
    const auto arch = matches.next().captured(1);
    if (matches.hasNext())
      return false;

    const auto build = QSysInfo::buildCpuArchitecture();
    if (build == QStringLiteral("x86_64"))
      return arch == QStringLiteral("x86_64") || arch == QStringLiteral("amd64") ||
             arch == QStringLiteral("x64");
    if (build == QStringLiteral("arm64"))
      return arch == QStringLiteral("arm64") || arch == QStringLiteral("aarch64");
    return false;
  }

}  // namespace

// ---------------------------------------------------------------------------
// Shared GitHub helpers for subclass use
// ---------------------------------------------------------------------------

std::string find_asset_url(const engine::GitHub::Release &release,
                           const std::string &suffix) {
  if (suffix.empty())
    return {};
  const GitHub::Asset *candidate = nullptr;
  for (const auto &asset : release.assets) {
    if (!asset.name.ends_with(suffix))
      continue;
    const auto stem = asset.name.substr(0, asset.name.size() - suffix.size());
    if (!matches_build_architecture(stem))
      continue;
    if (candidate)
      return {};
    candidate = &asset;
  }
  return candidate ? candidate->download_url : std::string{};
}

std::string find_signature_url(const engine::GitHub::Release &release,
                               const std::string &asset_url) {
  std::string name;
  for (const auto &asset : release.assets)
    if (asset.download_url == asset_url)
      name = asset.name;
  if (name.empty())
    return {};
  for (const auto &asset : release.assets)
    if (asset.name == name + ".sig")
      return asset.download_url;
  return {};
}

UpdateInfo fetch_update_info(const std::string &asset_suffix,
                             bool include_prereleases) {
  UpdateInfo info;

  auto release =
      engine::GitHub::latest_release(kFeedOwner, kFeedRepo, include_prereleases);
  if (!release) {
    info.error_message = "Could not retrieve a release from GitHub.";
    return info;
  }

  const std::string tag = release->tag_name;
  if (tag.empty()) {
    info.error_message = "The GitHub release has no version tag.";
    return info;
  }

  // GitHub::compare_versions understands a prerelease suffix (v0.6.0-rc1
  // sorts below v0.6.0); the previous full-string regex_match could not
  // parse one at all, so a prerelease tag was treated as unparseable and
  // silently reported as "no update".
  if (engine::GitHub::compare_versions(tag, std::string(VERSION)) <= 0)
    return info;

  info.version      = tag;
  static const QRegularExpression safe_tag(QStringLiteral("^[A-Za-z0-9._+-]+$"));
  if (safe_tag.match(QString::fromStdString(tag)).hasMatch())
    info.release_url = std::string("https://github.com/") + kFeedOwner + "/" +
                       kFeedRepo + "/releases/tag/" + tag;
  info.changelog    = release->body;
  info.download_url = find_asset_url(*release, asset_suffix);
  info.signature_url = find_signature_url(*release, info.download_url);
  info.available    = !info.download_url.empty();
  if (!info.available)
    info.error_message =
        "The release has no unique download for this platform and architecture.";

  return info;
}

// ---------------------------------------------------------------------------
// Factory
// ---------------------------------------------------------------------------

bool SelfUpdater::can_install(const UpdateInfo &info) const {
  return info.available && !info.signature_url.empty() && update_signing_enabled();
}

std::unique_ptr<SelfUpdater> SelfUpdater::create() {
  // Detection is read-only and returns a method, not a guess: a layout we do
  // not recognise yields nullptr rather than an updater that would write to
  // the wrong place.
  const InstallMethod method = detect_install_method(probe_install_facts());
  Logger::instance().info(std::string("SelfUpdater: install method = ") +
                          install_method_name(method));

  switch (method) {
#if defined(_WIN32)
  case InstallMethod::WindowsInstaller:
  case InstallMethod::WindowsPortable: {
    extern std::unique_ptr<SelfUpdater> create_windows_updater();
    return create_windows_updater();
  }
#elif defined(__APPLE__)
  case InstallMethod::MacOsDmg:
  case InstallMethod::MacOsMountedImage: {
    extern std::unique_ptr<SelfUpdater> create_macos_updater();
    return create_macos_updater();
  }
#elif defined(__linux__)
  case InstallMethod::AppImage: {
    extern std::unique_ptr<SelfUpdater> create_appimage_updater();
    return create_appimage_updater();
  }
#endif
  // Qt Installer Framework, Flatpak and every unrecognised layout have no
  // updater in this build. They are detected and reported, not written to.
  default:
    return nullptr;
  }
}

}  // namespace engine::update
