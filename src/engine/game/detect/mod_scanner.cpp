#include "engine/game/detect/mod_scanner.h"
#include "engine/instance/mod_state.h"
#include "engine/log/logger.h"
#include "engine/util/file_time.h"
#include "engine/util/fs_utils.h"
#include "engine/game/registry/game_features/game_feature_registry.h"
#include "engine/game/registry/game_knowledge.h"
#include "engine/mod/meta/mod_meta.h"
#include "engine/mod/meta/xml_util.h"
#include "engine/parallel/parallel.h"
#include "engine/profile/safe_write_file.h"
#include "platform/platform.h"

#include <algorithm>
#include <cstdio>
#include <fstream>
#include <limits>
#include <map>
#include <mutex>
#include <tuple>
#include <nlohmann/json.hpp>
#include <optional>
#include <regex>
#include <sstream>

namespace engine {

static std::string read_file_text(const std::filesystem::path &path) {
  std::ifstream f(path);
  if (!f)
    return {};
  return std::string((std::istreambuf_iterator<char>(f)),
                     std::istreambuf_iterator<char>());
}

// A directory or named pipe with a metadata filename is not a metadata file.
static std::string read_scan_metadata(const std::filesystem::path &path) {
  std::error_code ec;
  if (!std::filesystem::is_regular_file(path, ec))
    return {};
  return read_file_text(path);
}

// --- Helpers ---

static std::vector<std::string> split_csv(const std::string &s) {
  std::vector<std::string> result;
  std::istringstream ss(s);
  std::string token;
  while (std::getline(ss, token, ',')) {
    // trim
    auto start = token.find_first_not_of(" \t");
    auto end   = token.find_last_not_of(" \t");
    if (start != std::string::npos) {
      result.push_back(token.substr(start, end - start + 1));
    }
  }
  return result;
}

static bool ci_equals(const std::string &a, const std::string &b) {
  if (a.size() != b.size())
    return false;
  for (size_t i = 0; i < a.size(); ++i) {
    if (std::tolower(static_cast<unsigned char>(a[i])) !=
        std::tolower(static_cast<unsigned char>(b[i])))
      return false;
  }
  return true;
}

static bool should_ignore(const std::string &name,
                          const std::vector<std::string> &ignored) {
  for (const auto &ig : ignored) {
    if (ci_equals(name, ig))
      return true;
  }
  return false;
}

// Creation Club content (Skyrim SE/AE: ccBGSSSE*.esm, ccQDRSSE*.esl, ...)
// ships as game Data-dir files but is never enumerated in a game's declared
// native list (the list would need every CC release enumerated). The plugin
// database already identifies CC content by its "cc" filename prefix
// (Database::refresh: prefix match, force-loaded, pinned above user
// plugins) - the scanner mirrors that convention so a CC-named folder in
// the mods dir (a manual Data copy, a botched install, an import quirk)
// scans unmanaged instead of as a managed mod. The plugin-extension
// requirement keeps arbitrary "cc"-prefixed mod folders (no extension)
// regular mods; the match is case-insensitive (on-disk case varies).
static bool is_creation_club_plugin_name(const std::string &name) {
  if (name.size() < 7)  // "cc" + 1 char + ".esm" (shortest plugin suffix)
    return false;
  if (std::tolower(static_cast<unsigned char>(name[0])) != 'c' ||
      std::tolower(static_cast<unsigned char>(name[1])) != 'c')
    return false;
  auto dot = name.find_last_of('.');
  if (dot == std::string::npos)
    return false;
  const std::string ext = name.substr(dot + 1);
  return ci_equals(ext, "esp") || ci_equals(ext, "esm") || ci_equals(ext, "esl");
}

// Folder timestamps for the mod list's Installation/Changed columns. MO2's
// COL_INSTALLTIME reads the mod folder's birth time (a Replace install
// recreates the folder → new time; Merge keeps it → old time preserved), and
// "Changed" is the folder's last-write time. Birth time is not in the C++
// std::filesystem API, so it needs statx(2) on Linux; when the filesystem
// doesn't report btime the install time falls back to the write time. Epoch
// seconds, 0 on error.
static void folder_timestamps(const std::filesystem::path &dir, int64_t &install,
                              int64_t &changed) {
  install = 0;
  changed = 0;

  std::error_code ec;
  auto mtime = std::filesystem::last_write_time(dir, ec);
  if (ec)
    return;
  const int64_t mtime_sec = file_epoch_seconds(mtime);
  changed = mtime_sec;

  if (const auto btime = engine::file_birth_time(dir); btime && *btime > 0)
    install = *btime;
  if (install <= 0)
    install = mtime_sec;
}

// --- ModScanner ---

// Cache by hook value as well as game. A plugin reload may change either
// the expression or mapping. Invalid hooks are cached too, to warn only once.
static const std::optional<std::regex> &compiled_hook(const std::string &game,
                                                      const std::string &key,
                                                      const std::string &pattern) {
  static std::mutex mutex;
  static std::map<std::tuple<std::string, std::string, std::string>,
                  std::optional<std::regex>>
      cache;
  std::lock_guard lock(mutex);
  auto [it, fresh] = cache.try_emplace(std::make_tuple(game, key, pattern));
  if (fresh && !pattern.empty()) {
    try {
      it->second.emplace(pattern);
      if (key == "workshop_id_pattern" && !it->second->mark_count())
        it->second.reset();
    } catch (const std::regex_error &) {
      it->second.reset();
    }
    if (!it->second)
      Logger::instance().warn(game + ": invalid " + key +
                              (key == "workshop_id_pattern"
                                   ? " (expected regex capturing numeric ID)"
                                   : " (expected valid regular expression)"));
  }
  return it->second;
}

static int64_t parse_workshop_id(const std::optional<std::regex> &pattern,
                                 const std::string &folder) {
  if (!pattern)
    return 0;
  try {
    std::smatch match;
    if (std::regex_search(folder, match, *pattern)) {
      const auto id = match[1].str();
      if (!id.empty() && id.find_first_not_of("0123456789") == std::string::npos)
        return std::stoll(id);
    }
  } catch (const std::out_of_range &) {
    // A numeric suffix too large for a Workshop ID is not a match.
  } catch (const std::regex_error &) {
    // The regex engine may reject a particular input for complexity.
  }
  return 0;
}

int64_t ModScanner::workshop_id(const GameKnowledge &knowledge,
                                const std::string &game_id, const std::string &folder) {
  return parse_workshop_id(
      compiled_hook(game_id, "workshop_id_pattern",
                    knowledge.get(game_id, "workshop_id_pattern", "")),
      folder);
}

using TagMap = std::map<std::string, int>;
static const TagMap &workshop_mapping(const std::string &game,
                                      const std::string &json) {
  static std::mutex mutex;
  static std::map<std::pair<std::string, std::string>, TagMap> cache;
  std::lock_guard lock(mutex);
  auto [it, fresh] = cache.try_emplace(std::make_pair(game, json));
  if (fresh && !json.empty()) {
    const auto parsed = nlohmann::json::parse(json, nullptr, false);
    bool valid        = parsed.is_object();
    if (valid) {
      for (const auto &[tag, id] : parsed.items()) {
        if (tag.empty() || !id.is_number_integer() || id <= 0 ||
            id > std::numeric_limits<int>::max()) {
          valid = false;
          break;
        }
        it->second.emplace(tag, id.get<int>());
      }
    }
    if (!valid) {
      it->second.clear();
      Logger::instance().warn(
          game + ": invalid workshop_tag_categories "
                 "(expected JSON object mapping tag names to positive integer IDs)");
    }
  }
  return it->second;
}

static std::vector<int>
map_workshop_tags_to_categories(const std::vector<std::string> &tags,
                                const TagMap &mapping) {
  std::vector<int> result;
  for (auto tag : tags) {
    std::transform(tag.begin(), tag.end(), tag.begin(), [](unsigned char c) {
      return std::tolower(c);
    });
    const auto it = mapping.find(tag);
    if (it != mapping.end() &&
        std::find(result.begin(), result.end(), it->second) == result.end())
      result.push_back(it->second);
  }
  return result;
}

std::vector<int> ModScanner::workshop_categories(const GameKnowledge &knowledge,
                                                 const std::string &game_id,
                                                 const std::string &tags_csv) {
  return map_workshop_tags_to_categories(
      split_csv(tags_csv),
      workshop_mapping(game_id, knowledge.get(game_id, "workshop_tag_categories", "")));
}

// Per-game settings read from GameKnowledge hooks, shared by the directory scan
// and the single-folder scan so both classify a mod identically.
struct ScanConfig {
  std::string disable_file;
  std::vector<std::string> ignored;
  std::string metadata_file;
  std::string name_tag;
  std::string version_tag;
  bool use_xml_meta = false;
  std::string separator_suffix;
  std::optional<std::regex> workshop_pattern;
  std::optional<std::regex> priority_prefix_re;
  // Per-game content allow-lists (MO2's GamebryoModDataChecker analogue).
  // Both empty → no checker registered → no folder can look invalid.
  std::vector<std::string> valid_dirs;
  std::vector<std::string> valid_exts;
  // Declared base-game plugin filenames (native_plugins_csv: the registry
  // game_plugins feature first, else the game_native_plugins knowledge
  // hook). A folder in the mods dir carrying one of these names is vanilla
  // content that landed in the wrong place - scan_entry flags it unmanaged
  // instead of listing it as a managed mod. Empty when the game declares
  // no native plugins (the stray-file synthesis in ModScanWorker is gated
  // the same way).
  std::vector<std::string> native_plugins;
  // Steam Workshop tag → category mapping (JSON: {"lowercase_tag": cat_id}).
  // Empty when the game doesn't register the workshop_tag_categories hook.
  TagMap workshop_tag_categories;
  // XML element name that contains category tags in the metadata file
  // (e.g. "tag" for Isaac's <tag id="Lua"/>). Empty = not an XML-tag game.
  std::string metadata_tag_element;
  // Hybrid games (Isaac-style): mods deploy into mods/<ModName>/, so a
  // rootOverride flag on a managed (non-Workshop) mod would scatter its
  // files into the mods root. Tracked here so the scanner can drop it.
  bool deploy_include_mod_id = false;
  // Content classifier (MO2 ModDataContent) and script extender plugin subpath,
  // resolved once per scan instead of per mod.
  std::shared_ptr<const ModDataContentFeature> content_feature;
  std::string script_extender_plugin_path;
};

// MO2's GamebryoModDataChecker::dataLooksValid analogue: a folder has valid
// game data if it contains a recognized metadata file (managed mod), at
// least one game plugin / archive file (.esp/.esm/.esl/.bsa/.ba2) at the top
// level, OR a top-level subdirectory whose name matches a recognized data
// directory from the checker's allow-list. No allow-lists registered →
// nothing can look invalid.
static bool content_looks_valid(const ScanConfig &cfg,
                                const std::filesystem::path &entry_path) {
  if (cfg.valid_dirs.empty())
    return true;

  std::error_code ec;
  if (!cfg.metadata_file.empty() &&
      std::filesystem::exists(entry_path / cfg.metadata_file, ec))
    return true;

  static const std::vector<std::string> kPluginExts = {"esp", "esm", "esl", "bsa",
                                                       "ba2"};

  for (std::filesystem::directory_iterator it(entry_path, ec), end;
       !ec && it != end; it.increment(ec)) {
    const auto &entry = *it;
    // Check for recognized data subdirectories (MO2 GamebryoModDataChecker
    // allows mods with recognized folder names like textures/, meshes/, etc.)
    if (entry.is_directory(ec)) {
      auto dir_name = entry.path().filename().string();
      for (const auto &vd : cfg.valid_dirs)
        if (ci_equals(dir_name, vd))
          return true;
    }
    // Check for game plugin / archive files at the top level
    if (!entry.is_regular_file(ec))
      continue;
    auto dot = entry.path().filename().string().find_last_of('.');
    if (dot == std::string::npos)
      continue;
    auto ext = entry.path().filename().string().substr(dot + 1);
    for (const auto &pe : kPluginExts)
      if (ci_equals(ext, pe))
        return true;
  }
  return false;
}

static ScanConfig make_scan_config(const GameKnowledge &knowledge,
                                   const std::string &game_id) {
  ScanConfig cfg;
  cfg.disable_file = disable_mechanism_for(knowledge, game_id);
  auto ignored_csv = knowledge.get(game_id, "ignored_files", "");
  // MO2-style metadata is a meta.ini in the mod folder. Games whose engine
  // reads XML metadata from mod folders (Isaac's metadata.xml) register the
  // filename and name/version tags via hooks.
  cfg.metadata_file    = knowledge.get(game_id, "metadata_file", "meta.ini");
  cfg.name_tag         = knowledge.get(game_id, "metadata_name_tag", "name");
  cfg.version_tag      = knowledge.get(game_id, "metadata_version_tag", "version");
  cfg.use_xml_meta     = !cfg.metadata_file.empty() && cfg.metadata_file != "meta.ini";
  cfg.separator_suffix = knowledge.get(game_id, "separator_suffix", "_separator");
  cfg.workshop_pattern =
      compiled_hook(game_id, "workshop_id_pattern",
                    knowledge.get(game_id, "workshop_id_pattern", ""));
  cfg.priority_prefix_re = compiled_hook(
      game_id, "priority_prefix_re", knowledge.get(game_id, "priority_prefix_re", ""));
  cfg.deploy_include_mod_id =
      knowledge.get(game_id, "deploy_include_mod_id", "false") == "true";
  // Content-validity allow-lists come from the game's support plugin, never
  // hardcoded here: mod_valid_dirs = valid top-level folder names (CSV),
  // mod_valid_exts = valid top-level file extensions (CSV, no leading dot).
  cfg.valid_dirs = split_csv(knowledge.get(game_id, "mod_valid_dirs", ""));
  cfg.valid_exts = split_csv(knowledge.get(game_id, "mod_valid_exts", ""));
  // Base-game plugin filenames for the unmanaged-folder guard in
  // scan_entry. Resolved through the same registry-first helper the
  // ModScanWorker synthesis uses, so both classify a vanilla name
  // identically.
  cfg.native_plugins = split_csv(native_plugins_csv(knowledge, game_id));

  cfg.ignored = split_csv(ignored_csv);
  // Game-registered vanilla directories (e.g. Scripts/, Meshes/) that must
  // not appear as mods.  The "ignored_dirs" hook is a CSV of folder names
  // the engine should skip during directory scanning - same semantics as
  // ignored_files but scoped to subdirectories of the mods dir.
  auto ignored_dirs = split_csv(knowledge.get(game_id, "ignored_dirs", ""));
  for (auto &d : ignored_dirs) {
    if (!should_ignore(d, cfg.ignored))
      cfg.ignored.push_back(std::move(d));
  }
  // Steam Workshop tag → category mapping (optional per-game hook)
  cfg.workshop_tag_categories =
      workshop_mapping(game_id, knowledge.get(game_id, "workshop_tag_categories", ""));
  // XML element name for category tags in metadata (e.g. "tag" for
  // <tag id="Lua"/>). Only used when use_xml_meta is true.
  cfg.metadata_tag_element = knowledge.get(game_id, "metadata_tag_element", "");
  // Always ignore system directories during directory scanning
  cfg.ignored.emplace_back("overwrite");
  if (!cfg.metadata_file.empty() &&
      should_ignore(cfg.metadata_file, cfg.ignored) == false) {
    cfg.ignored.push_back(cfg.metadata_file);
  }
  if (!cfg.disable_file.empty() &&
      should_ignore(cfg.disable_file, cfg.ignored) == false) {
    cfg.ignored.push_back(cfg.disable_file);
  }
  // Content-validity allow-lists drive MO2's FLAG_INVALID ("No valid game
  // data"). The P1.2 Game::Features::Registry is the override seam: any plugin
  // can register a mod_data_checker for this game (priority + replace, MO2
  // IGameFeatures - combined across all registered checkers). A registered
  // checker wins; the per-game CSV hooks (mod_valid_dirs/mod_valid_exts)
  // remain the fallback for games whose plugin still uses them (Isaac) and
  // for the scanner's own knowledge-driven tests.
  auto checker = Game::Features::Registry::instance().resolve_mod_data_checker(game_id);
  if (checker) {
    cfg.valid_dirs = checker->folder_names();
    cfg.valid_exts = checker->file_extensions();
  } else {
    cfg.valid_dirs = split_csv(knowledge.get(game_id, "mod_valid_dirs", ""));
    cfg.valid_exts = split_csv(knowledge.get(game_id, "mod_valid_exts", ""));
  }
  cfg.content_feature = mod_data_content_for(knowledge, game_id);
  cfg.script_extender_plugin_path =
      script_extender_plugin_path_for(knowledge, game_id);
  return cfg;
}

// Mirror/backup state (Workspace-0pi5): a folder whose meta.ini carries a
// [Mirror] section is a mirrored source or a mirror backup. The stored
// sourcePath is checked live: a missing path means the external source is
// gone (deleted by Steam etc.) and this folder is the surviving backup.
static void apply_mirror_state(ScannedMod &mod,
                               const std::filesystem::path &entry_path) {
  std::error_code ec;
  auto meta_path = entry_path / "meta.ini";
  if (!std::filesystem::is_regular_file(meta_path, ec))
    return;
  engine::ModMeta meta = engine::ModMeta::load_file(meta_path);
  if (!meta.is_mirrored())
    return;
  mod.is_mirrored        = true;
  mod.mirror_source_path = meta.mirror_source_path();
  if (!mod.mirror_source_path.empty() &&
      !std::filesystem::exists(mod.mirror_source_path, ec))
    mod.mirror_source_missing = true;
}

enum class FolderContent { Unknown, Empty, Present };

// Deployment filters cannot prove a folder is safe to trash. Only regular
// metadata files at the root are bookkeeping. Never follow links for cleanup.
static FolderContent inspect_content(const std::filesystem::path &folder,
                                     bool *has_hidden_files = nullptr,
                                     std::error_code *walk_error = nullptr) {
  namespace fs = std::filesystem;
  std::error_code ec;
  bool uncertain = false;
  bool found = false;
  for (fs::recursive_directory_iterator it(folder, ec), end;
       !ec && it != end; it.increment(ec)) {
    const auto status = it->symlink_status(ec);
    if (ec)
      break;
    const auto &path = it->path();
    if (fs::is_directory(status)) {
      if (engine::is_skipped_directory(path.filename().string())) {
        it.disable_recursion_pending();
        uncertain = true;
      }
      continue;
    }
    if (!fs::is_regular_file(status)) {
      uncertain = true;
      continue;
    }
    if (has_hidden_files && engine::is_hidden_file(path))
      *has_hidden_files = true;
    if (it.depth() == 0 &&
        (path.filename() == "meta.ini" || path.filename() == "metadata.xml"))
      continue;
    found = true;
    if (!has_hidden_files || *has_hidden_files)
      return FolderContent::Present;
  }
  if (walk_error)
    *walk_error = ec;
  if (found)
    return FolderContent::Present;
  return ec || uncertain ? FolderContent::Unknown : FolderContent::Empty;
}

// Classify a single mod folder. Returns nullopt for ignored folders, symlink
// folders pointing into managed trees (e.g. Overwrite), and folders with no
// recognized metadata. A folder named exactly like a declared base-game
// plugin - or matching the Creation Club cc*.esp/esm/esl pattern - is
// flagged unmanaged (is_game_native) instead: vanilla content, never a
// managed mod.
static std::optional<ScannedMod>
scan_entry(const std::filesystem::path &entry_path, const ScanConfig &cfg,
           const std::vector<std::filesystem::path> &ignore_symlink_targets) {
  auto folder_name = entry_path.filename().string();
  if (should_ignore(folder_name, cfg.ignored))
    return std::nullopt;

  // Base-game plugins are never managed mods. A folder in the mods dir
  // named exactly like a declared native plugin (Skyrim.esm, a CC .esl,
  // ...) is vanilla content that landed in the wrong place - a manual copy
  // of Data files, a botched install, an import quirk. Flag it unmanaged
  // so it renders as "Unmanaged:" with no checkbox and stays out of the
  // sort/conflict/update flows - the same semantics as ModScanWorker's
  // Data-backed synthesized rows. The match is case-insensitive (on-disk
  // case varies); only exact filenames match, so a folder merely named
  // "Skyrim" stays a regular mod. The worker's `existing` set already
  // holds this folder name, so the Data-backed synthesis for the same file
  // is skipped - exactly one row results.
  bool is_native = false;
  for (const auto &native : cfg.native_plugins) {
    if (ci_equals(folder_name, native)) {
      is_native = true;
      break;
    }
  }
  // Creation Club files are matched by pattern, not by list membership: no
  // game enumerates every CC release in its declared natives, but a
  // cc-prefixed plugin is vanilla content by the same convention the plugin
  // database uses (Database::refresh). Gated on a non-empty native list so
  // games with no unmanaged concept keep scanning every folder as a mod.
  if (!is_native && !cfg.native_plugins.empty() &&
      is_creation_club_plugin_name(folder_name)) {
    is_native = true;
  }
  if (is_native) {
    ScannedMod mod;
    mod.folder_name    = folder_name;
    mod.display_name   = folder_name;
    mod.raw_name       = folder_name;
    mod.is_game_native = true;
    mod.enabled        = true;
    return mod;
  }

  // Skip directories that are symlinks to paths we manage (e.g. Overwrite)
  if (!ignore_symlink_targets.empty()) {
    std::error_code ec2;
    if (std::filesystem::is_symlink(entry_path, ec2)) {
      auto link_target = std::filesystem::read_symlink(entry_path, ec2);
      if (!ec2) {
        if (link_target.is_relative())
          link_target =
              std::filesystem::absolute(entry_path.parent_path() / link_target);
        auto resolved = std::filesystem::weakly_canonical(link_target, ec2);
        if (!ec2) {
          bool skip = false;
          for (const auto &ignore_root : ignore_symlink_targets) {
            auto canon_root = std::filesystem::weakly_canonical(ignore_root, ec2);
            if (!ec2) {
              auto r_str = resolved.string();
              auto i_str = canon_root.string();
              if (r_str.size() >= i_str.size() &&
                  r_str.compare(0, i_str.size(), i_str) == 0) {
                skip = true;
                break;
              }
            }
          }
          if (skip)
            return std::nullopt;
        }
      }
    }
  }

  ScannedMod mod;
  mod.folder_name = folder_name;

  mod.workshop_id = parse_workshop_id(cfg.workshop_pattern, folder_name);

  // Installation/Changed for the mod list: folder birth time and last-write
  // time (MO2 COL_INSTALLTIME semantics). Set for separators too; the
  // Overwrite/MERGED pseudo-rows are synthesized elsewhere and stay 0.
  folder_timestamps(entry_path, mod.install_time, mod.changed_time);

  // Check for separator (game-specific suffix)
  if (!cfg.separator_suffix.empty() &&
      folder_name.size() > cfg.separator_suffix.size() &&
      folder_name.compare(folder_name.size() - cfg.separator_suffix.size(),
                          cfg.separator_suffix.size(), cfg.separator_suffix) == 0) {
    mod.is_separator = true;

    // MO2-style separator: the folder is "<name>_separator" and the
    // display name is the folder minus the suffix (ModList::getDisplayName).
    // An optional color comes from the meta.ini [General] color key -
    // the same file MO2's setColor writes. No color means no color.
    mod.display_name =
        folder_name.substr(0, folder_name.size() - cfg.separator_suffix.size());
    auto meta_path    = entry_path / "meta.ini";
    auto meta_content = read_scan_metadata(meta_path);
    if (!meta_content.empty()) {
      engine::ModMeta meta;
      if (meta.parse(meta_content)) {
        mod.separator_color = meta.get("General", "color");
      }
    }
    mod.raw_name = folder_name;
    return mod;
  }

  // Parse metadata file
  if (cfg.use_xml_meta) {
    // XML metadata (Isaac): name/version come from the configured tags.
    // A folder without the metadata file is STILL a mod (MO2 lists every
    // folder in Mods/); it is flagged no_metadata so the UI can warn it
    // wasn't installed by the manager.
    auto metadata_path = entry_path / cfg.metadata_file;
    std::error_code metadata_ec;
    if (!std::filesystem::exists(metadata_path, metadata_ec)) {
      mod.no_metadata  = true;
      mod.raw_name     = folder_name;
      mod.display_name = folder_name;
    } else {
      auto content = read_scan_metadata(metadata_path);
      auto raw_name =
          content.empty() ? std::string{} : xml_find_tag(content, cfg.name_tag);
      if (raw_name.empty()) {
        mod.raw_name     = folder_name;
        mod.display_name = folder_name;
      } else {
        mod.raw_name = raw_name;
        mod.has_native_name = true;

        // Normalize name: strip priority prefix if configured
        if (cfg.priority_prefix_re) {
          try {
            const auto &prefix_re = *cfg.priority_prefix_re;
            // Extract the numeric prefix value before stripping
            std::smatch m;
            if (std::regex_search(raw_name, m, prefix_re)) {
              auto prefix_str = m.str();
              // Strip non-digits to get the number
              std::string digits;
              for (char c : prefix_str) {
                if (std::isdigit(static_cast<unsigned char>(c)))
                  digits += c;
              }
              if (!digits.empty()) {
                try {
                  mod.priority = std::stoi(digits);
                } catch (...) {
                }
              }
            }
            mod.display_name = std::regex_replace(raw_name, prefix_re, "");
          } catch (...) {
            mod.display_name = raw_name;
          }
        } else {
          mod.display_name = raw_name;
        }

        // Trim whitespace from display name
        auto first = mod.display_name.find_first_not_of(" \t");
        if (first != std::string::npos) {
          mod.display_name = mod.display_name.substr(first);
        }

        // Parse version
        mod.version = xml_find_tag(content, cfg.version_tag);

        // Extract category tags from metadata XML element (e.g.
        // <tag id="Lua"/>). The plugin declares the element name via the
        // metadata_tag_element hook; "id" attribute values become tag
        // names that the workshop_tag_categories hook maps to IDs.
        if (!cfg.metadata_tag_element.empty()) {
          const std::string needle = "<" + cfg.metadata_tag_element + " id=\"";
          auto npos                = std::string::size_type(0);
          std::vector<std::string> xml_tags;
          while ((npos = content.find(needle, npos)) != std::string::npos) {
            npos += needle.size();
            auto end = content.find('"', npos);
            if (end == std::string::npos)
              break;
            xml_tags.push_back(content.substr(npos, end - npos));
            if (!mod.xml_tags_csv.empty())
              mod.xml_tags_csv += ',';
            mod.xml_tags_csv += xml_tags.back();
            npos = end + 1;
          }
          if (!xml_tags.empty()) {
            mod.category_ids =
                map_workshop_tags_to_categories(xml_tags, cfg.workshop_tag_categories);
          }
        }
      }
    }
  } else {
    // MO2-style meta.ini: the folder name IS the mod name; the ini
    // carries the version. A legacy metadata.xml (written by older GMM
    // installs for every game) is read as a fallback so pre-fix mods
    // keep loading - it is never written for non-XML games again.
    auto meta_path = entry_path / "meta.ini";
    auto content   = read_scan_metadata(meta_path);
    if (content.empty()) {
      auto legacy_path = entry_path / "metadata.xml";
      auto legacy      = read_scan_metadata(legacy_path);
      if (!legacy.empty()) {
        mod.raw_name     = folder_name;
        mod.display_name = folder_name;
        mod.version      = xml_find_tag(legacy, "version");
      } else {
        // No metadata at all: still emit the folder (MO2 lists every
        // folder) and flag it so the UI warns it isn't a managed mod.
        mod.no_metadata  = true;
        mod.raw_name     = folder_name;
        mod.display_name = folder_name;
      }
    } else {
      engine::ModMeta meta;
      if (meta.parse(content)) {
        mod.raw_name     = folder_name;
        mod.display_name = folder_name;
        mod.version      = meta.get("General", "version");
        // FOMOD-installed marker: install_stage writes [fomod] choices=
        // so reinstalls can restore selections and the UI can flag the
        // mod. This is the retroactive scan too - every load re-reads
        // meta.ini, so mods installed before the marker existed are
        // picked up here if their meta.ini already has the section.
        mod.is_fomod =
            meta.has_section("fomod") && !meta.get("fomod", "choices").empty();
        // Root-override marker: when set, the mod's folder is treated as
        // the game's root directory at deploy time (files under a leading
        // Data/ folder still land in Data/; everything else goes to root).
        mod.root_override = meta.get("General", "rootOverride") == "1";
        // Hybrid games (Isaac-style, deploy_include_mod_id): managed
        // (non-Workshop) mods deploy to their own folder, so a rootOverride
        // flag would scatter their files into the mods root. Honor it only
        // for Steam Workshop mods. Workshop detection mirrors deploy_utils:
        // [SteamWorkshop]workshop_id, source_type steam/steam_workshop, or a
        // trailing _<digits> folder name (Isaac workshop id).
        if (cfg.deploy_include_mod_id && mod.root_override) {
          bool is_workshop =
              mod.workshop_id != 0 ||
              !meta.get("SteamWorkshop", "workshop_id").empty() ||
              meta.get("GameModManager", "source_type") == "steam" ||
              meta.get("GameModManager", "source_type") == "steam_workshop";
          if (!is_workshop) {
            const std::string &fn = folder_name;
            auto us               = fn.rfind('_');
            if (us != std::string::npos && us + 1 < fn.size()) {
              bool all_digits = true;
              for (size_t k = us + 1; k < fn.size(); ++k)
                if (!std::isdigit(static_cast<unsigned char>(fn[k]))) {
                  all_digits = false;
                  break;
                }
              if (all_digits)
                is_workshop = true;
            }
          }
          if (!is_workshop)
            mod.root_override = false;
        }
      } else {
        // Malformed meta.ini: MO2's QSettings reads it as empty, so the
        // folder keeps its defaults rather than vanishing from the list.
        mod.raw_name     = folder_name;
        mod.display_name = folder_name;
      }
    }
  }

  // MO2's validated marker: [General] validated=true in the folder's
  // meta.ini - the file MO2's markValidated writes ("Ignore missing data").
  // Read for every game (an XML game's meta.ini is GMM-owned, never read by
  // the game itself) so the marker suppresses both flags below.
  if (!mod.validated) {
    auto meta_path    = entry_path / "meta.ini";
    auto meta_content = read_scan_metadata(meta_path);
    if (!meta_content.empty()) {
      engine::ModMeta meta;
      if (meta.parse(meta_content) && meta.get("General", "validated") == "true") {
        mod.validated = true;
      }
    }
  }
  mod.no_metadata  = mod.no_metadata && !mod.validated;
  mod.invalid_data = !mod.validated && !content_looks_valid(cfg, entry_path);
  if (cfg.content_feature && !mod.is_separator && !mod.is_overwrite &&
      !mod.is_game_native) {
    mod.content_ids = cfg.content_feature->contents_for_folder(
        entry_path, cfg.script_extender_plugin_path);
  }

  // Mirror/backup marker (Workspace-0pi5): [Mirror] in the folder's own
  // meta.ini. Read for every game (an XML game's meta.ini is GMM-owned, so
  // mirrored Isaac sources and their backups are flagged here too).
  apply_mirror_state(mod, entry_path);

  std::error_code walk_ec;
  const auto content = inspect_content(entry_path, &mod.has_hidden_files, &walk_ec);
  if (walk_ec)
    throw std::filesystem::filesystem_error("Incomplete mod scan", entry_path,
                                            walk_ec);
  mod.content_unknown = content == FolderContent::Unknown;
  mod.is_empty = content == FolderContent::Empty && !mod.is_separator &&
                 !mod.is_overwrite;

  // Check for disable sentinel
  if (!cfg.disable_file.empty()) {
    auto disable_path = entry_path / cfg.disable_file;
    std::error_code disable_ec;
    const auto status = std::filesystem::symlink_status(disable_path, disable_ec);
    mod.enabled = status.type() == std::filesystem::file_type::not_found &&
                  (!disable_ec || disable_ec == std::errc::no_such_file_or_directory);
    if (!mod.enabled && (disable_ec || !std::filesystem::status_known(status))) {
      // An unreadable marker cannot prove that the mod is enabled or empty.
      mod.content_unknown = true;
      mod.is_empty = false;
    }
  }

  // Map Steam Workshop tags to category IDs when the game provides
  // a workshop_tag_categories hook. Tags are stored in meta.ini by the
  // SteamWorkshopProvider during download; the mapping is a JSON object
  // of {lowercase_tag: category_id} registered via the plugin hook.
  if (!cfg.workshop_tag_categories.empty()) {
    auto meta_path    = entry_path / "meta.ini";
    auto meta_content = read_scan_metadata(meta_path);
    if (!meta_content.empty()) {
      engine::ModMeta meta;
      if (meta.parse(meta_content)) {
        auto tags_csv = meta.get("SteamWorkshop", "tags");
        if (!tags_csv.empty()) {
          auto tags = split_csv(tags_csv);
          mod.category_ids =
              map_workshop_tags_to_categories(tags, cfg.workshop_tag_categories);
        }
      }
    }
  }

  return mod;
}

// Shared implementation: scan the given mods_dir for mods.
static std::vector<ScannedMod>
scan_impl(const GameKnowledge &knowledge, const std::string &game_id,
          const std::filesystem::path &mods_dir,
          const std::vector<std::filesystem::path> &ignore_symlink_targets) {

  auto cfg = make_scan_config(knowledge, game_id);

  std::vector<ScannedMod> mods;

  if (!std::filesystem::exists(mods_dir)) {
    Logger::instance().warn("ModScanner: mods directory not found: " +
                            mods_dir.string());
    return mods;
  }

  // Collect candidate entry paths sequentially. directory_iterator is
  // not safe to walk concurrently across threads on the same directory,
  // and the .gmm_* scratch filter must run before parallel dispatch.
  std::vector<std::filesystem::path> candidates;
  for (const auto &entry : std::filesystem::directory_iterator(mods_dir)) {
    if (!entry.is_directory())
      continue;

    // GMM-internal scratch dirs (.gmm_overlay_work, .gmm_staging, ...) are
    // never mods, wherever they land in the mods dir - they are manager
    // machinery, not user content (e.g. .gmm_overlay_work can end up here
    // as an overlay-launch artifact).
    if (is_install_scratch(entry.path().filename().string()))
      continue;

    candidates.push_back(entry.path());
  }

  // Per-mod work is embarrassingly parallel: read-only filesystem stats,
  // meta.ini parse, regex, no shared mutation. The only shared state is
  // `mods` (push_back under a mutex - the scan itself is the bulk of the
  // time, the lock is uncontended for most of it) and the Logger (already
  // mutex-guarded).
  std::mutex mods_mu;
  const size_t n = candidates.size();
  parallel::for_each(n, [&](size_t i) {
    auto mod = scan_entry(candidates[i], cfg, ignore_symlink_targets);
    if (!mod)
      return;
    std::lock_guard<std::mutex> lock(mods_mu);
    mods.push_back(std::move(*mod));
  });

  // Sort: separators first, then by priority if available,
  // else alphabetical
  std::sort(mods.begin(), mods.end(), [](const ScannedMod &a, const ScannedMod &b) {
    if (a.is_separator != b.is_separator)
      return a.is_separator;
    if (a.priority >= 0 && b.priority >= 0)
      return a.priority != b.priority ? a.priority < b.priority
                                      : a.folder_name < b.folder_name;
    if (a.priority >= 0)
      return true;  // has priority, comes before alphabetical
    if (b.priority >= 0)
      return false;
    return a.display_name != b.display_name ? a.display_name < b.display_name
                                            : a.folder_name < b.folder_name;
  });

  Logger::instance().debug("ModScanner: found " + std::to_string(mods.size()) +
                           " mods in " + mods_dir.string());

  return mods;
}

std::vector<ScannedMod>
ModScanner::scan(const GameKnowledge &knowledge, const std::string &game_id,
                 const std::filesystem::path &game_install_dir,
                 const std::vector<std::filesystem::path> &ignore_symlink_targets,
                 const std::filesystem::path &override_mods_dir) {

  // Workspace-93m: resolve through the single resolution point instead of
  // appending mods_subpath here. When game_mods_dir is set (instance
  // override or plugin hook) it IS the mods folder - nothing may be
  // appended to it.
  // Workspace-s3hn: the resolution chain intentionally stops at
  // game_install_dir/mod_scan_subpath. Falling back to mods_subpath or
  // game_install_dir itself would walk vanilla game content (Data/, SKSE,
  // Scripts, Meshes, Source, ...) and synthesize it as ScannedMod rows,
  // contrary to MO2. The empty-result is the right answer for games that
  // declare no hook: the caller (ModScanWorker) falls back to the
  // instance mods dir.
  return scan_impl(knowledge, game_id,
                   resolve_game_mods_dir(game_id, game_install_dir, knowledge,
                                         override_mods_dir.string()),
                   ignore_symlink_targets);
}

std::vector<ScannedMod>
ModScanner::scan_dir(const GameKnowledge &knowledge, const std::string &game_id,
                     const std::filesystem::path &mods_dir,
                     const std::vector<std::filesystem::path> &ignore_symlink_targets) {

  return scan_impl(knowledge, game_id, mods_dir, ignore_symlink_targets);
}

std::vector<ScannedMod> ModScanner::scan_folder(
    const GameKnowledge &knowledge, const std::string &game_id,
    const std::filesystem::path &mods_dir, const std::string &folder_name,
    const std::vector<std::filesystem::path> &ignore_symlink_targets) {

  if (folder_name.empty())
    return {};
  auto cfg = make_scan_config(knowledge, game_id);
  auto mod = scan_entry(mods_dir / folder_name, cfg, ignore_symlink_targets);
  if (!mod)
    return {};
  return {std::move(*mod)};
}

bool ModScanner::mod_enabled_on_disk(const GameKnowledge &knowledge,
                                     const std::string &game_id,
                                     const std::filesystem::path &mod_folder) {
  const auto disable_file = disable_mechanism_for(knowledge, game_id);
  if (disable_file.empty())
    return true;
  std::error_code ec;
  return !std::filesystem::exists(mod_folder / disable_file, ec);
}

bool ModScanner::disable_mod(const GameKnowledge &knowledge, const std::string &game_id,
                             const std::filesystem::path &mod_folder,
                             std::string *error) {
  auto disable_file   = disable_mechanism_for(knowledge, game_id);
  const auto sentinel = mod_folder / disable_file;

  std::error_code ec;
  // A marker can already exist when a deferred queue is flushed. Never
  // truncate an existing target (including one reached through a symlink).
  const auto status = std::filesystem::symlink_status(sentinel, ec);
  if (std::filesystem::is_regular_file(status))
    return true;
  if (status.type() != std::filesystem::file_type::not_found) {
    if (error)
      *error = "cannot safely write marker " + sentinel.string() +
               (ec ? ": " + ec.message() : "");
    return false;
  }
  ec.clear();
  if (create_empty_file(sentinel, ec))
    return true;
  if (error) {
    *error = "could not write " + disable_file + " into " + sentinel.string() + ": " +
             ec.message();
  }
  return false;
}

bool ModScanner::enable_mod(const GameKnowledge &knowledge, const std::string &game_id,
                            const std::filesystem::path &mod_folder,
                            std::string *error) {
  auto disable_file   = disable_mechanism_for(knowledge, game_id);
  const auto sentinel = mod_folder / disable_file;

  std::error_code ec;
  const auto status = std::filesystem::symlink_status(sentinel, ec);
  if (status.type() == std::filesystem::file_type::not_found)
    return false;
  if (!std::filesystem::is_regular_file(status)) {
    if (error)
      *error = "cannot safely remove marker " + sentinel.string() +
               (ec ? ": " + ec.message() : "");
    return false;
  }
  if (std::filesystem::remove(sentinel, ec))
    return true;
  if (ec) {
    // remove() reporting false with an error is a refusal (permissions, a
    // directory in the way, a read-only mount) - a real failure to report.
    if (error)
      *error = "could not remove " + disable_file + " from " + sentinel.string() +
               ": " + ec.message();
  }
  // No error and no removal: the sentinel was already absent, which is the
  // state the toggle asked for, not a failure. `error` stays empty.
  return false;
}

bool ModScanner::set_priority(const GameKnowledge &knowledge,
                              const std::string &game_id,
                              const std::filesystem::path &mod_folder, int priority) {
  auto metadata_file = knowledge.get(game_id, "metadata_file", "meta.ini");
  auto name_tag      = knowledge.get(game_id, "metadata_name_tag", "name");
  auto prefix_re_str = knowledge.get(game_id, "priority_prefix_re", "");
  auto format_str    = knowledge.get(game_id, "priority_format", "%03d ");

  if (metadata_file.empty() || name_tag.empty())
    return false;

  auto metadata_path = mod_folder / metadata_file;
  auto content       = read_file_text(metadata_path);
  if (content.empty())
    return false;

  auto old_name = xml_find_tag(content, name_tag);
  if (old_name.empty())
    return false;

  // Strip existing prefix
  std::string clean_name = old_name;
  if (!prefix_re_str.empty()) {
    try {
      const auto &compiled =
          compiled_hook(game_id, "priority_prefix_re", prefix_re_str);
      if (!compiled)
        return false;
      const auto &prefix_re = *compiled;
      clean_name = std::regex_replace(old_name, prefix_re, "");
    } catch (const std::regex_error &) {
      return false;
    }
  }

  // Trim whitespace
  auto first = clean_name.find_first_not_of(" \t");
  if (first != std::string::npos) {
    clean_name = clean_name.substr(first);
  }

  // Build new name with prefix
  char buf[64];
  std::snprintf(buf, sizeof(buf), format_str.c_str(), priority);
  std::string new_name = std::string(buf) + clean_name;

  // Replace tag content
  auto open_tag  = "<" + name_tag + ">";
  auto close_tag = "</" + name_tag + ">";
  auto open_pos  = content.find(open_tag);
  auto close_pos = content.find(close_tag);
  if (open_pos == std::string::npos || close_pos == std::string::npos ||
      close_pos < open_pos + open_tag.size())
    return false;

  content.replace(open_pos, close_pos + close_tag.size() - open_pos,
                  open_tag + new_name + close_tag);

  return profile::safe_write_file(metadata_path, content);
}

bool ModScanner::mark_validated(const std::filesystem::path &mod_folder) {
  // MO2's markValidated: persist [General] validated=true in the mod folder's
  // own meta.ini (creating the file if the folder had none). The scanner
  // reads the same key back, so the invalid/no-metadata flags stay cleared.
  auto ini_path = mod_folder / "meta.ini";
  engine::ModMeta meta;
  std::error_code ec;
  if (!std::filesystem::is_directory(mod_folder, ec))
    return false;
  const bool exists = std::filesystem::exists(ini_path, ec);
  if (ec)
    return false;
  if (exists) {
    auto content = read_file_text(ini_path);
    if (content.empty() || !meta.parse(content) || meta.sections().empty())
      return false;
  }
  meta.set("General", "validated", "true");
  return meta.save_file(ini_path);
}

std::vector<std::string>
ModScanner::prune_orphaned_empty_mods(const std::vector<ScannedMod> &scanned,
                                      const std::filesystem::path &mods_dir,
                                      const std::filesystem::path &instance_root,
                                      const std::filesystem::path &external_mods_dir) {
  std::vector<std::string> pruned;
  if (instance_root.empty() || mods_dir.empty())
    return pruned;

  // Proof-of-prior-existence gate: without a readable tracker no folder may
  // be deleted. A missing mod_state.json loads as empty state (no entries);
  // the seeding below then records every currently-healthy mod, so pruning
  // takes effect from the scan after a mod's content disappears.
  // NOTE: the existence check below must use the const entry() overload
  // (pointer, null when absent) - the mutable overload creates on access.
  ModStateTracker tracker(instance_root);
  if (!tracker.load()) {
    Logger::instance().warn(
        "ModScanner: mod_state.json unreadable, skipping empty-mod prune");
    return pruned;
  }
  const ModStateTracker &tracked = tracker;

  // Seed proof-of-prior-existence (Workspace-5jk3 follow-up): nothing in
  // production ever called record_install, so mod_state.json stayed empty
  // and the gate below made pruning a permanent no-op. Every scanned mod
  // that currently HAS content proves it existed - ensure a tracker entry
  // (get-or-create, no install_order bump) so a later scan can prune it
  // if its content is wiped externally. Empty folders are never seeded,
  // so a user-created shell still has no entry and still survives.
  bool tracker_dirty = false;
  for (const auto &mod : scanned) {
    if (mod.content_unknown || mod.is_empty || mod.is_separator ||
        mod.is_overwrite || mod.is_game_native)
      continue;
    if (tracked.entry(mod.folder_name) != nullptr)
      continue;
    // get-or-create: the new default entry is the proof-of-existence.
    (void)tracker.entry(mod.folder_name);
    tracker_dirty = true;
  }

  for (const auto &mod : scanned) {
    if (mod.content_unknown || !mod.is_empty || mod.is_separator ||
        mod.is_overwrite || mod.is_game_native || mod.is_mirrored)
      continue;
    // Mirror backups (Workspace-0pi5) are NEVER pruned: an empty mirrored
    // folder is either a source whose content was removed externally (the
    // backup is the user's fallback) or the backup itself. The [Mirror]
    // marker in its meta.ini exempts it unconditionally - read live so a
    // hand-built scan row cannot bypass the exemption either.
    const auto folder = mods_dir / mod.folder_name;
    const auto meta_path = folder / "meta.ini";
    std::error_code ec;
    engine::ModMeta meta;
    if (std::filesystem::exists(meta_path, ec)) {
      const auto text = read_scan_metadata(meta_path);
      if (text.empty() && std::filesystem::file_size(meta_path, ec) != 0)
        continue;
      if (!meta.parse(text) || meta.is_mirrored())
        continue;
    } else if (ec) {
      continue;
    }
    // Legacy-ghost rule (Workspace-5jk3 follow-up): an untracked folder
    // whose meta.ini proves GMM installed it (a [GameModManager] section
    // a user-created shell never has - while same-scan MO2-import
    // enrichment stamps imported_from_mo2=true and stays exempt) is
    // pruned when the caller-supplied external source dir no longer
    // holds the folder (Isaac: Steam unsubscribed). The tracker was
    // never seeded in production before, so pre-existing ghosts have no
    // entry; without an external dir the tracker entry stays the only
    // proof.
    bool source_gone = false;
    if (!external_mods_dir.empty() && external_mods_dir != mods_dir &&
        meta.has_section("GameModManager") &&
        meta.get("GameModManager", "imported_from_mo2") != "true") {
      const auto source = external_mods_dir / mod.folder_name;
      source_gone = !std::filesystem::exists(source, ec) && !ec;
    }
    // Only real instance folders are eligible: external-only mods (Isaac
    // game_dir/mods/) and synthesized game-native rows have no folder here.
    // Steam owns the external dir - it is never touched.
    const auto status = std::filesystem::symlink_status(folder, ec);
    if (ec || !std::filesystem::is_directory(status))
      continue;
    // The tracker entry proves the mod really existed (installed or
    // snapshotted). An empty folder with no entry is a user-created shell
    // and must survive - unless it is a legacy ghost whose external
    // source is gone (rule above).
    if (tracked.entry(mod.folder_name) == nullptr && !source_gone)
      continue;
    // The row may be stale or describe an external folder of the same name.
    if (inspect_content(folder) != FolderContent::Empty)
      continue;
    // Workspace-f4f7: pruned folders go to the platform trash bin
    // (recoverable) via remove_path - never permanently deleted.
    if (!remove_path(folder)) {
      Logger::instance().warn("ModScanner: failed to move orphaned empty "
                              "mod '" +
                              mod.folder_name + "' to trash; keeping it");
      continue;
    }
    tracker.remove(mod.folder_name);
    pruned.push_back(mod.folder_name);
    Logger::instance().info("ModScanner: pruned orphaned empty mod '" +
                            mod.folder_name +
                            "' to trash (content removed externally)");
  }

  if ((!pruned.empty() || tracker_dirty) && !tracker.save())
    Logger::instance().warn(
        "ModScanner: failed to save mod_state.json after empty-mod prune");
  return pruned;
}

}  // namespace engine
