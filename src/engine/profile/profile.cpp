#include "engine/profile/profile.h"

#include "engine/log/logger.h"
#include "engine/profile/safe_write_file.h"

#include <QString>

#include <algorithm>
#include <fstream>
#include <sstream>
#include <system_error>
#include <unordered_map>
#include <unordered_set>

namespace engine::profile {

namespace {

  // ---------------------------------------------------------------------------
  // Small text helpers
  // ---------------------------------------------------------------------------

  std::string trim(std::string s) {
    const auto first = s.find_first_not_of(" \t\r\n");
    if (first == std::string::npos) {
      return {};
    }
    const auto last = s.find_last_not_of(" \t\r\n");
    return s.substr(first, last - first + 1);
  }

  std::string read_file(const std::filesystem::path &path) {
    std::ifstream in(path, std::ios::binary);
    if (!in) {
      return {};
    }
    std::ostringstream ss;
    ss << in.rdbuf();
    return ss.str();
  }

  // Parse a decimal integer without exceptions (malformed input -> false).
  bool parse_int(const std::string &s, int &out) {
    if (s.empty()) {
      return false;
    }
    size_t i = 0;
    bool neg = false;
    if (s[0] == '-') {
      neg = true;
      i   = 1;
    } else if (s[0] == '+') {
      i = 1;
    }
    if (i >= s.size()) {
      return false;
    }
    long long v = 0;
    for (; i < s.size(); ++i) {
      if (s[i] < '0' || s[i] > '9') {
        return false;
      }
      v = v * 10 + (s[i] - '0');
      if (v > 1000000) {
        return false;  // sanity bound
      }
    }
    out = neg ? static_cast<int>(-v) : static_cast<int>(v);
    return true;
  }

  // ---------------------------------------------------------------------------
  // settings.ini - minimal QSettings-compatible INI model
  // ---------------------------------------------------------------------------
  // QSettings IniFormat writes root-section keys at the top of the file (no
  // [header]), then [Section] blocks. Comments start with ';' (QSettings also
  // accepts '#'). Keys are preserved in file order so a save never reorders or
  // drops keys the profile manager does not own (read-before-write).

  std::vector<IniSection> parse_ini(const std::string &content) {
    std::vector<IniSection> sections;
    IniSection *current = nullptr;
    std::istringstream stream(content);
    std::string line;
    while (std::getline(stream, line)) {
      if (!line.empty() && line.back() == '\r') {
        line.pop_back();
      }
      const std::string t = trim(line);
      if (t.empty() || t[0] == ';' || t[0] == '#') {
        continue;
      }
      if (t[0] == '[') {
        const auto end = t.find(']');
        if (end == std::string::npos) {
          continue;  // malformed header, skip
        }
        sections.push_back({trim(t.substr(1, end - 1)), {}});
        current = &sections.back();
        continue;
      }
      auto sep = t.find('=');
      if (sep == std::string::npos) {
        sep = t.find(':');  // QSettings also accepts "key: value"
      }
      if (sep == std::string::npos) {
        continue;  // malformed line, skip
      }
      const std::string key = trim(t.substr(0, sep));
      if (key.empty()) {
        continue;
      }
      if (current == nullptr) {
        sections.push_back({"", {}});
        current = &sections.back();
      }
      current->entries.emplace_back(key, trim(t.substr(sep + 1)));
    }
    return sections;
  }

  std::string serialize_ini(const std::vector<IniSection> &sections) {
    std::string out;
    for (const auto &section : sections) {
      if (!section.name.empty()) {
        out += "[" + section.name + "]\n";
      }
      for (const auto &[key, value] : section.entries) {
        out += key + "=" + value + "\n";
      }
    }
    return out;
  }

  // ---------------------------------------------------------------------------
  // modlist.txt
  // ---------------------------------------------------------------------------

  // Parse modlist.txt content into file-order entries. Empty lines, comments
  // ('#') and malformed lines are skipped; the first occurrence of a mod wins
  // (MO2 behavior). Bare names (no +/-/* prefix) are tolerated as enabled.
  std::vector<ModListEntry> parse_modlist(const std::string &content) {
    std::vector<ModListEntry> entries;
    std::unordered_set<std::string> seen;
    std::istringstream stream(content);
    std::string line;
    while (std::getline(stream, line)) {
      if (!line.empty() && line.back() == '\r') {
        line.pop_back();
      }
      const std::string t = trim(line);
      if (t.empty() || t[0] == '#') {
        continue;
      }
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
      if (mod_id.empty()) {
        continue;
      }
      if (!seen.insert(mod_id).second) {
        continue;
      }
      entries.push_back({mod_id, enabled, foreign, 0});
    }
    return entries;
  }

  // ---------------------------------------------------------------------------
  // Generic line-based files (plugins.txt, loadorder.txt, archives.txt)
  // ---------------------------------------------------------------------------

  std::vector<std::string> read_lines(const std::filesystem::path &path) {
    std::vector<std::string> lines;
    if (!std::filesystem::exists(path)) {
      return lines;
    }
    std::istringstream stream(read_file(path));
    std::string line;
    while (std::getline(stream, line)) {
      if (!line.empty() && line.back() == '\r') {
        line.pop_back();
      }
      const std::string t = trim(line);
      if (!t.empty()) {
        lines.push_back(t);
      }
    }
    return lines;
  }

  bool write_lines(const std::filesystem::path &path,
                   const std::vector<std::string> &lines) {
    std::string content;
    for (const auto &line : lines) {
      content += line;
      content += '\n';
    }
    return safe_write_file(path, content);
  }

}  // namespace

// ---------------------------------------------------------------------------
// ProfileManager
// ---------------------------------------------------------------------------

namespace {
  // The dialog knows the directory, while the controller owns the active writer.
  // Keep managers alive for the duration of a path-based flush.
  struct WriterState {
    bool crlf = true;
    bool failed = false;
  };

  struct LiveProfiles {
    // Registration and path-based flushes hold lifetime. A delayed writer
    // must still be able to look up its state while a flush waits for it.
    std::mutex lifetime;
    std::mutex lookup;
    std::unordered_map<ProfileManager *, WriterState> managers;

    // References survive rehash. The destructor drains the writer before
    // erasing its entry. The manager's mods_mutex_ guards the flags.
    WriterState &state(ProfileManager *manager) {
      std::lock_guard lock(lookup);
      return managers.at(manager);
    }
  };

  LiveProfiles &live_profiles() {
    static LiveProfiles profiles;
    return profiles;
  }
}  // namespace

ProfileManager::ProfileManager(std::filesystem::path directory,
                               std::chrono::milliseconds modlist_delay)
    : directory_(std::move(directory)), modlist_writer_(
                                            [this] {
                                              do_write_modlist();
                                            },
                                            modlist_delay) {
  // Load settings.ini into the ordered INI model (missing file -> empty).
  if (std::filesystem::exists(settings_path())) {
    const std::string content = read_file(settings_path());
    if (!content.empty()) {
      ini_ = parse_ini(content);
    }
  }
  auto &profiles = live_profiles();
  std::lock_guard lock(profiles.lifetime);
  std::lock_guard guard(profiles.lookup);
  profiles.managers.try_emplace(this);
}

ProfileManager::~ProfileManager() {
  auto &profiles = live_profiles();
  std::lock_guard lock(profiles.lifetime);
  write_modlist_now();
  std::lock_guard guard(profiles.lookup);
  profiles.managers.erase(this);
}

bool ProfileManager::flush_for_copy(const std::filesystem::path &directory) {
  auto &profiles = live_profiles();
  std::lock_guard lock(profiles.lifetime);
  for (auto &[profile, state] : profiles.managers) {
    std::error_code ec;
    if (!std::filesystem::equivalent(profile->directory_, directory, ec)) {
      if (ec && ec != std::errc::no_such_file_or_directory)
        return false;
      continue;
    }
    profile->write_modlist_now();
    std::lock_guard mods_lock(profile->mods_mutex_);
    if (state.failed)
      return false;
  }
  return true;
}

bool profile_needs_recreate(const ProfileManager *active,
                            const std::filesystem::path &expected_directory) {
  if (active == nullptr) {
    return true;
  }
  return active->directory().lexically_normal() !=
         expected_directory.lexically_normal();
}

// --- deletion --------------------------------------------------------------

ProfileRemoveResult ProfileManager::remove(bool is_active) {
  if (is_active) {
    return ProfileRemoveResult::ActiveProfile;
  }

  // Cancel any pending delayed modlist write: the writer thread must never
  // recreate files inside a directory that is being deleted.
  modlist_writer_.cancel();

  std::error_code ec;
  if (!std::filesystem::exists(directory_, ec)) {
    if (ec) {
      Logger::instance().error("failed to stat profile directory: " +
                               directory_.string() + ": " + ec.message());
      return ProfileRemoveResult::PermissionDenied;
    }
    return ProfileRemoveResult::NotFound;
  }

  std::filesystem::remove_all(directory_, ec);
  if (ec) {
    Logger::instance().error("failed to remove profile directory: " +
                             directory_.string() + ": " + ec.message());
    // remove_all stops at the first error; some contents may already be
    // gone. Report PartialFailure when the directory still exists.
    std::error_code check_ec;
    if (std::filesystem::exists(directory_, check_ec)) {
      return ProfileRemoveResult::PartialFailure;
    }
    return ProfileRemoveResult::PermissionDenied;
  }
  return ProfileRemoveResult::Removed;
}

// --- repair ----------------------------------------------------------------

std::vector<std::string> ProfileManager::repair() {
  std::vector<std::string> generated;

  // settings.ini - create with defaults when missing. save_settings()
  // logs its own failure; the file is only reported as generated on
  // success.
  if (!std::filesystem::exists(settings_path())) {
    set_local_saves(false);
    set_local_settings(false);
    set_automatic_archive_invalidation(false);
    if (save_settings()) {
      generated.push_back("settings.ini");
    }
  }

  // modlist.txt - create empty when missing.
  if (!std::filesystem::exists(modlist_path())) {
    if (safe_write_file(modlist_path(), "")) {
      generated.push_back("modlist.txt");
    } else {
      Logger::instance().error("repair: failed to create modlist.txt: " +
                               modlist_path().string());
    }
  }

  // archives.txt - create empty when missing.
  if (!std::filesystem::exists(archives_path())) {
    if (safe_write_file(archives_path(), "")) {
      generated.push_back("archives.txt");
    } else {
      Logger::instance().error("repair: failed to create archives.txt: " +
                               archives_path().string());
    }
  }

  return generated;
}

// --- settings.ini ----------------------------------------------------------

std::string ProfileManager::get_setting(const std::string &key) const {
  for (const auto &section : ini_) {
    if (!section.name.empty()) {
      continue;  // root section only
    }
    for (const auto &[k, v] : section.entries) {
      if (k == key) {
        return v;
      }
    }
  }
  return {};
}

void ProfileManager::set_setting(const std::string &key, const std::string &value) {
  for (auto &section : ini_) {
    if (!section.name.empty()) {
      continue;
    }
    for (auto &[k, v] : section.entries) {
      if (k == key) {
        v = value;
        return;
      }
    }
    section.entries.emplace_back(key, value);
    return;
  }
  // No root section yet - it must serialize before any [Section] block.
  ini_.insert(ini_.begin(), IniSection{"", {{key, value}}});
}

bool ProfileManager::get_setting_bool(const std::string &key) const {
  const std::string v = get_setting(key);
  return v == "true" || v == "1";
}

void ProfileManager::set_setting_bool(const std::string &key, bool value) {
  set_setting(key, value ? "true" : "false");
}

bool ProfileManager::local_saves() const {
  return get_setting_bool("LocalSaves");
}
void ProfileManager::set_local_saves(bool value) {
  set_setting_bool("LocalSaves", value);
}

bool ProfileManager::local_settings() const {
  return get_setting_bool("LocalSettings");
}
void ProfileManager::set_local_settings(bool value) {
  set_setting_bool("LocalSettings", value);
}

bool ProfileManager::automatic_archive_invalidation() const {
  return get_setting_bool("AutomaticArchiveInvalidation");
}
void ProfileManager::set_automatic_archive_invalidation(bool value) {
  set_setting_bool("AutomaticArchiveInvalidation", value);
}

void ProfileManager::set_root_setting(const std::string &key,
                                      const std::string &value) {
  set_setting(key, value);
}

bool ProfileManager::save_settings() {
  if (!safe_write_file(settings_path(), serialize_ini(ini_))) {
    Logger::instance().error("failed to write settings.ini: " +
                             settings_path().string());
    return false;
  }
  return true;
}

// --- modlist.txt -----------------------------------------------------------

std::string folded_mod_id(const std::string &id) {
  return QString::fromStdString(id).normalized(QString::NormalizationForm_C)
      .toCaseFolded().toStdString();
}

ModRename::Match ModRename::match(const std::string &id) const {
  if (id == from)
    return Match::Source;
  if (std::find(peers.begin(), peers.end(), id) != peers.end())
    return Match::Other;
  const auto key = folded_mod_id(id);
  if (key == folded_mod_id(from))
    return peers.empty() ? Match::Source : Match::Conflict;
  return key == folded_mod_id(to) ? Match::Conflict : Match::Other;
}

void ProfileManager::refresh_mod_status(const std::vector<std::string> &known_mods,
                                        const std::vector<std::string> &foreign_mods) {
  std::lock_guard lock(mods_mutex_);

  std::string content;
  if (std::filesystem::exists(modlist_path())) {
    content = read_file(modlist_path());
  }
  const auto newline = content.find('\n');
  live_profiles().state(this).crlf = newline == std::string::npos ||
                  (newline > 0 && content[newline - 1] == '\r');
  auto file_entries = parse_modlist(content);
  // A unique spelling correction must retain the saved priority and toggle.
  // Never collapse distinct file entries or guess between installed siblings.
  std::unordered_map<std::string, std::string> installed;
  for (const auto &id : known_mods) {
    auto [it, added] = installed.emplace(folded_mod_id(id), id);
    if (!added && it->second != id)
      it->second.clear();
  }
  std::unordered_set<std::string> seen, duplicates;
  for (const auto &entry : file_entries) {
    const auto key = folded_mod_id(entry.mod_id);
    if (!seen.insert(key).second)
      duplicates.insert(key);
  }
  for (auto &entry : file_entries) {
    const auto key = folded_mod_id(entry.mod_id);
    const auto it = installed.find(key);
    if (it != installed.end() && !it->second.empty() && !duplicates.count(key))
      entry.mod_id = it->second;
  }
  const int num_file      = static_cast<int>(file_entries.size());

  // File order -> priority. The file's first line is the highest priority
  // mod (MO2 writes the list in reverse priority order and inverts on
  // load), so line i gets priority num_file-1-i.
  std::unordered_map<std::string, int> priority;
  std::unordered_map<std::string, bool> enabled;
  std::unordered_map<std::string, bool> foreign;
  for (int i = 0; i < num_file; ++i) {
    priority[file_entries[i].mod_id] = num_file - 1 - i;
    enabled[file_entries[i].mod_id]  = file_entries[i].enabled;
    foreign[file_entries[i].mod_id]  = file_entries[i].foreign;
  }

  // Mods not in the file: foreign mods get the lowest priorities (below all
  // file mods), managed (new) mods the highest (above all file mods) - MO2's
  // refreshModStatus behavior.
  //
  // A managed mod the profile never listed stays DISABLED, and that is the
  // whole of MO2's rule. Profile::ModStatus defaults to m_Enabled(false)
  // (profile.h:379) and refreshModStatus hands an unlisted mod a priority
  // without ever setting m_Enabled (profile.cpp:508-548), so getActiveMods()
  // never returns it and it does not deploy. Pre-enabling it here was the
  // divergence: the profile held no opinion about the mod and the mod's deploy
  // state was inherited from whatever the installer happened to write, so two
  // installs of the same mod could land in opposite deploy states with no user
  // action and no visible difference. It is written to modlist.txt below as
  // "-", which is what MO2 writes, so the file converges and the state is
  // chosen rather than inherited.
  //
  // Foreign mods keep enabled=true, but that is in-memory only and deliberate:
  // do_write_modlist() emits every foreign entry as '*', never '+' or '-', and
  // ModList::set_mod_enabled returns early for a game-native row, so there is
  // no persisted profile state for them to converge onto.
  std::unordered_set<std::string> foreign_set(foreign_mods.begin(), foreign_mods.end());
  int next_high = num_file;
  int next_low  = -1;
  bool modified = false;
  for (const auto &id : known_mods) {
    if (priority.count(id) != 0) {
      continue;
    }
    if (foreign_set.count(id) != 0) {
      priority[id] = next_low--;
      foreign[id]  = true;
      enabled[id]  = true;
    } else {
      priority[id] = next_high++;
    }
    modified = true;
  }

  // Shift so the minimum priority is 0 (foreign mods may have gone negative).
  int min_priority = 0;
  for (const auto &[id, p] : priority) {
    min_priority = std::min(min_priority, p);
  }
  if (min_priority < 0) {
    for (auto &[id, p] : priority) {
      p -= min_priority;
    }
  }

  // Rebuild mods_ sorted by priority ascending.
  mods_.clear();
  mods_.reserve(priority.size());
  for (const auto &[id, p] : priority) {
    mods_.push_back(ModListEntry{id, enabled[id], foreign[id], p});
  }
  std::sort(mods_.begin(), mods_.end(),
            [](const ModListEntry &a, const ModListEntry &b) {
              return a.priority < b.priority;
            });

  // Persist newly added mods (delayed, batched) so the file converges.
  if (modified) {
    modlist_writer_.write();
  }
}

std::vector<ModListEntry> ProfileManager::mods() const {
  std::lock_guard lock(mods_mutex_);
  return mods_;
}

int ProfileManager::priority_of(const std::string &mod_id) const {
  std::lock_guard lock(mods_mutex_);
  for (const auto &m : mods_) {
    if (m.mod_id == mod_id) {
      return m.priority;
    }
  }
  return -1;
}

bool ProfileManager::can_rename_mod(const ModRename &rename) const {
  std::lock_guard lock(mods_mutex_);
  bool found = false;
  for (const auto &mod : mods_) {
    const auto match = rename.match(mod.mod_id);
    if (match == ModRename::Match::Conflict ||
        (match == ModRename::Match::Source && found))
      return false;
    found |= match == ModRename::Match::Source;
  }
  return true;
}

void ProfileManager::rename_cached_mod(const ModRename &rename) {
  std::lock_guard lock(mods_mutex_);
  for (auto &mod : mods_) {
    if (rename.match(mod.mod_id) == ModRename::Match::Source)
      mod.mod_id = rename.to;
  }
}

void ProfileManager::rename_cached_mod(const std::string &old_id,
                                       const std::string &new_id) {
  const ModRename rename{old_id, new_id, {}};
  if (can_rename_mod(rename)) {
    write_modlist_now();
    rename_cached_mod(rename);
  }
}

void ProfileManager::set_mod_enabled(const std::string &mod_id, bool enabled) {
  bool changed = false;
  {
    std::lock_guard lock(mods_mutex_);
    for (auto &m : mods_) {
      if (m.mod_id == mod_id) {
        if (m.enabled != enabled) {
          m.enabled = enabled;
          changed   = true;
        }
        break;
      }
    }
  }
  if (changed) {
    modlist_writer_.write();
  }
}

void ProfileManager::publish_order(const std::filesystem::path &dir,
                                   ActiveModOrder order) {
  if (dir.empty())
    return;
  auto snapshot = std::make_shared<const ActiveModOrder>(std::move(order));
  std::lock_guard lock(ActiveModOrder::mutex_);
  published_ = std::make_shared<ActiveModOrder::Binding>(std::move(snapshot));
  ActiveModOrder::bindings_[dir.lexically_normal()] = published_;
}

void ProfileManager::set_visible_order(const std::vector<std::string> &ids) {
  std::unordered_map<std::string, size_t> ranks;
  for (size_t i = 0; i < ids.size(); ++i)
    ranks.emplace(ids[i], i);
  std::lock_guard lock(mods_mutex_);
  std::vector<ModListEntry> visible;
  for (const auto &mod : mods_)
    if (!mod.foreign && ranks.count(mod.mod_id))
      visible.push_back(mod);
  auto before = [&](const auto &a, const auto &b) {
    return ranks.at(a.mod_id) < ranks.at(b.mod_id);
  };
  if (std::is_sorted(visible.begin(), visible.end(), before))
    return;
  std::sort(visible.begin(), visible.end(), before);
  auto next = visible.begin();
  for (auto &mod : mods_) {
    if (mod.foreign || !ranks.count(mod.mod_id))
      continue;
    next->priority = mod.priority;
    mod = std::move(*next++);
  }
  modlist_writer_.write();
}

bool ProfileManager::set_mod_priority(const std::string &mod_id, int new_priority) {
  std::lock_guard lock(mods_mutex_);
  auto it = std::find_if(mods_.begin(), mods_.end(), [&](const ModListEntry &m) {
    return m.mod_id == mod_id;
  });
  if (it == mods_.end()) {
    return false;
  }
  const int old_priority = it->priority;
  new_priority = std::clamp(new_priority, 0, static_cast<int>(mods_.size()) - 1);
  if (new_priority == old_priority) {
    return false;
  }

  auto entry = std::move(*it);
  mods_.erase(it);
  mods_.insert(mods_.begin() + new_priority, std::move(entry));
  for (int i = 0; i < static_cast<int>(mods_.size()); ++i) {
    mods_[i].priority = i;
  }
  modlist_writer_.write();
  return true;
}

void ProfileManager::write_modlist() {
  modlist_writer_.write();
}
void ProfileManager::write_modlist_now() {
  modlist_writer_.write_immediately();
}
bool ProfileManager::flush_modlist_checked() {
  write_modlist_now();
  std::lock_guard lock(mods_mutex_);
  return !live_profiles().state(this).failed;
}
void ProfileManager::cancel_modlist_write() {
  modlist_writer_.cancel();
}

void ProfileManager::do_write_modlist() {
  std::lock_guard lock(mods_mutex_);
  auto &state = live_profiles().state(this);
  state.failed = true;
  std::error_code ec;
  if (!std::filesystem::is_directory(directory_, ec))
    return;

  const char *newline = state.crlf ? "\r\n" : "\n";
  std::string content = "# This file was automatically generated by GameModManager.";
  content += newline;
  // mods_ is sorted ascending by priority; the file's first line must be the
  // highest priority mod, so iterate in reverse.
  for (auto it = mods_.rbegin(); it != mods_.rend(); ++it) {
    content += it->foreign ? '*' : (it->enabled ? '+' : '-');
    content += it->mod_id;
    content += newline;
  }
  state.failed = !safe_write_file(modlist_path(), content);
  if (state.failed) {
    Logger::instance().error("failed to write modlist: " + modlist_path().string());
  }
}

// --- plugins.txt / loadorder.txt / lockedorder.txt / archives.txt ----------

std::vector<std::string> ProfileManager::read_plugins() const {
  return read_lines(plugins_path());
}
bool ProfileManager::write_plugins(const std::vector<std::string> &plugins) {
  return write_lines(plugins_path(), plugins);
}

std::vector<std::string> ProfileManager::read_load_order() const {
  return read_lines(loadorder_path());
}
bool ProfileManager::write_load_order(const std::vector<std::string> &order) {
  return write_lines(loadorder_path(), order);
}

std::vector<LockedPlugin> ProfileManager::read_locked_order() const {
  std::vector<LockedPlugin> result;
  for (const auto &line : read_lines(lockedorder_path())) {
    const auto sep = line.find('|');
    if (sep == std::string::npos) {
      continue;  // malformed line, skip
    }
    const std::string name = trim(line.substr(0, sep));
    int priority           = 0;
    if (name.empty() || !parse_int(trim(line.substr(sep + 1)), priority)) {
      continue;  // malformed line, skip
    }
    result.push_back({name, priority});
  }
  return result;
}

bool ProfileManager::write_locked_order(const std::vector<LockedPlugin> &locked) {
  std::string content;
  for (const auto &entry : locked) {
    content += entry.name + "|" + std::to_string(entry.priority) + "\n";
  }
  return safe_write_file(lockedorder_path(), content);
}

std::vector<std::string> ProfileManager::read_archives() const {
  return read_lines(archives_path());
}
bool ProfileManager::write_archives(const std::vector<std::string> &archives) {
  return write_lines(archives_path(), archives);
}

}  // namespace engine::profile