#pragma once

#include <QIcon>
#include <QStyle>
#include <QString>

#include <filesystem>
#include <string>
#include <vector>

namespace engine {

class Platform;

// Map a source identity - a provider source_type ("nexus", "steam",
// "loverslab") or a Downloads-tab display string ("Nexus Mods", "Steam
// Workshop") - to the vendor icon key, which resolves from
// resources/icons/vendor/<key>.ico through resolve_icon(). Empty string means
// no branded icon exists for this source (e.g. "Manual").
std::string vendor_icon_key(const std::string &source);

// Icon key for a git-managed mod, chosen from the remote's host alone. The
// source type is always "git" and never the platform: a GitHub remote gets
// the branded "github" badge, every other host (GitLab, Bitbucket, a
// self-hosted server) falls back to the generic "git" badge. The generic
// badge resolves only when resources/icons/vendor/git.* exists; until then
// this returns a key that resolves to a null QIcon, which callers must
// render as no icon at all.
std::string git_icon_key(const std::string &host);

// Central icon resolution. Every logical icon key ("list-add",
// "conflict-overwrite", "gmm-logo", ...) resolves through one chain, so a
// theme or icon pack can override any icon and every caller sees the same
// result. The chain is:
//
//   1. override source (skipped when mode == "system"):
//        "default" -> the active theme's icons dir (themes/<theme>/icons)
//        "<pack>"  -> resources/icons/packs/<pack>/
//   2. bundled app asset      resources/icons/<key>.png|.svg|... (then
//                             resources/icons/vendor/<key>.* for branded
//                             source icons)
//   3. desktop icon theme     QIcon::fromTheme(key)
//   4. base pack (first       resources/icons/packs/<pack>/<key>.png|.svg
//      pack discovered in     (the pack name comes from discovery)
//      packs/, sorted)
//   5. caller standardIcon fallback (QStyle::SP_CustomBase = none)
//
// Mode comes from Settings::icon_pack() ("default" | "system" | pack name);
// main.cpp syncs it once at startup and again when the settings dialog or a
// theme change updates it.
class IconManager {
public:
  static IconManager &instance();

  // Scan <appDir>/../resources/icons/packs/ for bundled packs. Idempotent.
  void discover_packs(const std::filesystem::path &app_dir);

  // Bundled pack names, sorted. The first entry is the base pack used as
  // the tier-4 fallback.
  std::vector<std::string> pack_names() const;

  // Resolution mode: "default", "system", or a pack name from pack_names().
  void set_mode(const std::string &mode);
  std::string mode() const { return mode_; }

  // Active QSS theme name (""/"default" = no theme-icons override).
  void set_current_theme(const std::string &name);

  // Resolve a logical icon key through the chain above. `sp` is the
  // per-callsite last-resort fallback (pass QStyle::SP_CustomBase to skip).
  QIcon resolve_icon(const QString &key,
                     QStyle::StandardPixmap sp = QStyle::SP_CustomBase) const;

  // The platform adaptor that supplies native icon names. Not owned; must
  // outlive the manager's use. Unset = no native artwork.
  void set_platform(const Platform *platform) { platform_ = platform; }

private:
  IconManager() = default;

  // Look for <dir>/<key>.png|.svg|... and load it, or a null icon.
  QIcon load_from_dir(const std::filesystem::path &dir, const QString &key) const;

  std::filesystem::path app_dir_;
  std::filesystem::path resources_dir_;
  std::filesystem::path packs_dir_;
  std::string mode_ = "default";
  std::string current_theme_;
  std::vector<std::string> packs_;
  const Platform *platform_ = nullptr;
};

}  // namespace engine
