#include "engine/instance/instance_snapshot.h"

#include "engine/instance/toml_utils.h"
#include "engine/deploy/deploy_ledger.h"
#include "engine/log/logger.h"
#include "engine/profile/safe_write_file.h"
#include "engine/profile/profile_creation.h"

#include <algorithm>
#include <charconv>
#include <fstream>
#include <optional>
#include <sstream>
#include <stdexcept>
#include <toml++/toml.hpp>
#include <unordered_set>
#include <utility>

namespace engine {

namespace {

  // Persistent deploy ledger filename at the instance root (direct-symlink
  // mode). See deploy_all_enabled_mods_direct docs in deploy_utils.h.
  constexpr const char *kDeployLedgerFileName = ".gmm_deploy_ledger";

  // ---------------------------------------------------------------------------
  // File I/O helpers
  // ---------------------------------------------------------------------------

  enum class Input { Required, Optional };

  std::string read_file_text(const std::filesystem::path &p,
                             Input input = Input::Required) {
    // Only an absent optional file is empty. A dangling link, directory or
    // failed read must not turn into a successful export of empty state.
    if (input == Input::Optional &&
        !std::filesystem::exists(std::filesystem::symlink_status(p)))
      return {};
    if (!std::filesystem::is_regular_file(p))
      throw std::runtime_error("Expected a regular file: " + p.string());
    std::ifstream in(p, std::ios::binary);
    std::string content;
    char buffer[8192];
    while (in.read(buffer, sizeof buffer))
      content.append(buffer, sizeof buffer);
    if (in.bad() || !in.eof())
      throw std::runtime_error("Cannot read " + p.string());
    content.append(buffer, in.gcount());
    return content;
  }

  namespace fs = std::filesystem;

  // Apply runs with exclusive access to the instance. Journal only files
  // owned by the snapshot, never entire profiles or deployment records.
  class RestoreJournal {
    struct File {
      fs::path path;
      std::optional<std::string> previous;
    };
    std::vector<File> files_;
    std::vector<fs::path> created_;

  public:
    bool ensure_directory(const fs::path &path) {
      const auto status = fs::symlink_status(path);
      if (fs::exists(status))
        return fs::is_directory(status);
      if (path.empty() || path == path.parent_path() ||
          (!path.parent_path().empty() && !ensure_directory(path.parent_path())))
        return false;
      if (!fs::create_directory(path))
        return false;
      created_.push_back(path);
      return true;
    }

    bool remember(const fs::path &path) {
      const auto status = fs::symlink_status(path);
      if (!fs::exists(status))
        files_.push_back({path, std::nullopt});
      else if (fs::is_regular_file(status))
        files_.push_back({path, read_file_text(path)});
      else
        return false;
      return true;
    }

    bool write(const fs::path &path, const std::string &content) {
      if (!remember(path))
        return false;
      const auto result = profile::safe_write_file_result(path, content);
      if (result == profile::SafeWriteResult::NotReplaced)
        files_.pop_back();
      return result == profile::SafeWriteResult::Replaced;
    }

    void commit() {
      files_.clear();
      created_.clear();
    }

    ~RestoreJournal() {
      for (auto it = files_.rbegin(); it != files_.rend(); ++it) {
        try {
          // A checked writer can fail after replacement during directory sync.
          const auto status = fs::symlink_status(it->path);
          if (!it->previous) {
            if (!fs::exists(status) || (fs::is_regular_file(status) && fs::remove(it->path)))
              continue;
          } else if (fs::is_regular_file(status) &&
                     (read_file_text(it->path) == *it->previous ||
                      profile::safe_write_file(it->path, *it->previous))) {
            continue;
          }
        } catch (const std::exception &) {
          // Still attempt every other rollback.
        }
        Logger::instance().error("Snapshot rollback failed for " + it->path.string());
      }
      for (auto it = created_.rbegin(); it != created_.rend(); ++it) {
        std::error_code ec;
        fs::remove(*it, ec);  // empty directories only
        if (ec)
          Logger::instance().error("Snapshot rollback could not remove " + it->string());
      }
    }
  };

  std::string trim(const std::string &s) {
    auto b = s.find_first_not_of(" \t\r\n");
    if (b == std::string::npos)
      return {};
    auto e = s.find_last_not_of(" \t\r\n");
    return s.substr(b, e - b + 1);
  }

  // ---------------------------------------------------------------------------
  // modlist.txt helpers
  // ---------------------------------------------------------------------------

  // Parse modlist.txt into priority-ascending ModListEntry vector.
  // File format: first line = highest priority. '+A' enabled, '-A' disabled,
  // '*A' foreign, bare 'A' = enabled. Comments ('#') and blanks skipped.
  std::vector<profile::ModListEntry> parse_modlist(const std::string &content) {
    std::vector<profile::ModListEntry> entries;
    std::unordered_set<std::string> seen;
    std::istringstream stream(content);
    std::string line;
    while (std::getline(stream, line)) {
      if (!line.empty() && line.back() == '\r')
        line.pop_back();
      const auto t = trim(line);
      if (t.empty() || t[0] == '#')
        continue;
      bool enabled = true;
      bool foreign = false;
      std::string mod_id;
      switch (t[0]) {
      case '-':
        enabled = false;
        mod_id  = trim(t.substr(1));
        break;
      case '*':
        foreign = true;
        mod_id  = trim(t.substr(1));
        break;
      case '+':
        mod_id = trim(t.substr(1));
        break;
      default:
        mod_id = t;
        break;
      }
      if (mod_id.empty())
        continue;
      // The profile reader trims names. Refuse a lossy export when
      // distinct lines (for example "+A" and "+ A") would become one.
      if (!seen.insert(mod_id).second)
        throw std::runtime_error("Ambiguous modlist entry: " + mod_id);
      entries.push_back({mod_id, enabled, foreign, 0});
    }
    // File order: first line = highest priority.
    // Convert to priority-ascending: index 0 = lowest priority.
    // Invert so first line gets highest priority value.
    const int n = static_cast<int>(entries.size());
    for (int i = 0; i < n; ++i)
      entries[i].priority = n - 1 - i;
    return entries;
  }

  // Serialize priority-ascending ModListEntry vector to modlist.txt content.
  std::string serialize_modlist(const std::vector<profile::ModListEntry> &mods) {
    std::string content =
        "# This file was automatically generated by GameModManager.\r\n";
    // Write in reverse priority order: highest priority first (MO2 convention).
    for (auto it = mods.rbegin(); it != mods.rend(); ++it) {
      content += it->foreign ? '*' : (it->enabled ? '+' : '-');
      content += it->mod_id;
      content += "\r\n";
    }
    return content;
  }

  // ---------------------------------------------------------------------------
  // Line-based file helpers (plugins.txt, loadorder.txt, archives.txt)
  // ---------------------------------------------------------------------------

  std::vector<std::string> read_lines(const std::filesystem::path &path,
                                      Input input = Input::Optional) {
    std::vector<std::string> lines;
    const auto content = read_file_text(path, input);
    if (content.empty())
      return lines;
    std::istringstream stream(content);
    std::string line;
    while (std::getline(stream, line)) {
      if (!line.empty() && line.back() == '\r')
        line.pop_back();
      const auto t = trim(line);
      if (!t.empty())
        lines.push_back(t);
    }
    return lines;
  }

  std::string serialize_lines(const std::vector<std::string> &lines) {
    std::string content;
    for (const auto &line : lines) {
      content += line;
      content += '\n';
    }
    return content;
  }

  // ---------------------------------------------------------------------------
  // lockedorder.txt helpers
  // ---------------------------------------------------------------------------

  std::vector<profile::LockedPlugin>
  read_locked_order(const std::filesystem::path &path) {
    std::vector<profile::LockedPlugin> result;
    for (const auto &line : read_lines(path)) {
      const auto sep = line.find('|');
      // The generated format comment contains the delimiter too. A plugin
      // name can itself begin with '#', so keep parsing those records.
      if ((sep == std::string::npos && line.front() == '#') ||
          line == "# Format: <plugin>|<priority>")
        continue;
      const auto name = trim(line.substr(0, sep));
      const auto value =
          sep == std::string::npos ? std::string{} : trim(line.substr(sep + 1));
      int priority = 0;
      const auto end = value.data() + value.size();
      const auto [ptr, ec] = std::from_chars(value.data(), end, priority);
      if (name.empty() || ec != std::errc{} || ptr != end || priority < 0)
        throw std::runtime_error("Invalid locked priority in " + path.string());
      result.push_back({name, priority});
    }
    return result;
  }

  std::string serialize_locked_order(const std::vector<profile::LockedPlugin> &locked) {
    std::string content;
    for (const auto &e : locked) {
      content += e.name + "|" + std::to_string(e.priority) + "\n";
    }
    return content;
  }

  // ---------------------------------------------------------------------------
  // settings.ini helpers
  // ---------------------------------------------------------------------------

  // Minimal settings.ini: root-section keys only.
  struct ProfileSettings {
    bool local_saves               = false;
    bool local_settings            = false;
    bool auto_archive_invalidation = false;
  };

  ProfileSettings parse_settings_ini(const std::string &content) {
    ProfileSettings s;
    std::istringstream stream(content);
    std::string line;
    while (std::getline(stream, line)) {
      if (!line.empty() && line.back() == '\r')
        line.pop_back();
      auto t = trim(line);
      if (t.empty() || t[0] == ';' || t[0] == '#' || t[0] == '[')
        continue;
      auto sep = t.find('=');
      if (sep == std::string::npos)
        continue;
      auto key = trim(t.substr(0, sep));
      auto val = trim(t.substr(sep + 1));
      if (key == "LocalSaves")
        s.local_saves = (val == "true" || val == "1");
      else if (key == "LocalSettings")
        s.local_settings = (val == "true" || val == "1");
      else if (key == "AutomaticArchiveInvalidation")
        s.auto_archive_invalidation = (val == "true" || val == "1");
    }
    return s;
  }

  std::string serialize_settings_ini(const ProfileSettings &s) {
    std::string out;
    out += "LocalSaves=";
    out += s.local_saves ? "true" : "false";
    out += '\n';
    out += "LocalSettings=";
    out += s.local_settings ? "true" : "false";
    out += '\n';
    out += "AutomaticArchiveInvalidation=";
    out += s.auto_archive_invalidation ? "true" : "false";
    out += '\n';
    return out;
  }

  // ---------------------------------------------------------------------------
  // TOML executables helpers
  // ---------------------------------------------------------------------------

  std::vector<ExecutableEntry> parse_executables_from_toml(const toml::table &tbl) {
    std::vector<ExecutableEntry> result;
    auto arr = tbl["executables"].as_array();
    if (!arr)
      return result;
    result.reserve(arr->size());
    for (const auto &elem : *arr) {
      auto t = elem.as_table();
      if (!t)
        continue;
      ExecutableEntry e;
      if (auto v = (*t)["path"].value<std::string>())
        e.path = *v;
      if (auto v = (*t)["title"].value<std::string>())
        e.title = *v;
      if (auto v = (*t)["args"].value<std::string>())
        e.args = *v;
      if (auto v = (*t)["cwd"].value<std::string>())
        e.cwd = *v;
      if (auto v = (*t)["mod"].value<std::string>())
        e.mod = *v;
      if (auto v = (*t)["icon"].value<std::string>())
        e.icon = *v;
      if (auto *env_arr = (*t)["env"].as_array()) {
        for (const auto &v : *env_arr) {
          if (auto s = v.value<std::string>())
            e.env.push_back(*s);
        }
      }
      result.push_back(std::move(e));
    }
    return result;
  }

  toml::array executables_to_toml(const std::vector<ExecutableEntry> &execs) {
    toml::array arr;
    for (const auto &e : execs) {
      toml::table t;
      if (!e.path.empty())
        t.emplace("path", e.path);
      if (!e.title.empty())
        t.emplace("title", e.title);
      if (!e.args.empty())
        t.emplace("args", e.args);
      if (!e.cwd.empty())
        t.emplace("cwd", e.cwd);
      if (!e.mod.empty())
        t.emplace("mod", e.mod);
      if (!e.icon.empty())
        t.emplace("icon", e.icon);
      if (!e.env.empty()) {
        toml::array env_arr;
        for (const auto &v : e.env)
          env_arr.push_back(v);
        t.emplace("env", std::move(env_arr));
      }
      // Non-inline so the formatter emits [[executables]] sections (the
      // on-disk convention), not a single inline `executables = [...]` line.
      arr.push_back(std::move(t));
    }
    return arr;
  }

}  // namespace

// ---------------------------------------------------------------------------
// InstanceSnapshot::capture
// ---------------------------------------------------------------------------

InstanceSnapshot InstanceSnapshot::capture(const Instance &instance) {
  InstanceSnapshot snap;
  // Start fresh so removed path overrides cannot linger in a stale copy.
  auto inst = Instance::from_root(instance.info().root);
  // The parsed TOML cache can outlive read access to the file.
  read_file_text(inst.toml_path());
  if (!inst.read_toml())
    throw std::runtime_error("Cannot load " + inst.toml_path().string());
  const auto &info = inst.info();

  // Instance config.
  snap.game_id          = info.game_id;
  snap.display_name     = info.display_name;
  snap.portable         = info.portable;
  snap.deploy_strategy  = info.deploy_strategy;
  snap.modpack_id       = info.modpack_id;
  snap.modpack_revision = info.modpack_revision;
  snap.proton_runner    = info.proton_runner;
  snap.steam_appid      = info.steam_appid;

  // Mod tracking entries.
  ModStateTracker tracker(info.root);
  // Both tracker and ledger loaders treat open failures as missing files.
  const auto state_path = info.root / "mod_state.json";
  read_file_text(state_path, Input::Optional);
  if (!tracker.load())
    throw std::runtime_error("Cannot load " + state_path.string());
  snap.mod_entries        = tracker.all_entries();
  snap.next_install_order = tracker.next_install_order();

  // Profiles.
  const auto profiles_dir = inst.path_for(InstanceKind::Profiles);
  if (!info.profiles_dir.empty() ||
      std::filesystem::exists(std::filesystem::symlink_status(profiles_dir))) {
    for (const auto &entry : std::filesystem::directory_iterator(profiles_dir)) {
      const auto status = entry.status();
      if (!std::filesystem::exists(status) ||
          status.type() == std::filesystem::file_type::unknown)
        throw std::runtime_error("Cannot inspect " + entry.path().string());
      if (!std::filesystem::is_directory(status))
        continue;
      ProfileSnapshot ps;
      ps.name = entry.path().filename().string();
      if (!profile::is_valid_profile_name(ps.name))
        throw std::runtime_error("Invalid profile name: " + ps.name);

      // modlist.txt
      ps.mods = parse_modlist(read_file_text(entry.path() / "modlist.txt"));

      // plugins.txt
      ps.plugins = read_lines(entry.path() / "plugins.txt");

      // loadorder.txt
      ps.load_order = read_lines(entry.path() / "loadorder.txt");

      // lockedorder.txt
      ps.locked_order = read_locked_order(entry.path() / "lockedorder.txt");

      // archives.txt
      ps.archives = read_lines(entry.path() / "archives.txt", Input::Required);

      // settings.ini
      auto settings = parse_settings_ini(read_file_text(entry.path() / "settings.ini"));
      ps.local_saves               = settings.local_saves;
      ps.local_settings            = settings.local_settings;
      ps.auto_archive_invalidation = settings.auto_archive_invalidation;

      // initweaks.ini
      ps.tweaked_ini = read_file_text(entry.path() / "initweaks.ini", Input::Optional);

      snap.profiles.push_back(std::move(ps));
    }
  }

  // Executables from instance.toml.
  auto tbl = parse_instance_toml(inst.toml_path());
  if (!tbl)
    throw std::runtime_error("Cannot load " + inst.toml_path().string());
  snap.executables = parse_executables_from_toml(*tbl);

  // Preserve the exact identity without granting imported records ownership.
  const auto ledger_path = info.root / kDeployLedgerFileName;
  read_file_text(ledger_path, Input::Optional);
  const auto ledger = DeployLedger::load(ledger_path);
  if (!ledger.valid() || std::filesystem::exists(ledger_path.string() + ".pending"))
    throw std::runtime_error("Cannot snapshot an incomplete deployment");
  for (const auto &[target, entry] : ledger.entries)
    snap.deployed_files.push_back({target.string(), entry.source.string(),
                                   DeployLedger::record(entry)});

  return snap;
}

// ---------------------------------------------------------------------------
// InstanceSnapshot::apply
// ---------------------------------------------------------------------------

bool InstanceSnapshot::apply(const Instance &instance) const try {
  std::unordered_set<std::string> names;
  for (const auto &ps : profiles) {
    if (!profile::is_valid_profile_name(ps.name) || !names.insert(ps.name).second)
      return false;
  }
  const auto &root = instance.info().root;

  if (!root.is_absolute() || root.native().find(fs::path::value_type{}) != fs::path::string_type::npos ||
      !fs::is_directory(fs::symlink_status(root)) ||
      !fs::is_regular_file(fs::symlink_status(instance.toml_path())))
    return false;
  auto current = Instance::from_root(root);
  if (!current.read_toml())
    return false;
  const auto paths = current.resolved_paths();
  if (!paths || !paths->profiles.is_absolute())
    return false;
  ModStateTracker tracker(root);
  if (!tracker.load())
    return false;

  // A portable manifest cannot establish ownership. Compare strings only,
  // before any writes, and leave the local ledger untouched even when the
  // snapshot omits deployment data.
  if (!deployed_files.empty()) {
    const auto ledger = DeployLedger::load(root / kDeployLedgerFileName);
    if (!ledger.valid() || std::filesystem::exists((root / kDeployLedgerFileName).string() + ".pending"))
      return false;
    std::unordered_map<std::string, const LedgerEntry *> local;
    for (const auto &[target, entry] : ledger.entries) {
      if (entry.kind != LedgerEntry::Kind::Unknown)
        local.emplace(target.string(), &entry);
    }
    const auto matches_local = [&](const DeployedFile &file) {
      auto it = local.find(file.target);
      if (it == local.end() || it->second->source.string() != file.source ||
          (!file.record.empty() && file.record != DeployLedger::record(*it->second)))
        return false;
      local.erase(it);  // Reject duplicate targets regardless of order.
      return true;
    };
    if (local.size() != ledger.entries.size() || local.size() != deployed_files.size() ||
        !std::all_of(deployed_files.begin(), deployed_files.end(), matches_local)) {
      Logger::instance().error("InstanceSnapshot: cannot verify deployment ownership "
                               "from the local ledger. Redeploy normally before restoring.");
      return false;
    }
  }

  RestoreJournal journal;
  const auto &profiles_dir = paths->profiles;
  if (!profiles.empty() && !journal.ensure_directory(profiles_dir))
    return false;
  // Distinct names may resolve to the same directory on this filesystem.
  std::vector<fs::path> destinations;
  for (const auto &ps : profiles) {
    const auto dir = profiles_dir / ps.name;
    if (!journal.ensure_directory(dir))
      return false;
    for (const auto &other : destinations) {
      if (fs::equivalent(dir, other))
        return false;
    }
    destinations.push_back(dir);
  }
  for (const auto &ps : profiles) {
    const auto dir = profiles_dir / ps.name;

    // modlist.txt
    if (!journal.write(dir / "modlist.txt", serialize_modlist(ps.mods)))
      return false;

    // plugins.txt
    if (!journal.write(dir / "plugins.txt", serialize_lines(ps.plugins)))
      return false;

    // loadorder.txt
    if (!journal.write(dir / "loadorder.txt", serialize_lines(ps.load_order)))
      return false;

    // lockedorder.txt
    if (!journal.write(dir / "lockedorder.txt", serialize_locked_order(ps.locked_order)))
      return false;

    // archives.txt
    if (!journal.write(dir / "archives.txt", serialize_lines(ps.archives)))
      return false;

    // settings.ini
    ProfileSettings settings;
    settings.local_saves               = ps.local_saves;
    settings.local_settings            = ps.local_settings;
    settings.auto_archive_invalidation = ps.auto_archive_invalidation;
    if (!journal.write(dir / "settings.ini", serialize_settings_ini(settings)))
      return false;

    // initweaks.ini (only when non-empty, matching ProfileManager behavior)
    if (!ps.tweaked_ini.empty()) {
      if (!journal.write(dir / "initweaks.ini", ps.tweaked_ini))
        return false;
    }
  }

  if (!journal.remember(root / "mod_state.json"))
    return false;
  tracker.set_all_entries(mod_entries);
  if (!tracker.save())
    return false;

  // Preserve machine-local settings and reject unreadable or malformed TOML.
  if (!journal.remember(instance.toml_path()) ||
      !mutate_instance_toml(instance.toml_path(), [&](toml::table &tbl) {
        tbl.insert_or_assign("game_id", game_id);
        tbl.insert_or_assign("name", display_name);
        tbl.insert_or_assign("portable", portable);
        if (steam_appid > 0)
          tbl.insert_or_assign("steam_appid", static_cast<int64_t>(steam_appid));
        else
          tbl.erase("steam_appid");
        if (!deploy_strategy.empty())
          tbl.insert_or_assign("deploy_strategy", deploy_strategy);
        else
          tbl.erase("deploy_strategy");
        if (!modpack_id.empty())
          tbl.insert_or_assign("modpack_id", modpack_id);
        else
          tbl.erase("modpack_id");
        if (modpack_revision > 0)
          tbl.insert_or_assign("modpack_revision", modpack_revision);
        else
          tbl.erase("modpack_revision");
        if (!proton_runner.empty())
          tbl.insert_or_assign("proton_runner", proton_runner);
        else
          tbl.erase("proton_runner");
        if (!executables.empty())
          tbl.insert_or_assign("executables", executables_to_toml(executables));
        else
          tbl.erase("executables");
      }, MissingInstanceFile::Reject))
    return false;
  journal.commit();
  return true;
} catch (const std::exception &error) {
  Logger::instance().error("Snapshot restore failed: " + std::string(error.what()));
  return false;
}

// ---------------------------------------------------------------------------
// InstanceSnapshot::to_json
// ---------------------------------------------------------------------------

nlohmann::json InstanceSnapshot::to_json() const {
  nlohmann::json j;
  j["version"]      = 1;
  j["game_id"]      = game_id;
  j["display_name"] = display_name;
  j["portable"]     = portable;
  if (!deploy_strategy.empty())
    j["deploy_strategy"] = deploy_strategy;
  if (!modpack_id.empty())
    j["modpack_id"] = modpack_id;
  if (modpack_revision > 0)
    j["modpack_revision"] = modpack_revision;
  if (!proton_runner.empty())
    j["proton_runner"] = proton_runner;
  if (steam_appid > 0)
    j["steam_appid"] = steam_appid;

  // Mod entries (reuse ModTrackingEntry JSON format from mod_state.json).
  nlohmann::json entries_obj;
  for (const auto &[key, e] : mod_entries) {
    nlohmann::json val;
    val["install_order"] = e.install_order;
    val["installed_at"]  = e.installed_at;
    val["list_position"] = e.list_position;
    if (!e.parent_separator.empty())
      val["parent_separator"] = e.parent_separator;
    val["depth"] = e.depth;
    if (!e.separator_color.empty())
      val["separator_color"] = e.separator_color;
    if (e.collapsed)
      val["collapsed"] = true;
    if (e.hidden)
      val["hidden"] = true;
    if (e.disabled)
      val["disabled"] = true;
    if (!e.hidden_files.empty())
      val["hidden_files"] = e.hidden_files;
    if (e.deploy_at_root)
      val["deploy_at_root"] = true;
    entries_obj[key] = std::move(val);
  }
  j["mod_entries"]        = std::move(entries_obj);
  j["next_install_order"] = next_install_order;

  // Profiles.
  nlohmann::json profiles_arr = nlohmann::json::array();
  for (const auto &ps : profiles) {
    nlohmann::json pj;
    pj["name"] = ps.name;
    // Modlist (compact: just mod_id/enabled/foreign).
    nlohmann::json mods_arr = nlohmann::json::array();
    for (const auto &m : ps.mods) {
      nlohmann::json mj;
      mj["mod_id"]  = m.mod_id;
      mj["enabled"] = m.enabled;
      if (m.foreign)
        mj["foreign"] = true;
      mj["priority"] = m.priority;
      mods_arr.push_back(std::move(mj));
    }
    pj["mods"]       = std::move(mods_arr);
    pj["plugins"]    = ps.plugins;
    pj["load_order"] = ps.load_order;
    // Locked order.
    nlohmann::json locked_arr = nlohmann::json::array();
    for (const auto &lo : ps.locked_order) {
      nlohmann::json loj;
      loj["name"]     = lo.name;
      loj["priority"] = lo.priority;
      locked_arr.push_back(std::move(loj));
    }
    pj["locked_order"]              = std::move(locked_arr);
    pj["archives"]                  = ps.archives;
    pj["local_saves"]               = ps.local_saves;
    pj["local_settings"]            = ps.local_settings;
    pj["auto_archive_invalidation"] = ps.auto_archive_invalidation;
    if (!ps.tweaked_ini.empty())
      pj["tweaked_ini"] = ps.tweaked_ini;
    profiles_arr.push_back(std::move(pj));
  }
  j["profiles"] = std::move(profiles_arr);

  // Executables.
  nlohmann::json exec_arr = nlohmann::json::array();
  for (const auto &e : executables) {
    nlohmann::json ej;
    ej["path"] = e.path;
    if (!e.title.empty())
      ej["title"] = e.title;
    if (!e.args.empty())
      ej["args"] = e.args;
    if (!e.cwd.empty())
      ej["cwd"] = e.cwd;
    if (!e.mod.empty())
      ej["mod"] = e.mod;
    if (!e.icon.empty())
      ej["icon"] = e.icon;
    if (!e.env.empty())
      ej["env"] = e.env;
    exec_arr.push_back(std::move(ej));
  }
  j["executables"] = std::move(exec_arr);

  // Deployed file manifest.
  nlohmann::json deployed_arr = nlohmann::json::array();
  for (const auto &d : deployed_files) {
    nlohmann::json dj;
    dj["target"] = d.target;
    dj["source"] = d.source;
    if (!d.record.empty())
      dj["record"] = d.record;
    deployed_arr.push_back(std::move(dj));
  }
  j["deployed_files"] = std::move(deployed_arr);

  return j;
}

// ---------------------------------------------------------------------------
// InstanceSnapshot::from_json
// ---------------------------------------------------------------------------

namespace {

  // JSON numeric conversions can silently narrow, wrap, or truncate floats.
  template <typename T>
  bool read_integer(const nlohmann::json &value, T &out) {
    if (value.is_number_unsigned()) {
      const auto n = value.get<uint64_t>();
      if (!std::in_range<T>(n))
        return false;
      out = static_cast<T>(n);
    } else if (value.is_number_integer()) {
      const auto n = value.get<int64_t>();
      if (!std::in_range<T>(n))
        return false;
      out = static_cast<T>(n);
    } else {
      return false;
    }
    return true;
  }

  const auto &snapshot_array(const nlohmann::json &obj, const char *key) {
    return obj.at(key).get_ref<const nlohmann::json::array_t &>();
  }

}  // namespace

std::optional<InstanceSnapshot> InstanceSnapshot::from_json(const nlohmann::json &j) try {
  InstanceSnapshot snap;
  int version = 0;
  if (!read_integer(j.at("version"), version) || version != 1)
    return {};

  j.at("game_id").get_to(snap.game_id);
  j.at("display_name").get_to(snap.display_name);
  snap.portable        = j.value("portable", true);
  snap.deploy_strategy = j.value("deploy_strategy", "");
  snap.modpack_id      = j.value("modpack_id", "");
  snap.proton_runner   = j.value("proton_runner", "");
  if ((j.contains("modpack_revision") &&
       (!read_integer(j.at("modpack_revision"), snap.modpack_revision) ||
        snap.modpack_revision < 0)) ||
      (j.contains("steam_appid") && !read_integer(j.at("steam_appid"), snap.steam_appid)) ||
      !read_integer(j.at("next_install_order"), snap.next_install_order))
    return {};

  // The v1 writer emits null for an empty tracking map.
  const auto &entries = j.at("mod_entries");
  if (!entries.is_null() && !entries.is_object())
    return {};
  for (const auto &[key, val] : entries.items()) {
    ModTrackingEntry e;
    if (!read_integer(val.at("install_order"), e.install_order) ||
        !read_integer(val.at("installed_at"), e.installed_at) ||
        !read_integer(val.at("list_position"), e.list_position) || e.list_position < -1 ||
        !read_integer(val.at("depth"), e.depth) || e.depth < 0)
      return {};
    e.parent_separator = val.value("parent_separator", std::string());
    e.separator_color  = val.value("separator_color", std::string());
    e.collapsed        = val.value("collapsed", false);
    e.hidden           = val.value("hidden", false);
    e.disabled         = val.value("disabled", false);
    e.deploy_at_root   = val.value("deploy_at_root", false);
    if (val.contains("hidden_files"))
      val.at("hidden_files").get_to(e.hidden_files);
    snap.mod_entries[key] = std::move(e);
  }

  std::unordered_set<std::string> names;
  for (const auto &pj : snapshot_array(j, "profiles")) {
    ProfileSnapshot ps;
    pj.at("name").get_to(ps.name);
    if (!profile::is_valid_profile_name(ps.name) || !names.insert(ps.name).second)
      return {};
    for (const auto &mj : snapshot_array(pj, "mods")) {
      profile::ModListEntry m;
      mj.at("mod_id").get_to(m.mod_id);
      mj.at("enabled").get_to(m.enabled);
      m.foreign = mj.value("foreign", false);
      if (m.mod_id.empty() || !read_integer(mj.at("priority"), m.priority))
        return {};
      ps.mods.push_back(std::move(m));
    }
    pj.at("plugins").get_to(ps.plugins);
    pj.at("load_order").get_to(ps.load_order);
    for (const auto &loj : snapshot_array(pj, "locked_order")) {
      profile::LockedPlugin lp;
      loj.at("name").get_to(lp.name);
      if (lp.name.empty() || !read_integer(loj.at("priority"), lp.priority))
        return {};
      ps.locked_order.push_back(std::move(lp));
    }
    pj.at("archives").get_to(ps.archives);
    pj.at("local_saves").get_to(ps.local_saves);
    pj.at("local_settings").get_to(ps.local_settings);
    pj.at("auto_archive_invalidation").get_to(ps.auto_archive_invalidation);
    ps.tweaked_ini = pj.value("tweaked_ini", "");
    snap.profiles.push_back(std::move(ps));
  }

  for (const auto &ej : snapshot_array(j, "executables")) {
    ExecutableEntry e;
    ej.at("path").get_to(e.path);
    if (e.path.empty())
      return {};
    e.title = ej.value("title", "");
    e.args  = ej.value("args", "");
    e.cwd   = ej.value("cwd", "");
    e.mod   = ej.value("mod", "");
    e.icon  = ej.value("icon", "");
    if (ej.contains("env"))
      ej.at("env").get_to(e.env);
    snap.executables.push_back(std::move(e));
  }

  for (const auto &dj : snapshot_array(j, "deployed_files")) {
    DeployedFile d;
    dj.at("target").get_to(d.target);
    dj.at("source").get_to(d.source);
    d.record = dj.value("record", "");
    if (d.target.empty() || d.source.empty())
      return {};
    snap.deployed_files.push_back(std::move(d));
  }

  return snap;
} catch (const nlohmann::json::exception &) {
  return {};
}

// ---------------------------------------------------------------------------
// InstanceSnapshot::save / load
// ---------------------------------------------------------------------------

bool InstanceSnapshot::save(const std::filesystem::path &path) const try {
  return profile::safe_write_file(path, to_json().dump(2) + "\n");
} catch (const std::exception &) {
  return false;
}

std::optional<InstanceSnapshot> InstanceSnapshot::load(const std::filesystem::path &path) try {
  const auto bytes = read_file_text(path);
  if (bytes.find('\0') != std::string::npos)
    return std::nullopt;
  return from_json(nlohmann::json::parse(bytes));
} catch (const std::exception &) {
  return std::nullopt;
}

}  // namespace engine
