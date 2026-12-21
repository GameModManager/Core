#include "ui/theme/icon_manager.h"
#include "engine/theme/theme_manager.h"

#include <QApplication>
#include <QFileInfo>

#include <algorithm>
#include <cctype>
#include <system_error>

namespace engine {

std::string vendor_icon_key(const std::string &source) {
  std::string low;
  low.reserve(source.size());
  for (char c : source) {
    if (c == ' ')
      continue;
    low.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(c))));
  }
  if (low == "nexus" || low == "nexusmods")
    return "nexusmods";
  if (low == "loverslab")
    return "loverslab";
  if (low == "steam" || low == "steamworkshop")
    return "steam";
  if (low == "moddb")
    return "moddb";
  if (low == "modpub")
    return "modpub";
  return "";
}

std::string git_icon_key(const std::string &host) {
  // The source_type is always "git", so only the badge varies: a host with a
  // vendored icon gets it, and anything else - Bitbucket, codeberg, a plain
  // server, an unknown remote - is the generic git badge, never a missing one.
  std::string low;
  low.reserve(host.size());
  for (char c : host) {
    low.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(c))));
  }
  if (low == "github.com" || low == "www.github.com")
    return "github";
  if (low == "gitlab.com" || low == "www.gitlab.com")
    return "gitlab";
  // Gitea is self-hosted, so there is no single canonical host. The badge is
  // chosen by the FIRST label being "gitea" - the usual naming for a hosted
  // instance - plus gitea.com itself.
  if (low == "gitea.com" || low.compare(0, 6, "gitea.") == 0)
    return "gitea";
  return "git";
}

IconManager &IconManager::instance() {
  static IconManager mgr;
  return mgr;
}

void IconManager::discover_packs(const std::filesystem::path &app_dir) {
  // Resources live beside the binary's parent (dev: Core/build -> Core/resources;
  // portable/installed: <app>/../resources) - same layout as theme_search_dirs.
  app_dir_       = app_dir;
  resources_dir_ = app_dir.parent_path() / "resources";
  packs_dir_     = resources_dir_ / "icons" / "packs";
  packs_.clear();

  std::error_code ec;
  if (!std::filesystem::exists(packs_dir_, ec) ||
      !std::filesystem::is_directory(packs_dir_, ec)) {
    return;
  }

  for (const auto &entry : std::filesystem::directory_iterator(packs_dir_, ec)) {
    if (entry.is_directory()) {
      packs_.push_back(entry.path().filename().string());
    }
  }
  std::sort(packs_.begin(), packs_.end());
}

std::vector<std::string> IconManager::pack_names() const {
  return packs_;
}

void IconManager::set_mode(const std::string &mode) {
  mode_ = mode;
}

void IconManager::set_current_theme(const std::string &name) {
  current_theme_ = name;
}

QIcon IconManager::load_from_dir(const std::filesystem::path &dir,
                                 const QString &key) const {
  if (dir.empty())
    return {};

  std::error_code ec;
  std::filesystem::path base = dir / key.toStdString();
  for (const char *ext : {".png", ".svg", ".jpg", ".jpeg", ".gif", ".ico"}) {
    std::filesystem::path candidate = base;
    candidate += ext;
    if (std::filesystem::is_regular_file(candidate, ec)) {
      return QIcon(QString::fromStdString(candidate.string()));
    }
  }
  return {};
}

QIcon IconManager::resolve_icon(const QString &key, QStyle::StandardPixmap sp) const {
  // 1. Override source (theme icons dir, or the selected pack). "system"
  //    mode skips this tier entirely.
  if (mode_ != "system") {
    if (mode_ == "default") {
      if (!current_theme_.empty() && current_theme_ != "default" && !app_dir_.empty()) {
        for (const auto &dir : theme_search_dirs(app_dir_)) {
          QIcon icon = load_from_dir(dir / current_theme_ / "icons", key);
          if (!icon.isNull())
            return icon;
        }
      }
    } else {
      QIcon icon = load_from_dir(packs_dir_ / mode_, key);
      if (!icon.isNull())
        return icon;
    }
  }

  // 2/3. System tier vs bundled app defaults. In "system" mode the desktop
  //      icon theme wins over the app's own bundled defaults; otherwise the
  //      bundled defaults (the app's theme surface) win over the desktop.
  QIcon bundled;
  if (!resources_dir_.empty()) {
    bundled = load_from_dir(resources_dir_ / "icons", key);
    // Branded source icons live in resources/icons/vendor/<key>.* so the
    // root icons dir stays free of dead leftovers.
    if (bundled.isNull())
      bundled = load_from_dir(resources_dir_ / "icons" / "vendor", key);
  }
  QString theme_key = key;
#ifdef Q_OS_MACOS
  // Keep semantic app keys stable across the UI while allowing macOS to use
  // the exact SF Symbols requested for controls where the platform artwork
  // differs. Qt 6.7+ passes unknown theme names through to the native symbol
  // library on macOS.
  struct MacSymbol {
    const char *key;
    const char *symbol;
    const char *fallback;
  };
  const MacSymbol mac_symbols[] = {
      {"update-available", "arrowshape.down.circle", nullptr},
      {"document-open-folder", "folder.fill", nullptr},
      // These symbols are absent from the SF Symbols set on older macOS.
      {"gmm-profile-import-export", "arrow.up.folder.fill", "square.and.arrow.up"},
      {"gmm-profile-create", "folder.fill.badge.plus", nullptr},
      {"gmm-run", "play.diamond.fill", "play.fill"},
  };
  const auto native_symbol = std::find_if(
      std::begin(mac_symbols), std::end(mac_symbols), [&key](const auto &entry) {
        return key == QLatin1String(entry.key);
      });
  if (native_symbol != std::end(mac_symbols))
    theme_key = QLatin1String(native_symbol->symbol);
#endif
  QIcon theme_icon = QIcon::fromTheme(theme_key);
#ifdef Q_OS_MACOS
  if (theme_icon.isNull() && native_symbol != std::end(mac_symbols) &&
      native_symbol->fallback) {
    theme_icon = QIcon::fromTheme(QLatin1String(native_symbol->fallback));
  }
#endif
  if (mode_ == "system") {
    if (!theme_icon.isNull())
      return theme_icon;
    if (!bundled.isNull())
      return bundled;
  } else {
    if (!bundled.isNull())
      return bundled;
    if (!theme_icon.isNull())
      return theme_icon;
  }

  // 4. Base pack (always-on safety net): the first discovered pack, so the
  //    name comes from the packs/ dir listing - never hardcoded.
  if (!packs_.empty()) {
    QIcon icon = load_from_dir(packs_dir_ / packs_.front(), key);
    if (!icon.isNull())
      return icon;
  }

  // 5. Caller-provided standard-icon fallback.
  if (sp != QStyle::SP_CustomBase) {
    QIcon icon = QApplication::style()->standardIcon(sp);
    if (!icon.isNull())
      return icon;
  }

  return {};
}

}  // namespace engine
