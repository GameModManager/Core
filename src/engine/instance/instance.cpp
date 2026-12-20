#include "engine/instance/instance.h"

#include "engine/instance/toml_utils.h"
#include "platform/platform.h"

#include <cctype>
#include <cstdlib>
#include <limits>

namespace engine {

static std::filesystem::path expand_path(const std::filesystem::path &path,
                                         const std::filesystem::path &base,
                                         bool strict) {
  if (path.empty())
    return {};

  const std::string s = path.string();
  if (strict && s.find('\0') != std::string::npos)
    return {};
  std::string out;
  out.reserve(s.size());
  size_t i = 0;
  if (s.front() == '~' &&
      (s.size() == 1 || s[1] == '/' || s[1] == std::filesystem::path::preferred_separator)) {
    const auto home = home_dir_or_empty();
    if (!home.is_absolute() && strict)
      return {};
    out = home.is_absolute() ? home.string() : "~";
    ++i;
  }

  // Scan only the original spelling, even if a replacement contains tokens.
  bool starts_with_base = false;
  while (i < s.size()) {
    const bool percent = s[i] == '%';
    if (!percent && s[i] != '$') {
      out += s[i++];
      continue;
    }

    const bool braced = !percent && i + 1 < s.size() && s[i + 1] == '{';
    const size_t start = i + (braced ? 2 : 1);
    size_t end = start;
    if (end < s.size() &&
        (std::isalpha(static_cast<unsigned char>(s[end])) || s[end] == '_')) {
      do {
        ++end;
      } while (end < s.size() &&
               (std::isalnum(static_cast<unsigned char>(s[end])) || s[end] == '_'));
    }
    // A standalone dollar or a percentage such as "100% complete" is literal.
    if (end == start || (percent && (end == s.size() || s[end] != '%')) ||
        (braced && (end == s.size() || s[end] != '}'))) {
      out += s[i++];
      continue;
    }

    const auto name    = s.substr(start, end - start);
    const size_t stop  = end + (percent || braced ? 1 : 0);
    const bool is_base = name == (percent ? "BASE_DIR" : "BASE_DIRECTORY");
    const char *value  = is_base ? nullptr : std::getenv(name.c_str());
    if (is_base && !base.empty()) {
      starts_with_base = starts_with_base || i == 0;
      out += base.string();
    } else if (value && *value) {
      out += value;
    } else if (strict) {
      return {};
    } else {
      out.append(s, i, stop - i);
    }
    i = stop;
  }

  std::filesystem::path resolved(out);
  if (resolved.is_relative() && !starts_with_base)
    resolved = base / resolved;

  // Only fold dir/.. when dir is known to be a real directory. A symlink
  // changes which parent the filesystem visits, and may not exist yet.
  auto normalized = resolved.root_path();
  for (const auto &part : resolved.relative_path()) {
    if (part.empty() || part == ".")
      continue;
    if (part == ".." && normalized.has_filename() && normalized.filename() != "..") {
      std::error_code ec;
      if (std::filesystem::is_directory(std::filesystem::symlink_status(normalized, ec))) {
        normalized = normalized.parent_path();
        continue;
      }
    }
    normalized /= part;
  }
  return normalized.empty() ? std::filesystem::path(".") : normalized;
}

std::filesystem::path expand_instance_path(const std::filesystem::path &path,
                                           const std::filesystem::path &base) {
  return expand_path(path, base, false);
}

Instance Instance::portable(const std::filesystem::path &root) {
  Instance inst;
  inst.info_.root     = root;
  inst.info_.portable = true;
  return inst;
}

Instance Instance::installed(const std::string &name,
                             const std::filesystem::path &instances_root) {
  Instance inst;
  inst.info_.root        = instances_root / name;
  inst.info_.portable_default = false;
  inst.info_.portable    = false;
  return inst;
}

Instance Instance::from_root(const std::filesystem::path &root) {
  Instance inst;
  inst.info_.root = root;
  return inst;
}

std::filesystem::path
Instance::output_sessions_dir(const std::filesystem::path &game_dir) const {
  namespace fs = std::filesystem;
  if (!info_.root.is_absolute() || game_dir.empty())
    return {};
  std::error_code ec;
  const auto root = fs::canonical(info_.root, ec);
  if (ec || root == root.root_path() || !fs::is_directory(root, ec))
    return {};
  const auto game = fs::canonical(game_dir, ec);
  if (ec)
    return {};
  const auto sessions = root / "exec-output";
  for (auto parent = sessions; ; parent = parent.parent_path()) {
    if (parent == game)
      return {};
    if (parent == parent.root_path())
      break;
  }
  const auto status = fs::symlink_status(sessions, ec);
  if (status.type() != fs::file_type::not_found && !fs::is_directory(status))
    return {};
  return sessions;
}

std::filesystem::path Instance::path_for(InstanceKind kind) const {
  return resolve_path(kind, false);
}

std::optional<Instance::Paths> Instance::resolved_paths() const {
  if (info_.root.empty() || info_.root.native().find(std::filesystem::path::value_type{}) !=
                                std::filesystem::path::string_type::npos)
    return std::nullopt;
  Paths paths{resolve_path(InstanceKind::Mods, true),
              resolve_path(InstanceKind::Downloads, true),
              resolve_path(InstanceKind::Cache, true),
              resolve_path(InstanceKind::Profiles, true),
              resolve_path(InstanceKind::Overwrite, true)};
  if (paths.mods.empty() || paths.downloads.empty() || paths.cache.empty() ||
      paths.profiles.empty() || paths.overwrite.empty())
    return std::nullopt;
  return paths;
}

std::filesystem::path Instance::resolve_path(InstanceKind kind, bool strict) const {
  // A configured override may carry a path variable ($BASE_DIRECTORY,
  // %BASE_DIR%, $HOME, ...). Resolve it against the instance root here so
  // every consumer - and the plugin ABI - sees the same concrete directory
  // while the stored value stays exactly as configured, so a $BASE_DIRECTORY
  // override keeps following a relocation. An empty override keeps the
  // default under the root. Overrides may point anywhere; a directory
  // outside the instance is a valid configuration.
  const auto configured = [this, strict](const std::filesystem::path &override_value,
                                         const char *leaf) {
    return override_value.empty() ? info_.root / leaf
                                  : expand_path(override_value, info_.root, strict);
  };

  switch (kind) {
  case InstanceKind::Mods:
    return configured(info_.mods_dir, "mods");
  case InstanceKind::Downloads:
    return configured(info_.downloads_dir, "downloads");
  case InstanceKind::Cache:
    return configured(info_.cache_dir, "cache");
  case InstanceKind::CacheArchives:
  case InstanceKind::CacheThumbnails: {
    const auto cache = configured(info_.cache_dir, "cache");
    if (cache.empty())
      return {};
    return cache / (kind == InstanceKind::CacheArchives ? "archives" : "thumbnails");
  }
  case InstanceKind::Profiles:
    return configured(info_.profiles_dir, "profiles");
  case InstanceKind::Overwrite:
    return configured(info_.overwrite_dir, "overwrite");
  case InstanceKind::Plugins:
    return info_.root / "plugins";
  case InstanceKind::Logs:
    return info_.root / "logs";
  case InstanceKind::Config:
    return info_.root / "config";
  case InstanceKind::Masterlists:
    return info_.root / "masterlists";
  }
  return {};
}

void Instance::set_path_override(InstanceKind kind, const std::filesystem::path &path) {
  switch (kind) {
  case InstanceKind::Mods:
    info_.mods_dir = path;
    break;
  case InstanceKind::Downloads:
    info_.downloads_dir = path;
    break;
  case InstanceKind::Cache:
    info_.cache_dir = path;
    break;
  case InstanceKind::Profiles:
    info_.profiles_dir = path;
    break;
  case InstanceKind::Overwrite:
    info_.overwrite_dir = path;
    break;
  default:
    break;
  }
}

std::filesystem::path Instance::path_override(InstanceKind kind) const {
  switch (kind) {
  case InstanceKind::Mods:
    return info_.mods_dir;
  case InstanceKind::Downloads:
    return info_.downloads_dir;
  case InstanceKind::Cache:
    return info_.cache_dir;
  case InstanceKind::Profiles:
    return info_.profiles_dir;
  case InstanceKind::Overwrite:
    return info_.overwrite_dir;
  default:
    return {};
  }
}

std::filesystem::path Instance::toml_path() const {
  return info_.root / "instance.toml";
}

bool Instance::create_directories() const {
  // Validate all overrides before creating even the instance root.
  const auto paths = resolved_paths();
  if (!paths)
    return false;
  const std::filesystem::path dirs[] = {
      info_.root, paths->mods, paths->overwrite, paths->profiles, paths->downloads,
      paths->cache / "archives", paths->cache / "thumbnails",
      path_for(InstanceKind::Plugins), path_for(InstanceKind::Config)};
  std::error_code ec;
  for (const auto &dir : dirs) {
    std::filesystem::create_directories(dir, ec);
    if (ec)
      return false;
  }
  return true;
}

static void apply_instance_info(toml::table &tbl, const Instance::Info &info) {
  tbl.insert_or_assign("game_id", info.game_id);
  tbl.insert_or_assign("name", info.display_name);
  tbl.insert_or_assign("portable", info.portable);

  if (info.steam_appid > 0) {
    tbl.insert_or_assign("steam_appid", static_cast<int64_t>(info.steam_appid));
  } else {
    tbl.erase("steam_appid");
  }

  auto assign_or_erase = [&](const std::string &key, const std::filesystem::path &val) {
    if (val.empty())
      tbl.erase(key);
    else
      tbl.insert_or_assign(key, val.string());
  };

  assign_or_erase("game_dir", info.game_dir);
  assign_or_erase("game_mods_dir", info.game_mods_dir);

  // Per-folder overrides.
  assign_or_erase("mods_dir", info.mods_dir);
  assign_or_erase("downloads_dir", info.downloads_dir);
  assign_or_erase("cache_dir", info.cache_dir);
  assign_or_erase("profiles_dir", info.profiles_dir);
  assign_or_erase("overwrite_dir", info.overwrite_dir);
  assign_or_erase("plugins_txt_path", info.plugins_txt_path);

  auto assign_str_or_erase = [&](const std::string &key, const std::string &val) {
    if (val.empty())
      tbl.erase(key);
    else
      tbl.insert_or_assign(key, val);
  };

  auto assign_int_or_erase = [&](const std::string &key, int64_t val) {
    if (val == 0)
      tbl.erase(key);
    else
      tbl.insert_or_assign(key, val);
  };

  assign_str_or_erase("proton_runner", info.proton_runner);
  if (info.environment.empty()) {
    tbl.erase("environment");
  } else {
    toml::array env;
    for (const auto &entry : info.environment)
      env.push_back(entry);
    tbl.insert_or_assign("environment", std::move(env));
  }
  assign_str_or_erase("deploy_strategy", info.deploy_strategy);
  assign_str_or_erase("active_profile", info.active_profile);
  assign_str_or_erase("game_variant", info.game_variant);
  assign_str_or_erase("modpack_id", info.modpack_id);
  assign_int_or_erase("modpack_revision", info.modpack_revision);
  assign_str_or_erase("last_tab", info.last_tab);

  // Per-instance appearance overrides (Workspace-1065): surgical key updates
  // inside [appearance] so unrelated keys survive; drop the section when it
  // ends up empty.
  {
    toml::table *app = tbl["appearance"].as_table();
    if (!info.appearance_theme.empty() || !info.appearance_style.empty() ||
        !info.appearance_icon_pack.empty()) {
      if (!app) {
        tbl.insert_or_assign("appearance", toml::table{});
        app = tbl["appearance"].as_table();
      }
    }
    if (app) {
      auto assign_sub_or_erase = [&](const std::string &key, const std::string &val) {
        if (val.empty())
          app->erase(key);
        else
          app->insert_or_assign(key, val);
      };
      assign_sub_or_erase("theme", info.appearance_theme);
      assign_sub_or_erase("style", info.appearance_style);
      assign_sub_or_erase("icon_pack", info.appearance_icon_pack);
      if (app->empty())
        tbl.erase("appearance");
    }
  }

  // Per-instance disabled plugins (Workspace-1065): nullopt leaves any
  // existing [plugins] content untouched (global fallback); a set value
  // (possibly empty) owns the `disabled` key.
  if (info.plugins_disabled.has_value()) {
    toml::table *plug = tbl["plugins"].as_table();
    if (!plug) {
      tbl.insert_or_assign("plugins", toml::table{});
      plug = tbl["plugins"].as_table();
    }
    if (plug) {
      toml::array disabled;
      for (const auto &name : *info.plugins_disabled)
        disabled.push_back(name);
      plug->insert_or_assign("disabled", disabled);
    }
  }

  // Per-instance plugin options (Workspace-1065): only our [plugin_options]
  // section is managed; an empty map erases it (all-fallback). Individual
  // entries fall back to globals at read time, so only overrides are stored.
  if (info.plugin_options.empty()) {
    tbl.erase("plugin_options");
  } else {
    toml::table opts;
    for (const auto &[basename, settings] : info.plugin_options) {
      toml::table sub;
      for (const auto &[key, value] : settings)
        sub.insert_or_assign(key, value);
      opts.insert_or_assign(basename, sub);
    }
    tbl.insert_or_assign("plugin_options", opts);
  }
}

bool Instance::write_toml() const {
  return mutate_instance_toml(toml_path(), [&](toml::table &tbl) {
    apply_instance_info(tbl, info_);
  });
}

bool Instance::read_toml() {
  auto tbl = parse_instance_toml(toml_path());
  if (!tbl)
    return false;

  // Missing keys revert to the same defaults as a first load.
  Info fresh;
  fresh.root = info_.root;
  fresh.portable_default = info_.portable_default;
  fresh.portable = fresh.portable_default;
  info_ = std::move(fresh);

  if (auto v = (*tbl)["game_id"].value<std::string>()) {
    info_.game_id = *v;
  }
  if (auto v = (*tbl)["name"].value<std::string>()) {
    info_.display_name = *v;
  }
  if (auto v = (*tbl)["game_dir"].value<std::string>()) {
    info_.game_dir = *v;
  }
  if (auto v = (*tbl)["game_mods_dir"].value<std::string>()) {
    info_.game_mods_dir = *v;
  }
  if (auto v = (*tbl)["mods_dir"].value<std::string>()) {
    info_.mods_dir = *v;
  }
  if (auto v = (*tbl)["downloads_dir"].value<std::string>()) {
    info_.downloads_dir = *v;
  }
  if (auto v = (*tbl)["cache_dir"].value<std::string>()) {
    info_.cache_dir = *v;
  }
  if (auto v = (*tbl)["profiles_dir"].value<std::string>()) {
    info_.profiles_dir = *v;
  }
  if (auto v = (*tbl)["overwrite_dir"].value<std::string>()) {
    info_.overwrite_dir = *v;
  }
  if (auto v = (*tbl)["plugins_txt_path"].value<std::string>()) {
    info_.plugins_txt_path = *v;
  }
  if (auto v = (*tbl)["proton_runner"].value<std::string>()) {
    info_.proton_runner = *v;
  }
  if (const toml::array *env = (*tbl)["environment"].as_array()) {
    for (const auto &node : *env) {
      if (auto v = node.value<std::string>())
        info_.environment.push_back(*v);
    }
  }
  if (auto v = (*tbl)["deploy_strategy"].value<std::string>()) {
    info_.deploy_strategy = *v;
  }
  if (auto v = (*tbl)["active_profile"].value<std::string>()) {
    info_.active_profile = *v;
  }
  if (auto v = (*tbl)["game_variant"].value<std::string>()) {
    info_.game_variant = *v;
  }
  if (auto v = (*tbl)["modpack_id"].value<std::string>()) {
    info_.modpack_id = *v;
  }
  // The next export increments the revision and stores it in an int.
  if (auto v = (*tbl)["modpack_revision"].as_integer();
      v && v->get() >= 0 && v->get() < std::numeric_limits<int>::max()) {
    info_.modpack_revision = v->get();
  }
  if (auto v = (*tbl)["last_tab"].value<std::string>()) {
    info_.last_tab = *v;
  }
  // Per-instance appearance overrides (Workspace-1065). Missing keys stay
  // empty (= follow the global Settings value); an explicitly empty string
  // is also treated as unset.
  if (const toml::table *app = (*tbl)["appearance"].as_table()) {
    if (auto v = (*app)["theme"].value<std::string>())
      info_.appearance_theme = *v;
    if (auto v = (*app)["style"].value<std::string>())
      info_.appearance_style = *v;
    if (auto v = (*app)["icon_pack"].value<std::string>())
      info_.appearance_icon_pack = *v;
  }
  // Per-instance disabled plugins (Workspace-1065). The key's presence (even
  // as an empty array) marks an explicit override; a missing section/key
  // leaves nullopt (= global fallback).
  if (const toml::table *plug = (*tbl)["plugins"].as_table()) {
    if (const toml::array *disabled = (*plug)["disabled"].as_array()) {
      std::vector<std::string> names;
      for (const auto &node : *disabled) {
        if (auto v = node.value<std::string>())
          names.push_back(*v);
      }
      info_.plugins_disabled = std::move(names);
    }
  }
  // Per-instance plugin options (Workspace-1065). Dotted keys
  // (plugin1.option1 = "value") and nested tables ([plugin_options."a.so"])
  // both parse to nested tables; only string values are kept.
  if (const toml::table *opts = (*tbl)["plugin_options"].as_table()) {
    for (auto &&[basename, node] : *opts) {
      if (const toml::table *sub = node.as_table()) {
        for (auto &&[key, val] : *sub) {
          if (auto v = val.value<std::string>())
            info_.plugin_options[std::string(basename)][std::string(key)] = *v;
        }
      }
    }
  }
  if (auto v = (*tbl)["portable"].value<bool>()) {
    info_.portable = *v;
  }
  if (auto v = (*tbl)["steam_appid"].as_integer();
      v && v->get() >= 0 && v->get() <= std::numeric_limits<uint32_t>::max()) {
    info_.steam_appid = static_cast<uint32_t>(v->get());
  }
  return true;
}

bool Instance::write_key(const std::string &key, const std::string &value) {
  const auto &writer = static_cast<const Instance &>(*this);
  if (key != "proton_runner")
    return writer.write_key(key, value);

  auto current = from_root(info_.root);
  if (current.read_toml() && current.info().proton_runner == value) {
    *this = std::move(current);
    return true;
  }
  if (!writer.write_key(key, value))
    return false;
  auto saved = from_root(info_.root);
  if (!saved.read_toml() || saved.info().proton_runner != value)
    return false;
  *this = std::move(saved);
  return true;
}

bool Instance::write_key(const std::string &key, const std::string &value) const {
  return mutate_instance_toml(toml_path(), [&](toml::table &tbl) {
    if (value.empty())
      tbl.erase(key);
    else
      tbl.insert_or_assign(key, value);
  });
}

bool Instance::save_active_profile(const std::string &name) const {
  return mutate_instance_toml(toml_path(), [&](toml::table &tbl) {
    tbl.insert_or_assign("active_profile", name);
  }, MissingInstanceFile::Reject);
}

bool Instance::save_toolbar_shortcuts(const std::vector<std::string> &paths) const {
  return mutate_instance_toml(toml_path(), [&](toml::table &tbl) {
    // Order now lives in PriorityStore, folding in the per-mod sidecar and
    // icons in the referenced executable. Remove only the legacy keys.
    for (const char *legacy : {"mod_order", "folded_separators", "folded_mods",
                               "mod_parents", "toolbar_shortcut_icons"})
      tbl.erase(legacy);
    toml::array shortcuts;
    for (const auto &path : paths)
      shortcuts.push_back(path);
    tbl.insert_or_assign("toolbar_shortcuts", std::move(shortcuts));
  });
}

std::string Instance::to_instance_name(const std::string &display_name) {
  static const std::string invalid = R"(\/:*?"<>|)";
  std::string result;
  result.reserve(display_name.size());
  for (char c : display_name) {
    // Control characters (incl. NUL) are never filesystem-safe.
    if (static_cast<unsigned char>(c) < 0x20 || c == '\x7f')
      continue;
    if (invalid.find(c) != std::string::npos)
      continue;
    result += c;
  }
  // Trim dots and whitespace at both ends: leading dots would hide the
  // folder on Unix, trailing dots/spaces are illegal on Windows, and
  // trimming is what turns ".", ".." and "..." into "" (degenerate input).
  result.erase(0, result.find_first_not_of(". "));
  if (result.empty())
    return {};
  result.erase(result.find_last_not_of(". ") + 1);
  if (result.size() > 255)
    return {};

  // Windows reserves device names even with an extension or spaces
  // immediately before the extension. Keep the display spelling intact.
  auto stem = result.substr(0, result.find('.'));
  while (!stem.empty() && stem.back() == ' ')
    stem.pop_back();
  for (auto &c : stem)
    c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
  const auto digit = stem.substr(0, 3) == "com" || stem.substr(0, 3) == "lpt"
                         ? stem.substr(3)
                         : std::string{};
  if (stem == "con" || stem == "prn" || stem == "aux" || stem == "nul" ||
      stem == "conin$" || stem == "conout$" ||
      (digit.size() == 1 && digit[0] >= '1' && digit[0] <= '9') ||
      digit == "¹" || digit == "²" || digit == "³")
    result.insert(0, 1, '_');
  return result.size() <= 255 ? result : std::string{};
}

std::filesystem::path
Instance::resolve_portable_root(const std::filesystem::path &exe_dir) {
  auto toml = exe_dir / "instance.toml";
  std::error_code ec;
  if (std::filesystem::is_regular_file(toml, ec)) {
    return exe_dir;
  }
  return {};
}

bool Instance::is_portable(const std::filesystem::path &exe_dir) {
  return !resolve_portable_root(exe_dir).empty();
}

}  // namespace engine
