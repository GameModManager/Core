#include "engine/game/esp/plugin_database.h"

#include "engine/instance/instance.h"
#include "engine/game/detect/mod_scanner.h"
#include "engine/log/logger.h"
#include "engine/util/fs_utils.h"
#include "engine/vfs/path_resolver.h"
#include "engine/game/esp/esp_header.h"
#include "engine/game/registry/game_features/game_feature_registry.h"
#include "engine/game/registry/game_knowledge.h"
#include "engine/mod/meta/mod_meta.h"
#include "engine/mod/meta/priority_store.h"
#include "engine/index/conflict_engine.h"
#include "engine/profile/profile.h"
#include "engine/profile/safe_write_file.h"
#include "engine/profile/profile_creation.h"
#include "platform/platform.h"

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <fstream>
#include <set>
#include <sstream>

namespace engine::PluginDb {

std::string reconcile_mod_sentinel(const GameKnowledge &knowledge,
                                   const std::string &game_id,
                                   const std::filesystem::path &folder, bool enabled) {
  namespace fs = std::filesystem;
  const fs::path marker = disable_mechanism_for(knowledge, game_id);
  if (marker.empty() || marker.has_parent_path() || marker == "." || marker == "..")
    return "Invalid disable marker";
  std::error_code ec;
  if (!folder.is_absolute() || !fs::is_directory(folder, ec))
    return "Cannot access mod directory " + folder.string();
  const auto path = folder / marker;
  const auto status = fs::symlink_status(path, ec);
  const bool absent = status.type() == fs::file_type::not_found;
  if (!absent && !fs::is_regular_file(status))
    return "Cannot safely update " + path.string();
  if (absent == enabled)
    return {};
  if (fs::is_symlink(folder, ec) || ec)
    return "Cannot safely update mod directory " + folder.string();

  std::string reason;
  if (enabled)
    (void)ModScanner::enable_mod(knowledge, game_id, folder, &reason);
  else
    (void)ModScanner::disable_mod(knowledge, game_id, folder, &reason);
  if (!reason.empty())
    return reason;
  const bool exists = fs::exists(path, ec);
  if (ec || exists == enabled)
    return "Cannot verify " + path.string();
  return {};
}

bool default_profile_trusts_disk(const GameKnowledge &knowledge,
                                 const std::string &game_id,
                                 const std::string &profile_name) {
  return profile_name == Database::kDefaultProfile &&
         game_native_disable_for(knowledge, game_id);
}

std::optional<bool> read_mod_sentinel_enabled(const GameKnowledge &knowledge,
                                              const std::string &game_id,
                                              const std::filesystem::path &folder) {
  namespace fs = std::filesystem;
  const fs::path marker = disable_mechanism_for(knowledge, game_id);
  if (marker.empty() || marker.has_parent_path() || marker == "." || marker == "..")
    return std::nullopt;
  std::error_code ec;
  if (!folder.is_absolute() || !fs::is_directory(folder, ec))
    return std::nullopt;
  const auto status = fs::symlink_status(folder / marker, ec);
  if (status.type() == fs::file_type::not_found)
    return true;
  if (ec)
    return std::nullopt;
  return false;
}

namespace {

  std::string to_lower(std::string s) {
    std::transform(s.begin(), s.end(), s.begin(), [](unsigned char c) {
      return static_cast<char>(std::tolower(c));
    });
    return s;
  }

  std::string trim(std::string s) {
    const auto not_space = [](unsigned char c) {
      return !std::isspace(c);
    };
    s.erase(s.begin(), std::find_if(s.begin(), s.end(), not_space));
    s.erase(std::find_if(s.rbegin(), s.rend(), not_space).base(), s.end());
    return s;
  }

  std::vector<std::string> split_csv(const std::string &s) {
    std::vector<std::string> out;
    std::stringstream ss(s);
    std::string tok;
    while (std::getline(ss, tok, ',')) {
      tok = trim(tok);
      if (!tok.empty())
        out.push_back(tok);
    }
    return out;
  }

  std::string hex2(uint32_t v) {
    char buf[8];
    std::snprintf(buf, sizeof buf, "%02X", static_cast<unsigned>(v & 0xFF));
    return buf;
  }

  bool is_archive_file(const std::string &lower_name) {
    return lower_name.size() >= 4 &&
           (lower_name.compare(lower_name.size() - 4, 4, ".bsa") == 0 ||
            lower_name.compare(lower_name.size() - 4, 4, ".ba2") == 0);
  }

  void strip_cr(std::string &s) {
    if (!s.empty() && s.back() == '\r')
      s.pop_back();
  }

  // MO2-parity same-origin asset detection (PluginList, pluginlist.cpp:241-280):
  // a plugin loads <basename>.ini and any .bsa/.ba2 whose name starts with its
  // base name (catches "SkyUI - Textures.bsa" / "- Voices.bsa" conventions).
  // The .ini is folder-scoped (the plugin's own folder); archives are matched
  // against every archive in the virtual Data view (game Data + all enabled mod
  // folders), like MO2's basename-prefix scan over the whole data dir.
  void scan_plugin_assets(GamePlugin &p,
                          const std::vector<std::string> &archive_candidates) {
    const std::string base = to_lower(p.full_path.stem().string());
    if (base.empty())
      return;

    std::error_code ec;
    const auto parent = p.full_path.parent_path();
    if (std::filesystem::is_directory(parent, ec)) {
      for (const auto &entry : std::filesystem::directory_iterator(parent, ec)) {
        if (!entry.is_regular_file(ec))
          continue;
        if (to_lower(entry.path().filename().string()) == base + ".ini") {
          p.has_ini = true;
          break;
        }
      }
    }

    for (const auto &file : archive_candidates) {
      if (to_lower(file).compare(0, base.size(), base) == 0) {
        p.archives.push_back(file);
      }
    }
    std::sort(p.archives.begin(), p.archives.end());
  }

}  // namespace

DiscoverySettings discovery_settings(const GameKnowledge &knowledge,
                                     const std::string &game_id, bool force_core) {
  return {disable_mechanism_for(knowledge, game_id),
          native_plugins_csv(knowledge, game_id), force_core,
          creation_club_file_for(knowledge, game_id)};
}

bool Database::discover(const std::filesystem::path &game_dir,
                        const std::filesystem::path &mods_dir,
                        const DiscoverySettings &settings) {
  const bool complete = refresh(game_dir, mods_dir, settings.disable_mechanism,
                                settings.game_native, settings.force_core_files);
  load_creation_club(game_dir, settings.creation_club_file);
  sort_load_order();
  return complete;
}

bool Database::refresh(const std::filesystem::path &game_dir,
                       const std::filesystem::path &mods_dir,
                       const std::string &disable_mechanism,
                       const std::string &game_native_plugins, bool force_core_files) {
  plugins_.clear();
  by_name_.clear();
  native_order_.clear();
  force_core_files_ = force_core_files;

  std::set<std::string> native_ci_set;
  for (const auto &tok : split_csv(game_native_plugins)) {
    native_order_.push_back(tok);
    native_ci_set.insert(to_lower(tok));
  }

  std::error_code ec;
  // Keep the partial view for interactive callers, but never publish it
  // as the launch order if a source directory could not be enumerated.
  bool discovered = true;
  const auto entries = [&](const std::filesystem::path &dir) {
    std::filesystem::directory_iterator it(dir, ec);
    if (ec)
      discovered = false;
    return it;
  };
  const auto is_plugin = [&](const std::filesystem::directory_entry &entry) {
    if (!is_plugin_file(entry.path()))
      return false;
    const bool regular = entry.is_regular_file(ec);
    if (ec)
      discovered = false;
    return regular;
  };
  // Game Data files that are NOT shadowed by a mod. Mod files win the name
  // conflict (they are what the virtual Data serves).
  std::map<std::string, std::filesystem::path> game_data_files;
  {
    // Resolve the Data directory through PathResolver so a re-cased on-disk
    // layout (e.g. "data/" or "DATA/") still yields the game's plugins
    // instead of producing an empty plugin database.
    engine::vfs::PathResolver resolver(game_dir);
    auto data_gf = resolver.resolve("Data", ec);
    if (ec)
      discovered = false;
    if (!data_gf) {
      // The resolver can also miss Data when the root cannot be read.
      for (const auto &entry : entries(game_dir))
        if (to_lower(entry.path().filename().string()) == "data")
          discovered = false;
    }
    if (data_gf) {
      for (const auto &entry : entries(data_gf->absolute())) {
        if (is_plugin(entry)) {
          game_data_files[entry.path().filename().string()] = entry.path();
        }
      }
    }
  }

  // Mod plugins, resolved by active order and folder name so the
  // highest-priority mod wins a name conflict.
  struct ModFolder {
    std::string name;
    int priority = -1;
  };
  std::vector<ModFolder> folders;
  const auto active = profile::ActiveModOrder::for_directory(mods_dir);
  const auto stored_priorities = PriorityStore::load(mods_dir);
  if (std::filesystem::is_directory(mods_dir, ec)) {
    for (const auto &entry : entries(mods_dir)) {
      const std::string folder = entry.path().filename().string();
      if (folder == "Overwrite" || folder == "MERGED" || folder == ".merged")
        continue;
      if (!entry.is_directory(ec)) {
        if (ec)
          discovered = false;
        continue;
      }
      if (active) {
        const auto rank = active->enabled.find(folder);
        if (rank != active->enabled.end())
          folders.push_back({folder, rank->second});
        continue;
      }
      if (!disable_mechanism.empty()) {
        // The scanner treats any directory entry, even a dangling link,
        // as a disable sentinel. Only confirmed absence enables the mod.
        const auto marker =
            std::filesystem::symlink_status(entry.path() / disable_mechanism, ec);
        if ((ec && ec != std::errc::no_such_file_or_directory) ||
            !std::filesystem::status_known(marker)) {
          discovered = false;
          continue;
        }
        if (marker.type() != std::filesystem::file_type::not_found)
          continue;
      }
      int priority = -1;
      if (!mods_dir.empty())
        priority = stored_priorities.get(folder, ModMeta::load(mods_dir, folder).priority());
      folders.push_back({folder, priority});
    }
  } else if (!mods_dir.empty()) {
    // A dangling link is a configured source, not a missing first-run folder.
    if (ec != std::errc::no_such_file_or_directory ||
        std::filesystem::symlink_status(mods_dir, ec).type() !=
            std::filesystem::file_type::not_found)
      discovered = false;
  }
  // The map below overwrites earlier providers, so visit the winner last.
  std::sort(folders.begin(), folders.end(), [&](const ModFolder &a, const ModFolder &b) {
    return conflict_priority_wins(b.priority, b.name, a.priority, a.name,
                                  active && active->reversed);
  });

  std::map<std::string, GamePlugin> mod_plugins;
  for (const auto &folder : folders) {
    for (const auto &entry : entries(mods_dir / folder.name)) {
      if (!is_plugin(entry))
        continue;
      GamePlugin p;
      p.name              = entry.path().filename().string();
      p.owner_mod         = folder.name;
      p.full_path         = entry.path();
      p.mod_priority      = folder.priority;
      mod_plugins[p.name] = std::move(p);  // later = higher priority -> wins
    }
  }

  std::set<std::string> mod_ci_names;
  for (const auto &[name, plugin] : mod_plugins)
    mod_ci_names.insert(to_lower(name));
  for (auto &[name, plugin] : mod_plugins) {
    game_data_files.erase(name);
    plugins_.push_back(std::move(plugin));
  }
  for (auto &[name, path] : game_data_files) {
    if (mod_ci_names.count(to_lower(name)) != 0)
      continue;
    GamePlugin p;
    p.name      = name;
    p.full_path = path;
    plugins_.push_back(std::move(p));
  }

  // Game-native detection is case-insensitive: on-disk filenames can be
  // re-cased (e.g. "skyrim.esm") while the declared list keeps its canonical
  // case. A renamed native must keep its force-loaded band membership, or it
  // silently becomes a draggable user plugin.
  for (auto &p : plugins_) {
    p.is_game_native = native_ci_set.count(to_lower(p.name)) != 0;
    if (p.is_game_native && force_core_files_)
      p.force_loaded = true;
  }

  // Creation Club content is identified by its "cc" filename prefix
  // (independent of Skyrim.ccc): it is always force-loaded and pinned above
  // user plugins. A user plugin named cc*.esp is treated as CC by design.
  for (auto &p : plugins_) {
    if (to_lower(p.name).rfind("cc", 0) == 0) {
      p.is_cc = true;
      if (force_core_files_)
        p.force_loaded = true;
    }
  }

  parse_headers();
  // Archive candidates for the whole virtual Data view (MO2 parity): every
  // top-level .bsa/.ba2 in game Data plus every enabled mod folder. Disabled
  // mod folders contribute nothing (they are skipped above, like plugins).
  std::vector<std::string> archive_candidates;
  {
    engine::vfs::PathResolver resolver(game_dir);
    auto data_gf = resolver.resolve("Data");
    if (data_gf && data_gf->exists()) {
      for (const auto &entry :
           std::filesystem::directory_iterator(data_gf->absolute(), ec)) {
        if (!entry.is_regular_file(ec))
          continue;
        const std::string file = entry.path().filename().string();
        if (is_archive_file(to_lower(file)))
          archive_candidates.push_back(file);
      }
    }
    if (!mods_dir.empty()) {
      for (const auto &folder : folders) {
        for (const auto &entry :
             std::filesystem::directory_iterator(mods_dir / folder.name, ec)) {
          if (!entry.is_regular_file(ec))
            continue;
          const std::string file = entry.path().filename().string();
          if (is_archive_file(to_lower(file)))
            archive_candidates.push_back(file);
        }
      }
    }
    std::sort(archive_candidates.begin(), archive_candidates.end());
    archive_candidates.erase(
        std::unique(archive_candidates.begin(), archive_candidates.end()),
        archive_candidates.end());
  }
  for (auto &p : plugins_)
    scan_plugin_assets(p, archive_candidates);
  rebuild_index();
  // Re-attach the last LOOT run's findings: the rows above were rebuilt from
  // disk (MO2 PluginList::refresh never touches m_AdditionalInfo either).
  apply_loot_reports();
  return discovered;
}

void Database::rebuild_index() {
  by_name_.clear();
  by_name_ci_.clear();
  for (size_t i = 0; i < plugins_.size(); ++i) {
    by_name_[plugins_[i].name]              = i;
    by_name_ci_[to_lower(plugins_[i].name)] = i;
  }
}

void Database::load_creation_club(const std::filesystem::path &game_dir,
                                  const std::string &ccc_filename) {
  ccc_order_.clear();

  std::error_code ec;
  std::vector<std::filesystem::path> candidates;
  engine::vfs::PathResolver resolver(game_dir);
  if (std::filesystem::is_directory(game_dir, ec)) {
    const auto root_ccc = resolve_regular_file_ci(game_dir, ccc_filename);
    if (!root_ccc.empty())
      candidates.push_back(root_ccc);
  }
  // Resolve the Data directory through PathResolver so a re-cased on-disk
  // layout (e.g. "data/" or "DATA/") still finds the creation-club file.
  auto data_gf = resolver.resolve("Data");
  if (data_gf && data_gf->exists() &&
      std::filesystem::is_directory(data_gf->absolute(), ec)) {
    const auto data_ccc = resolve_regular_file_ci(data_gf->absolute(), ccc_filename);
    if (!data_ccc.empty())
      candidates.push_back(data_ccc);
  }
  if (candidates.empty())
    return;

  for (const auto &ccc : candidates) {
    std::ifstream in(ccc);
    std::string line;
    while (std::getline(in, line)) {
      strip_cr(line);
      line = trim(line);
      if (line.empty())
        continue;
      ccc_order_.push_back(line);
    }
    if (!ccc_order_.empty())
      break;
  }

  for (auto &p : plugins_) {
    const std::string lower = to_lower(p.name);
    const bool in_ccc       = std::any_of(ccc_order_.begin(), ccc_order_.end(),
                                          [&lower](const std::string &c) {
                                      return to_lower(c) == lower;
                                          });
    if (in_ccc) {
      p.is_cc = true;
      if (force_core_files_)
        p.force_loaded = true;
    }
  }
}

void Database::parse_headers() {
  for (auto &p : plugins_) {
    const auto hdr = read_esp_header(p.full_path);
    if (hdr.valid) {
      p.is_master_flagged = hdr.is_master;
      p.is_light_flagged  = hdr.is_light;
      p.is_medium_flagged = hdr.is_medium;
      p.masters           = hdr.masters;
      p.form_version      = hdr.form_version;
      p.header_version    = hdr.header_version;
      p.has_no_records    = hdr.num_records == 0;
      p.author            = std::move(hdr.author);
      p.description       = std::move(hdr.description);
    }
    // Extension fallbacks for games whose files don't carry the flags.
    const std::string ext = to_lower(p.full_path.extension().string());
    if (ext == ".esm") {
      p.has_master_ext = true;
    } else if (ext == ".esl") {
      p.has_master_ext = true;
      p.has_light_ext  = true;
    } else if (ext == ".esh") {
      p.is_medium_flagged = true;
    }
  }
}

void Database::sort_load_order() {
  if (plugins_.empty())
    return;

  const size_t n = plugins_.size();
  std::vector<bool> taken(n, false);
  std::vector<size_t> ordered;

  const auto append = [&](size_t idx) {
    if (taken[idx])
      return;
    ordered.push_back(idx);
    taken[idx] = true;
  };

  // 1. Game-native plugins: declared order first, then any natives not declared.
  for (const auto &name : native_order_) {
    const auto it = by_name_ci_.find(to_lower(name));
    if (it != by_name_ci_.end())
      append(it->second);
  }
  for (size_t i = 0; i < n; ++i)
    if (plugins_[i].is_game_native)
      append(i);

  // 2. Creation Club plugins: ccc file order, then any CC not listed.
  for (const auto &name : ccc_order_) {
    const auto it = by_name_ci_.find(to_lower(name));
    if (it != by_name_ci_.end())
      append(it->second);
  }
  for (size_t i = 0; i < n; ++i)
    if (plugins_[i].is_cc && !taken[i])
      append(i);

  // 3. Mod plugins: topological sort by masters; ties broken by
  //    (mod_priority, name). Dependency cycles are appended in stable order.
  std::set<size_t> mod_indices;
  for (size_t i = 0; i < n; ++i) {
    if (plugins_[i].is_game_native || plugins_[i].is_cc)
      continue;
    mod_indices.insert(i);
  }

  const auto cmp = [&](size_t a, size_t b) {
    // Higher mod priority = more dominant = loads earlier.
    if (plugins_[a].mod_priority != plugins_[b].mod_priority)
      return plugins_[a].mod_priority > plugins_[b].mod_priority;
    return plugins_[a].name < plugins_[b].name;
  };

  std::map<std::string, std::vector<size_t>> dependents;
  std::map<std::string, size_t> indegree;
  for (size_t i : mod_indices) {
    size_t deg = 0;
    for (const auto &master : plugins_[i].masters) {
      const auto it = by_name_ci_.find(to_lower(master));
      if (it != by_name_ci_.end() && mod_indices.count(it->second) != 0) {
        dependents[to_lower(master)].push_back(i);
        ++deg;
      }
    }
    indegree[to_lower(plugins_[i].name)] = deg;
  }

  std::set<size_t, decltype(cmp)> ready(cmp);
  for (size_t i : mod_indices)
    if (indegree[to_lower(plugins_[i].name)] == 0)
      ready.insert(i);

  std::vector<size_t> result;
  while (!ready.empty()) {
    const size_t cur = *ready.begin();
    ready.erase(ready.begin());
    result.push_back(cur);
    for (size_t dep : dependents[to_lower(plugins_[cur].name)]) {
      if (--indegree[to_lower(plugins_[dep].name)] == 0)
        ready.insert(dep);
    }
  }
  std::set<size_t, decltype(cmp)> rest(cmp);
  for (size_t i : mod_indices)
    if (indegree[to_lower(plugins_[i].name)] > 0)
      rest.insert(i);
  for (size_t i : rest)
    result.push_back(i);
  for (size_t i : result)
    append(i);

  std::vector<GamePlugin> reordered;
  reordered.reserve(ordered.size());
  for (size_t i : ordered)
    reordered.push_back(plugins_[i]);
  plugins_ = std::move(reordered);
  rebuild_index();

  for (size_t i = 0; i < plugins_.size(); ++i)
    plugins_[i].priority = static_cast<int>(i);

  // A fresh topological sort must never move a pinned plugin - re-insert
  // every locked plugin at its locked priority.
  apply_locked_order();

  set_missing_masters();
}

bool Database::reassert_band() {
  const size_t n = plugins_.size();
  if (n == 0)
    return false;

  std::vector<bool> taken(n, false);
  std::vector<size_t> ordered;
  const auto append = [&](size_t idx) {
    if (taken[idx])
      return;
    ordered.push_back(idx);
    taken[idx] = true;
  };

  // Fixed band: declared natives (CI, so a re-cased file keeps its declared
  // slot), then any remaining natives; then declared CC, then remaining CC.
  // Everything else keeps its current (user/LOOT) relative order.
  for (const auto &name : native_order_) {
    const auto it = by_name_ci_.find(to_lower(name));
    if (it != by_name_ci_.end())
      append(it->second);
  }
  for (size_t i = 0; i < n; ++i)
    if (plugins_[i].is_game_native)
      append(i);
  for (const auto &name : ccc_order_) {
    const auto it = by_name_ci_.find(to_lower(name));
    if (it != by_name_ci_.end())
      append(it->second);
  }
  for (size_t i = 0; i < n; ++i)
    if (plugins_[i].is_cc && !taken[i])
      append(i);
  for (size_t i = 0; i < n; ++i)
    if (!taken[i])
      append(i);

  bool repaired = false;
  for (size_t i = 0; i < n; ++i) {
    if (ordered[i] != i) {
      repaired = true;
      break;
    }
  }
  if (!repaired)
    return false;

  std::vector<GamePlugin> reordered;
  reordered.reserve(ordered.size());
  for (size_t i : ordered)
    reordered.push_back(plugins_[i]);
  plugins_ = std::move(reordered);
  rebuild_index();
  for (size_t i = 0; i < plugins_.size(); ++i)
    plugins_[i].priority = static_cast<int>(i);
  return true;
}

bool Database::apply_load_order(const std::vector<std::string> &order,
                                std::string *error) {
  const size_t n = plugins_.size();
  if (n == 0)
    return true;

  // Resolve the requested order against the current list (case-insensitive,
  // like master lookups). Any name that matches no plugin aborts the whole
  // apply with an error - a partial reorder would corrupt the profile.
  std::vector<bool> taken(n, false);
  std::vector<size_t> user_order;
  user_order.reserve(order.size());
  const auto append = [&](size_t idx) {
    if (taken[idx])
      return;
    user_order.push_back(idx);
    taken[idx] = true;
  };
  for (const auto &name : order) {
    const auto it = by_name_ci_.find(to_lower(name));
    if (it == by_name_ci_.end()) {
      if (error)
        *error = "Unknown plugin: " + name;
      return false;
    }
    append(it->second);
  }
  // Plugins the sort didn't mention keep their current relative order,
  // appended after the sorted ones.
  for (size_t i = 0; i < n; ++i)
    if (!taken[i])
      append(i);

  // Fixed band first (game-native: declared order then the rest; CC: ccc
  // order then the rest), then the user band in the applied order.
  std::vector<bool> done(n, false);
  std::vector<size_t> ordered;
  ordered.reserve(n);
  const auto emit = [&](size_t idx) {
    if (done[idx])
      return;
    ordered.push_back(idx);
    done[idx] = true;
  };
  for (const auto &name : native_order_) {
    const auto it = by_name_ci_.find(to_lower(name));
    if (it != by_name_ci_.end())
      emit(it->second);
  }
  for (size_t i = 0; i < n; ++i)
    if (plugins_[i].is_game_native)
      emit(i);
  for (const auto &name : ccc_order_) {
    const auto it = by_name_ci_.find(to_lower(name));
    if (it != by_name_ci_.end())
      emit(it->second);
  }
  for (size_t i = 0; i < n; ++i)
    if (plugins_[i].is_cc && !done[i])
      emit(i);
  for (size_t idx : user_order)
    emit(idx);

  std::vector<GamePlugin> reordered;
  reordered.reserve(ordered.size());
  for (size_t idx : ordered)
    reordered.push_back(plugins_[idx]);
  plugins_ = std::move(reordered);
  rebuild_index();
  for (size_t i = 0; i < plugins_.size(); ++i)
    plugins_[i].priority = static_cast<int>(i);

  // Locked plugins are re-pinned at their locked priorities (an auto-sort
  // must never move them), then the fixed band is re-asserted and mod
  // indexes regenerated.
  apply_locked_order();
  set_missing_masters();
  generate_mod_indexes();
  return true;
}

void Database::set_all_enabled() {
  // First run (no persisted profile): load everything whose masters are
  // present. A plugin whose required master is absent - not installed at all
  // - stays disabled: the game could not load it anyway, and enabling it
  // would only advertise a broken load order (MO2 parity: a missing master
  // blocks the dependent plugin). Natives/CC have no masters or only
  // game-native ones, so the fixed band is unaffected.
  for (auto &p : plugins_) {
    bool masters_present = true;
    for (const auto &master : p.masters) {
      if (by_name_ci_.find(to_lower(master)) == by_name_ci_.end()) {
        masters_present = false;
        break;
      }
    }
    p.enabled = masters_present;
  }
}

bool Database::set_all_user_enabled(bool enabled) {
  bool changed = false;
  for (auto &p : plugins_) {
    if (p.force_loaded)
      continue;
    // The same guard set_enabled() applies: a plugin whose master is not in
    // the list at all could not be loaded by the game, so enabling it would
    // only advertise a broken load order. Disable-all has no such guard -
    // MO2's Disable all turns every row off regardless of dependents, which
    // is the point of it.
    if (enabled) {
      bool masters_present = true;
      for (const auto &master : p.masters) {
        if (by_name_ci_.find(to_lower(master)) == by_name_ci_.end()) {
          masters_present = false;
          break;
        }
      }
      if (!masters_present)
        continue;
    }
    if (p.enabled == enabled)
      continue;
    p.enabled = enabled;
    changed   = true;
  }
  if (changed) {
    // Indexes are derived from the enabled set, so they have to be rebuilt -
    // the same order the load path applies after set_enabled().
    apply_locked_order();
    set_missing_masters();
    generate_mod_indexes();
  }
  return changed;
}

void Database::set_missing_masters() {
  // Pass 1 (absent-only): a master that is not in the list at all. Feeds the
  // missing_master flag (enable-blocking).
  for (auto &p : plugins_) {
    p.missing_master = false;
    p.missing_masters.clear();
    for (const auto &master : p.masters) {
      if (by_name_ci_.find(to_lower(master)) == by_name_ci_.end()) {
        p.missing_master = true;
        p.missing_masters.push_back(master);
      }
    }
  }
  // Pass 2 (MO2 testMasters parity, pluginlist.cpp:1342-1361): for ENABLED
  // plugins only, masters absent from the list OR present-but-disabled.
  // Disabled plugins are never flagged. Feeds master_unset (the tooltip's
  // "Missing Masters" line and the warning emblem).
  std::set<std::string> enabled_names;
  for (const auto &p : plugins_) {
    if (p.enabled)
      enabled_names.insert(to_lower(p.name));
  }
  for (auto &p : plugins_) {
    p.master_unset.clear();
    if (!p.enabled)
      continue;
    std::set<std::string> seen;
    for (const auto &master : p.masters) {
      const std::string lower = to_lower(master);
      if (enabled_names.find(lower) == enabled_names.end() &&
          seen.insert(lower).second) {
        p.master_unset.push_back(master);
      }
    }
    std::sort(p.master_unset.begin(), p.master_unset.end(),
              [](const std::string &a, const std::string &b) {
                return to_lower(a) < to_lower(b);
              });
  }
}

void Database::set_loot_reports(const std::map<std::string, LootReport> &reports) {
  // Case-insensitive lookup like master resolution (MO2's m_AdditionalInfo is
  // a FileNameComparator map). Stored in the side map so refresh() rebuilds
  // cannot wipe the last run's findings.
  loot_reports_.clear();
  for (const auto &[name, report] : reports)
    loot_reports_[to_lower(name)] = report;
  apply_loot_reports();
}

void Database::clear_loot_reports() {
  loot_reports_.clear();
  for (auto &p : plugins_)
    p.loot_report = LootReport{};
}

void Database::apply_loot_reports() {
  for (auto &p : plugins_) {
    const auto it = loot_reports_.find(to_lower(p.name));
    p.loot_report = it != loot_reports_.end() ? it->second : LootReport{};
  }
}

void Database::generate_mod_indexes() {
  // MO2 generatePluginIndexes parity (pluginlist.cpp:1281-1326): disabled
  // plugins get an empty index and the ordinals count only enabled plugins.
  // Medium (ESH) classifies before light (ESL), like MO2's if/else chain.
  uint32_t num_eshs = 0, num_esls = 0, num_full = 0;
  for (auto &p : plugins_) {
    if (!p.enabled) {
      p.mod_index = 0;
      p.mod_index_text.clear();
      continue;
    }
    if (p.is_medium()) {
      // "FD:00".."FC:FF" style: 2-hex high byte (253 + overflow) + 2-hex low.
      const uint32_t pos = 253 + num_eshs / 256;
      char buf[16];
      std::snprintf(buf, sizeof buf, "%02X:%02X", static_cast<unsigned>(pos),
                    static_cast<unsigned>(num_eshs % 256));
      p.mod_index      = 0xFD000000u | num_eshs;
      p.mod_index_text = buf;
      ++num_eshs;
    } else if (p.is_light()) {
      // "FE:000".."FF:FFF" style: 2-hex high (254 + overflow) + 3-hex low.
      const uint32_t pos = 254 + num_esls / 4096;
      char buf[16];
      std::snprintf(buf, sizeof buf, "%02X:%03X", static_cast<unsigned>(pos),
                    static_cast<unsigned>(num_esls % 4096));
      p.mod_index      = 0xFE000000u | num_esls;
      p.mod_index_text = buf;
      ++num_esls;
    } else {
      p.mod_index      = num_full;
      p.mod_index_text = hex2(num_full);
      ++num_full;
    }
  }
}

bool Database::set_enabled(const std::string &name, bool enabled, std::string *error) {
  const auto it = by_name_.find(name);
  if (it == by_name_.end()) {
    if (error)
      *error = "Unknown plugin: " + name;
    return false;
  }

  GamePlugin &plugin = plugins_[it->second];
  if (plugin.enabled == enabled)
    return true;

  if (enabled) {
    // Collect the transitive closure of disabled masters this enable
    // would touch, visiting every master (not just the first disabled
    // one). A plugin requiring an absent master blocks the whole enable.
    std::vector<GamePlugin *> chain;
    std::vector<bool> visited(plugins_.size(), false);
    std::vector<GamePlugin *> stack;
    stack.push_back(&plugin);
    while (!stack.empty()) {
      GamePlugin *cur = stack.back();
      stack.pop_back();
      if (cur->enabled)
        continue;
      const size_t idx = static_cast<size_t>(cur - plugins_.data());
      if (visited[idx])
        continue;
      visited[idx] = true;
      chain.push_back(cur);
      for (const auto &master : cur->masters) {
        const auto mit = by_name_ci_.find(to_lower(master));
        if (mit == by_name_ci_.end()) {
          if (error)
            *error = "Cannot enable " + cur->name + ": missing master " + master;
          return false;
        }
        stack.push_back(&plugins_[mit->second]);
      }
    }
    for (GamePlugin *p : chain)
      p->enabled = true;
    // Enable state feeds master_unset (present-but-disabled masters) and the
    // mod-index ordinals - recompute both so tooltips stay correct.
    set_missing_masters();
    generate_mod_indexes();
    return true;
  }

  // Disable.
  if (plugin.force_loaded) {
    if (error)
      *error = name + " is a core plugin and cannot be disabled";
    return false;
  }
  const std::string name_lower = to_lower(name);
  for (auto &other : plugins_) {
    if (!other.enabled || other.name == name)
      continue;
    const auto has_master = [&name_lower](const std::string &m) {
      return to_lower(m) == name_lower;
    };
    if (std::find_if(other.masters.begin(), other.masters.end(), has_master) !=
        other.masters.end()) {
      if (error)
        *error =
            "Cannot disable " + name + ": " + other.name + " requires it as a master";
      return false;
    }
  }
  plugin.enabled = false;
  set_missing_masters();
  generate_mod_indexes();
  return true;
}

std::vector<int> Database::shift_priorities(const std::vector<int> &rows, int offset) {
  std::vector<int> moved;
  if (offset == 0 || rows.empty())
    return moved;

  const int n = static_cast<int>(plugins_.size());
  // First row of the user band: one past the fixed (force-loaded) rows.
  int band_top = 0;
  while (band_top < n && plugins_[band_top].force_loaded)
    ++band_top;

  // Walk the selection in the direction that leaves each destination free: a
  // downward shift must process the bottom row first (or the row below it
  // would already have been vacated wrongly) and vice versa. MO2 sorts for
  // the same reason (pluginlist.cpp:609-613).
  std::vector<int> ordered = rows;
  std::sort(ordered.begin(), ordered.end(), [offset](int a, int b) {
    return offset > 0 ? a > b : a < b;
  });

  for (const int row : ordered) {
    if (row < 0 || row >= n)
      continue;
    if (plugins_[row].force_loaded || plugins_[row].locked)
      continue;
    int dest = row + offset;
    if (dest < band_top || dest >= n)
      continue;
    // Landing on a locked row would displace a pinned plugin.
    if (plugins_[dest].locked)
      continue;
    if (dest == row)
      continue;

    GamePlugin shifted = std::move(plugins_[row]);
    plugins_.erase(plugins_.begin() + row);
    plugins_.insert(plugins_.begin() + dest, std::move(shifted));
    moved.push_back(row);
  }

  if (moved.empty())
    return moved;

  rebuild_index();
  for (size_t i = 0; i < plugins_.size(); ++i)
    plugins_[i].priority = static_cast<int>(i);
  generate_mod_indexes();
  reassert_band();
  return moved;
}

bool Database::move_plugin(int from_row, int to_row, std::string *error) {
  const int n = static_cast<int>(plugins_.size());
  if (from_row < 0 || from_row >= n) {
    if (error)
      *error = "move_plugin: source row " + std::to_string(from_row) + " out of range";
    return false;
  }
  if (to_row < 0 || to_row >= n)
    to_row = n - 1;  // clamp to the last row

  if (plugins_[from_row].force_loaded) {
    if (error)
      *error = plugins_[from_row].name + " is a core plugin and cannot be moved";
    return false;
  }
  if (plugins_[from_row].locked) {
    if (error)
      *error = plugins_[from_row].name + " is locked and cannot be moved";
    return false;
  }

  // First row of the user band = one past the fixed (force-loaded) rows.
  int band_top = 0;
  while (band_top < n && plugins_[band_top].force_loaded)
    ++band_top;
  if (to_row < band_top)
    to_row = band_top;
  // A drop onto a locked row would displace the pinned plugin - reject it.
  if (plugins_[to_row].locked) {
    if (error)
      *error = plugins_[to_row].name + " is locked and cannot be displaced";
    return false;
  }
  if (from_row == to_row)
    return true;

  GamePlugin moved = std::move(plugins_[from_row]);
  plugins_.erase(plugins_.begin() + from_row);
  // to_row is the desired final index: after erasing from_row (which is
  // either < to_row or already equal-checked above), inserting at to_row
  // puts the plugin exactly there.
  plugins_.insert(plugins_.begin() + to_row, std::move(moved));

  rebuild_index();
  for (size_t i = 0; i < plugins_.size(); ++i)
    plugins_[i].priority = static_cast<int>(i);
  generate_mod_indexes();
  reassert_band();  // defense-in-depth: force-loaded rows always stay on top
  return true;
}

bool Database::set_locked(const std::string &name, bool lock, std::string *error) {
  const auto it = by_name_ci_.find(to_lower(name));
  if (it == by_name_ci_.end()) {
    if (error)
      *error = name + " is not in the plugin list";
    return false;
  }
  GamePlugin &p = plugins_[it->second];
  if (lock && p.force_loaded) {
    if (error)
      *error = p.name + " is a core plugin and cannot be locked";
    return false;
  }
  p.locked = lock;
  if (lock) {
    locked_order_[p.name] = p.priority;
  } else {
    locked_order_.erase(p.name);
  }
  return true;
}

bool Database::is_locked(const std::string &name) const {
  const auto it = by_name_ci_.find(to_lower(name));
  return it != by_name_ci_.end() && plugins_[it->second].locked;
}

void Database::apply_locked_order() {
  if (locked_order_.empty())
    return;

  // Locked plugins re-inserted in ascending locked priority, so earlier pins
  // claim their slots first and a later collision walks upward. Mirrors MO2
  // refreshLoadOrder (pluginlist.cpp:920).
  std::vector<std::pair<int, std::string>> locked;
  for (const auto &[name, prio] : locked_order_)
    locked.emplace_back(prio, name);
  std::sort(locked.begin(), locked.end());

  const size_t n = plugins_.size();
  std::set<std::string> placed;
  bool changed = false;

  for (const auto &[target, name] : locked) {
    const auto it = by_name_ci_.find(to_lower(name));
    if (it == by_name_ci_.end())
      continue;  // plugin not installed (pin kept)
    size_t idx = it->second;
    if (plugins_[idx].force_loaded)
      continue;

    // Clamp into the user band (never above fixed game-native + CC rows).
    size_t band_top = 0;
    while (band_top < n && plugins_[band_top].force_loaded)
      ++band_top;
    size_t dest = static_cast<size_t>(target);
    if (dest < band_top)
      dest = band_top;
    if (dest >= n)
      dest = n - 1;

    // Walk upward past core rows and rows already claimed by an earlier
    // locked plugin. A not-yet-placed locked plugin may be displaced; its
    // own entry re-pins it.
    while (dest < n &&
           (plugins_[dest].force_loaded ||
            (plugins_[dest].locked && placed.count(plugins_[dest].name) != 0))) {
      ++dest;
    }
    if (dest >= n)
      dest = n - 1;

    placed.insert(name);
    if (idx == dest)
      continue;

    GamePlugin moved = std::move(plugins_[idx]);
    plugins_.erase(plugins_.begin() + static_cast<std::ptrdiff_t>(idx));
    plugins_.insert(plugins_.begin() + static_cast<std::ptrdiff_t>(dest),
                    std::move(moved));
    changed = true;
  }

  if (changed) {
    rebuild_index();
    for (size_t i = 0; i < plugins_.size(); ++i)
      plugins_[i].priority = static_cast<int>(i);
    generate_mod_indexes();
    reassert_band();
  }
}

Database::ProfileLoad Database::load_profile_checked(
    const std::filesystem::path &profiles_dir, const std::string &profile_name,
    bool *repaired) {
  std::filesystem::path read_error;
  if (load_profile(profiles_dir, profile_name, repaired, &read_error))
    return ProfileLoad::Loaded;
  return read_error.empty() ? ProfileLoad::Missing : ProfileLoad::Error;
}

bool Database::load_profile(const std::filesystem::path &profiles_dir,
                            const std::string &profile_name, bool *repaired,
                            std::filesystem::path *read_error) {
  if (read_error)
    read_error->clear();
  if (repaired)
    *repaired = false;
  std::string error;
  const auto dir = profile::resolve_profile_directory(profiles_dir, profile_name, &error, true);
  if (dir.empty()) {
    if (read_error)
      *read_error = profiles_dir / profile_name;
    Logger::instance().error(error);
    return false;
  }

  // Read to EOF before applying any changes, including lock and order updates.
  const auto read = [&](const char *name, std::istringstream &stream, bool &present) {
    const auto path = dir / name;
    std::error_code ec;
    const auto status = std::filesystem::symlink_status(path, ec);
    if (status.type() == std::filesystem::file_type::not_found &&
        (!ec || ec == std::errc::no_such_file_or_directory))
      return true;
    if (!ec && std::filesystem::is_regular_file(path, ec)) {
      std::ifstream input(path, std::ios::binary);
      std::string bytes;
      char buffer[8192];
      while (input.read(buffer, sizeof(buffer)))
        bytes.append(buffer, sizeof(buffer));
      if (input.eof() && !input.bad()) {
        bytes.append(buffer, static_cast<std::size_t>(input.gcount()));
        stream.str(std::move(bytes));
        present = true;
        return true;
      }
    }
    if (read_error)
      *read_error = path;
    Logger::instance().error("Cannot read plugin state: " + path.string());
    return false;
  };
  std::istringstream plugins, order_file, locks;
  bool has_plugins = false, has_order = false, has_locks = false;
  if (!read("plugins.txt", plugins, has_plugins) ||
      !read("loadorder.txt", order_file, has_order) ||
      !read("lockedorder.txt", locks, has_locks))
    return false;

  locked_order_.clear();
  for (auto &plugin : plugins_)
    plugin.locked = false;
  if (!has_plugins && !has_order && !has_locks)
    return false;

  // Enable state: plugins.txt (* = enabled).
  if (has_plugins) {
    std::vector<bool> touched(plugins_.size(), false);
    auto &in = plugins;
    std::string line;
    while (std::getline(in, line)) {
      strip_cr(line);
      if (line.empty() || line[0] == '#')
        continue;
      const bool enabled     = line[0] == '*';
      const std::string name = enabled ? line.substr(1) : line;
      const auto it          = by_name_ci_.find(to_lower(name));
      if (it != by_name_ci_.end()) {
        plugins_[it->second].enabled = enabled;
        touched[it->second]          = true;
      }
    }
    for (auto &p : plugins_)
      if (p.force_loaded)
        p.enabled = true;

    // Plugins discovered after the profile was saved (a freshly installed
    // mod) are not in plugins.txt, so the file leaves them at their
    // disabled default. Default them to enabled instead - matching MO2's
    // "an installed mod's plugins load" behaviour - but only when every
    // required master is present AND active. A plugin whose master is
    // absent or was disabled by the user stays disabled until the
    // dependency is satisfied. Fixed-point so a chain of brand-new plugins
    // enables transitively (masters sort before dependents, but the loop
    // must not depend on that ordering).
    bool changed = true;
    while (changed) {
      changed = false;
      for (size_t i = 0; i < plugins_.size(); ++i) {
        auto &p = plugins_[i];
        if (touched[i] || p.force_loaded || p.enabled)
          continue;
        bool masters_ok = true;
        for (const auto &master : p.masters) {
          const auto mit = by_name_ci_.find(to_lower(master));
          if (mit == by_name_ci_.end() || !plugins_[mit->second].enabled) {
            masters_ok = false;
            break;
          }
        }
        if (masters_ok) {
          p.enabled = true;
          changed   = true;
        }
      }
    }
  }

  // Order: loadorder.txt, first line = first loaded.
  if (has_order) {
    auto &in = order_file;
    std::vector<std::string> order;
    std::string line;
    while (std::getline(in, line)) {
      strip_cr(line);
      if (line.empty() || line[0] == '#')
        continue;
      order.push_back(line);
    }
    if (!order.empty()) {
      std::vector<bool> taken(plugins_.size(), false);
      std::vector<GamePlugin> reordered;
      for (const auto &name : order) {
        const auto it = by_name_ci_.find(to_lower(name));
        if (it != by_name_ci_.end() && !taken[it->second]) {
          reordered.push_back(plugins_[it->second]);
          taken[it->second] = true;
        }
      }
      for (size_t i = 0; i < plugins_.size(); ++i)
        if (!taken[i])
          reordered.push_back(plugins_[i]);
      plugins_ = std::move(reordered);
      rebuild_index();
      for (size_t i = 0; i < plugins_.size(); ++i)
        plugins_[i].priority = static_cast<int>(i);
    }
  }

  // Locked plugins: "Name|priority" lines; a locked plugin is re-pinned at
  // its recorded priority regardless of what plugins.txt/loadorder.txt say.
  if (has_locks) {
    auto &in = locks;
    std::string line;
    bool read_lock = false;
    while (std::getline(in, line)) {
      strip_cr(line);
      if (line.empty() || line[0] == '#')
        continue;
      const auto sep = line.rfind('|');
      if (sep == std::string::npos)
        continue;  // malformed - skip (MO2 parity)
      int prio = 0;
      try {
        prio = std::stoi(line.substr(sep + 1));
      } catch (...) {
        continue;
      }
      if (prio < 0)
        continue;
      const std::string name = line.substr(0, sep);
      read_lock              = true;
      const auto it          = by_name_ci_.find(to_lower(name));
      if (it == by_name_ci_.end()) {
        // Plugin not currently installed - keep the pin so it survives
        // a reinstall (MO2 readLockedOrderFrom parity).
        locked_order_[name] = prio;
        continue;
      }
      if (plugins_[it->second].force_loaded)
        continue;  // never lock core
      plugins_[it->second].locked = true;
      locked_order_[name]         = prio;
    }
    if (read_lock)
      apply_locked_order();
  }

  // A persisted loadorder.txt is a user/LOOT artifact and must never be able
  // to park a core plugin below user ones - heal the band if it tried.
  if (repaired && reassert_band())
    *repaired = true;
  return true;
}

bool Database::save_profile(const std::filesystem::path &profiles_dir,
                            const std::string &profile_name) const {
  const auto dir = profile::resolve_profile_directory(profiles_dir, profile_name, nullptr, true);
  if (dir.empty())
    return false;
  std::error_code ec;
  std::filesystem::create_directories(dir, ec);
  if (ec || !profile::profile_state_readable(dir))
    return false;
  bool ok = true;
  ok &= write_plugin_list(dir / "plugins.txt", true);
  ok &= write_load_order_txt(dir / "loadorder.txt");
  std::string locked = "# This file was automatically generated by GameModManager.\n"
                       "# Locked plugins keep their position through sorts.\n"
                       "# Format: <plugin>|<priority>\n";
  for (const auto &[name, prio] : locked_order_)
    locked += name + "|" + std::to_string(prio) + "\n";
  ok &= profile::safe_write_file(dir / "lockedorder.txt", locked);
  return ok;
}

bool Database::write_game_plugins_txt(const std::filesystem::path &path) const {
  return write_plugin_list(path, false);
}

bool Database::write_plugin_list(const std::filesystem::path &path,
                                 bool profile_copy) const {
  std::string content = "# This file was automatically generated by GameModManager.\n";
  for (const auto &p : plugins_) {
    // Released core files can be toggled. Preserve those decisions in the
    // profile while keeping the game's own native/CC exclusion unchanged.
    if ((p.is_game_native || p.is_cc) && (!profile_copy || p.force_loaded))
      continue;
    content += (p.enabled ? "*" : "");
    content += p.name + "\n";
  }
  return profile::safe_write_file(path, content);
}

bool Database::write_load_order_txt(const std::filesystem::path &path) const {
  std::string content = "# This file was automatically generated by GameModManager.\n";
  for (const auto &p : plugins_)
    content += p.name + "\n";
  return profile::safe_write_file(path, content);
}

const GamePlugin *Database::find(const std::string &name) const {
  const auto it = by_name_.find(name);
  return it == by_name_.end() ? nullptr : &plugins_[it->second];
}

std::filesystem::path Database::resolve_plugins_txt_target(
    const GameKnowledge &knowledge, const std::string &game_id, uint32_t steam_appid,
    const Platform *platform, const std::filesystem::path &override_path) {
  if (!override_path.empty())
    return override_path;

  const std::string subdir = knowledge.get(game_id, "localappdata_folder", "");
  if (subdir.empty())
    return {};  // game has no plugin support - skip
  if (!platform)
    return {};
  const auto base = platform->game_local_appdata_dir(steam_appid);
  if (base.empty())
    return {};
  return base / subdir / "Plugins.txt";
}

static bool load_launch_profile(LaunchOrder &order, std::string &error) try {
  auto &db = order.db;
  const auto &profiles_dir = order.profiles_dir;
  const auto &profile = order.profile;
  const auto fail = [&error](const std::string &reason) {
    error = reason;
    return false;
  };
  const auto profile_dir = engine::profile::resolve_profile_directory(
      profiles_dir, profile, &error, true);
  if (profile_dir.empty())
    return false;
  for (const auto *name : {"plugins.txt", "loadorder.txt", "lockedorder.txt"}) {
    const auto path = profile_dir / name;
    if (!std::filesystem::exists(std::filesystem::symlink_status(path)))
      continue;
    if (!std::filesystem::is_regular_file(path))
      return fail("Expected a regular plugin profile file at " + path.string() +
                  ". Check the profile path and retry.");
  }
  order.first_run = false;
  bool repaired = false;
  std::filesystem::path read_error;
  if (!db.load_profile(profiles_dir, profile, &repaired, &read_error)) {
    if (!read_error.empty())
      return fail("Cannot read " + read_error.string() +
                  ". Check profile permissions and retry.");
    // First run: no persisted state - enable everything so installed mods load.
    db.set_all_enabled();
    order.first_run = true;
  }
  db.set_missing_masters();
  db.generate_mod_indexes();
  return true;
} catch (const std::filesystem::filesystem_error &ex) {
  error = "Cannot synchronize Plugins.txt. Check file access and retry. " +
          std::string(ex.what());
  return false;
}

bool LaunchOrder::prepare(const Instance &inst, const std::filesystem::path &game_dir,
                          const DiscoverySettings &settings, std::string &error) try {
  const auto fail = [&error](const std::string &reason) {
    error = reason;
    return false;
  };
  if (!db.discover(game_dir, inst.path_for(InstanceKind::Mods), settings))
    return fail("Cannot discover plugins for " + game_id +
                ". Check the game and mods directories and retry.");
  profiles_dir = inst.path_for(InstanceKind::Profiles);
  return load_launch_profile(*this, error);
} catch (const std::filesystem::filesystem_error &ex) {
  error = "Cannot synchronize Plugins.txt. Check file access and retry. " +
          std::string(ex.what());
  return false;
}

static bool discover_launch_order(
    const std::filesystem::path &game_dir, const std::filesystem::path &instance_root,
    const std::string &game_id, uint32_t steam_appid, const GameKnowledge &knowledge,
    const Platform *platform, const std::string &profile_name, LaunchOrder &order, std::string &error) try {
  const auto fail = [&error](const std::string &reason) {
    error = reason;
    return false;
  };
  Instance inst = Instance::from_root(instance_root);
  std::filesystem::path override_path;
  if (inst.read_toml()) {
    override_path = inst.info().plugins_txt_path;
  } else {
    std::error_code ec;
    if (std::filesystem::exists(inst.toml_path(), ec) || ec)
      return fail("Cannot read " + inst.toml_path().string() +
                  ". Restore the instance settings and retry.");
  }

  const auto target = Database::resolve_plugins_txt_target(knowledge, game_id, steam_appid,
                                                 platform, override_path);
  if (target.empty()) {
    if (knowledge.get(game_id, "localappdata_folder", "").empty())
      return false;
    return fail("Cannot locate Plugins.txt for " + game_id +
                ". Check the game's local application data directory or set "
                "plugins_txt_path in instance.toml.");
  }

  order.target = target;
  order.game_id = game_id;
  order.profile = profile_name.empty() ? Database::kDefaultProfile : profile_name;
  order.profiles_dir = inst.path_for(InstanceKind::Profiles);
  const auto settings = discovery_settings(knowledge, game_id, true);
  if (!order.db.discover(game_dir, inst.path_for(InstanceKind::Mods), settings))
    return fail("Cannot discover plugins for " + game_id +
                ". Check the game and mods directories and retry.");
  return true;
} catch (const std::filesystem::filesystem_error &ex) {
  error = "Cannot synchronize Plugins.txt. Check file access and retry. " +
          std::string(ex.what());
  return false;
}

bool Database::write_plugins_txt_for_launch(
    const std::filesystem::path &game_dir, const std::filesystem::path &instance_root,
    const std::string &game_id, uint32_t steam_appid, const GameKnowledge &knowledge,
    const Platform *platform, const std::string &profile_name, std::string *error) {
  LaunchOrder order;
  std::string reason;
  const bool ok = discover_launch_order(game_dir, instance_root, game_id, steam_appid,
                                        knowledge, platform, profile_name, order, reason) &&
                  load_launch_profile(order, reason) && order.commit(reason);
  if (error)
    *error = reason;
  else if (!ok && !reason.empty())
    Logger::instance().error(reason);
  return ok;
}

std::function<bool()> Database::prepare_plugin_writer(
    const std::filesystem::path &game_dir, const std::filesystem::path &instance_root,
    const std::string &game_id, uint32_t steam_appid, const GameKnowledge &knowledge,
    const Platform *platform, const std::string &profile_name) {
  LaunchOrder order;
  std::string reason;
  if (!discover_launch_order(game_dir, instance_root, game_id, steam_appid,
                             knowledge, platform, profile_name, order, reason)) {
    if (reason.empty())
      return {};
    Logger::instance().error(reason);
    return [] { return false; };
  }
  // Apply the latest profile only after the caller validates the worker result.
  return [order = std::move(order)]() mutable {
    std::string error;
    if (load_launch_profile(order, error) && order.commit(error))
      return true;
    Logger::instance().error(error);
    return false;
  };
}

bool LaunchOrder::commit(std::string &error) const try {
  const auto fail = [&error](const std::string &reason) {
    error = reason;
    return false;
  };
  const auto profile_dir = engine::profile::resolve_profile_directory(
      profiles_dir, profile, &error, true);
  if (profile_dir.empty())
    return false;
  std::error_code ec;
  if (!target.parent_path().empty())
    std::filesystem::create_directories(target.parent_path(), ec);
  if (ec)
    return fail("Cannot create " + target.parent_path().string() + ". " + ec.message());
  if (first_run) {
    if (!db.save_profile(profiles_dir, profile))
      return fail("Cannot save the plugin profile in " + profile_dir.string() +
                  ". Check write permissions and free space, then retry.");
  } else if (!db.write_load_order_txt(profile_dir / "loadorder.txt")) {
    return fail("Cannot write " + (profile_dir / "loadorder.txt").string() +
                ". Check write permissions and free space, then retry.");
  }
  const auto &plugins_out = bind_source.empty() ? target : bind_source;
  if (!db.write_game_plugins_txt(plugins_out))
    return fail("Cannot write " + plugins_out.string() +
                ". Check the path, write permissions and free space, then retry.");
  Logger::instance().debug("Plugin::Database: wrote " +
                           std::to_string(db.plugins().size()) + " plugins to " +
                           plugins_out.string());
  return true;
} catch (const std::filesystem::filesystem_error &ex) {
  error = "Cannot synchronize Plugins.txt. Check file access and retry. " +
          std::string(ex.what());
  return false;
}

}  // namespace engine::PluginDb
