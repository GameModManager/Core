#include "engine/profile/profile.h"

#include "engine/log/logger.h"
#include "engine/profile/safe_write_file.h"

#include <QString>

#include <algorithm>
#include <charconv>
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

  bool missing(const std::filesystem::path &path) {
    std::error_code ec;
    const auto status = std::filesystem::symlink_status(path, ec);
    if (status.type() == std::filesystem::file_type::not_found)
      return true;
    if (ec)
      Logger::instance().error("Cannot inspect " + path.string() + ": " + ec.message());
    return false;
  }

  bool read_file(const std::filesystem::path &path, std::string &content) {
    if (missing(path))
      return true;
    std::error_code ec;
    if (!std::filesystem::is_regular_file(path, ec)) {
      Logger::instance().error("Cannot read profile file " + path.string());
      return false;
    }
    std::ifstream in(path, std::ios::binary);
    char buffer[8192];
    while (in) {
      in.read(buffer, sizeof(buffer));
      content.append(buffer, static_cast<size_t>(in.gcount()));
    }
    if (in.eof() && !in.bad())
      return true;
    Logger::instance().error("Cannot read " + path.string());
    return false;
  }

  bool parse_int(const std::string &s, int &out) {
    if (s.empty())
      return false;
    const auto *begin = s.data();
    const auto *end = begin + s.size();
    if (*begin == '+') {
      ++begin;
      if (begin == end || *begin == '-')
        return false;
    }
    const auto result = std::from_chars(begin, end, out);
    return result.ec == std::errc{} && result.ptr == end;
  }

  // Root keys only. Stop at the first header so named (including repeated)
  // sections, comments, unknown lines and quoted text survive byte-for-byte.
  struct RootValue {
    size_t offset;
    size_t length;
    bool found;
  };

  RootValue root_value(const std::string &ini, const std::string &key) {
    size_t pos = ini.compare(0, 3, "\xEF\xBB\xBF") == 0 ? 3 : 0;
    while (pos < ini.size()) {
      const auto newline = ini.find('\n', pos);
      const auto line = ini.substr(pos, newline - pos);
      const auto first = line.find_first_not_of(" \t\r");
      if (first != std::string::npos && line[first] == '[')
        break;
      const auto sep = line.find_first_of("=:");
      if (sep != std::string::npos && line[first] != ';' && line[first] != '#' &&
          trim(line.substr(0, sep)) == key) {
        size_t start = sep + 1;
        while (start < line.size() && (line[start] == ' ' || line[start] == '\t'))
          ++start;
        bool quoted = false;
        size_t end = start;
        for (; end < line.size(); ++end) {
          if (quoted && line[end] == '\\' && end + 1 < line.size())
            ++end;
          else if (line[end] == '"')
            quoted = !quoted;
          else if (!quoted && (line[end] == ';' || line[end] == '#'))
            break;
        }
        return {pos + start, trim(line.substr(start, end - start)).size(), true};
      }
      pos = newline == std::string::npos ? ini.size() : newline + 1;
    }
    return {pos, 0, false};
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
    std::string content;
    if (!read_file(path, content))
      return lines;
    std::istringstream stream(content);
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
  };

  struct LiveProfiles {
    // Registration and path-based flushes hold lifetime. A delayed writer
    // must still be able to look up its state while a flush waits for it.
    std::mutex lifetime;
    std::mutex lookup;
    std::unordered_map<ProfileManager *, WriterState> managers;

    // References survive rehash. The destructor drains the writer before
    // erasing its entry. The manager's mods_mutex_ guards the line ending.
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
    : directory_(std::move(directory)), modlist_writer_([this] {
        try {
          do_write_modlist();
        } catch (...) {
          // DelayedFileWriter logs exceptions. Copies and launches also need
          // to see the failure before they consume the on-disk state.
          std::lock_guard lock(mods_mutex_);
          write_failed_ = true;
          throw;
        }
      }, modlist_delay) {
  settings_readable_ = read_file(settings_path(), ini_);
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
  for (const auto &entry : profiles.managers) {
    auto *profile = entry.first;
    std::error_code ec;
    if (!std::filesystem::equivalent(profile->directory_, directory, ec)) {
      if (ec && ec != std::errc::no_such_file_or_directory)
        return false;
      continue;
    }
    profile->write_modlist_now();
    std::lock_guard mods_lock(profile->mods_mutex_);
    if (profile->write_failed_)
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
  cancel_modlist_write();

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
  if (missing(settings_path())) {
    set_local_saves(false);
    set_local_settings(false);
    set_automatic_archive_invalidation(false);
    if (save_settings()) {
      generated.push_back("settings.ini");
    }
  }

  // modlist.txt - create empty when missing.
  if (missing(modlist_path())) {
    if (safe_write_file(modlist_path(), "")) {
      generated.push_back("modlist.txt");
    } else {
      Logger::instance().error("repair: failed to create modlist.txt: " +
                               modlist_path().string());
    }
  }

  // archives.txt - create empty when missing.
  if (missing(archives_path())) {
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
  const auto field = root_value(ini_, key);
  auto value = ini_.substr(field.offset, field.length);
  if (value.size() >= 2 && value.front() == '"' && value.back() == '"')
    return value.substr(1, value.size() - 2);
  return value;
}

void ProfileManager::set_setting(const std::string &key, const std::string &value) {
  const auto field = root_value(ini_, key);
  if (field.found) {
    if (get_setting(key) != value)
      ini_.replace(field.offset, field.length, value);
    return;
  }
  const std::string eol = ini_.find("\r\n") == std::string::npos ? "\n" : "\r\n";
  const bool needs_break = field.offset && ini_[field.offset - 1] != '\n' &&
                           ini_.compare(0, field.offset, "\xEF\xBB\xBF") != 0;
  ini_.insert(field.offset, (needs_break ? eol : "") + key + "=" + value + eol);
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
  return archive_invalidation_preference().value_or(false);
}
std::optional<bool> ProfileManager::archive_invalidation_preference() const {
  const auto value = get_setting("AutomaticArchiveInvalidation");
  if (value == "true" || value == "1")
    return true;
  if (value == "false" || value == "0")
    return false;
  return std::nullopt;
}
void ProfileManager::set_automatic_archive_invalidation(bool value) {
  set_setting_bool("AutomaticArchiveInvalidation", value);
}

void ProfileManager::set_root_setting(const std::string &key,
                                      const std::string &value) {
  set_setting(key, value);
}

bool ProfileManager::reload_settings() {
  std::string refreshed;
  settings_readable_ = read_file(settings_path(), refreshed);
  if (settings_readable_)
    ini_ = std::move(refreshed);
  return settings_readable_;
}

bool ProfileManager::save_settings() {
  if (!settings_readable_ || !safe_write_file(settings_path(), ini_)) {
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
  import_modlist(known_mods, foreign_mods, true);
}

void ProfileManager::load_for_launch(const std::vector<std::string> &known_mods) {
  import_modlist(known_mods, {}, false);
}

void ProfileManager::import_modlist(const std::vector<std::string> &known_mods,
                                    const std::vector<std::string> &foreign_mods,
                                    bool persist) {
  write_modlist_now();
  std::lock_guard io(modlist_io_mutex_);
  {
    std::lock_guard lock(mods_mutex_);
    if (write_failed_)
      return;  // Keep the unsaved choices available for retry.
  }
  std::string content;
  if (!read_file(modlist_path(), content)) {
    std::lock_guard lock(mods_mutex_);
    modlist_loaded_ = false;
    return;
  }
  auto file_entries = parse_modlist(content);
  std::unordered_set<std::string> foreign_set(foreign_mods.begin(), foreign_mods.end());
  std::unordered_set<std::string> installed(known_mods.begin(), known_mods.end());
  // Only rename a one-to-one managed match. Never merge two distinct
  // folders on a case-sensitive filesystem or guess between saved choices.
  std::unordered_map<std::string, std::vector<std::string>> candidates;
  std::unordered_map<std::string, size_t> saved;
  for (const auto &id : installed)
    candidates[folded_mod_id(id)].push_back(id);
  for (const auto &entry : file_entries)
    ++saved[folded_mod_id(entry.mod_id)];
  bool modified = false;
  for (auto &entry : file_entries) {
    if (entry.foreign || installed.count(entry.mod_id))
      continue;
    const auto key = folded_mod_id(entry.mod_id);
    const auto it = candidates.find(key);
    if (it == candidates.end())
      continue;  // Uninstalled. Keep its saved state and relative priority.
    const auto &matches = it->second;
    if (matches.size() != 1 || saved[key] != 1) {
      Logger::instance().warn("Ambiguous modlist case match for " + entry.mod_id);
      std::lock_guard lock(mods_mutex_);
      modlist_loaded_ = false;
      return;
    }
    if (!foreign_set.count(matches.front())) {
      entry.mod_id = matches.front();
      modified = true;
    }
  }
  const int num_file = static_cast<int>(file_entries.size());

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
  int next_high = num_file;
  int next_low  = -1;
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

  const auto newline = content.find('\n');

  // Rebuild mods_ sorted by priority ascending.
  std::lock_guard lock(mods_mutex_);
  live_profiles().state(this).crlf =
      newline == std::string::npos || (newline > 0 && content[newline - 1] == '\r');
  modlist_loaded_ = true;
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
  if (modified && persist) {
    modlist_writer_.write();
  }
}

bool ProfileManager::modlist_ready() const {
  std::lock_guard lock(mods_mutex_);
  return modlist_loaded_ && !write_failed_;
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
  {
    std::lock_guard lock(mods_mutex_);
    for (auto &m : mods_) {
      if (m.mod_id == mod_id) {
        if (m.enabled != enabled) {
          m.enabled = enabled;
          modlist_writer_.write();
        }
        return;
      }
    }
  }
  Logger::instance().warn("Unknown profile mod: " + mod_id);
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
  {
    std::lock_guard lock(mods_mutex_);
    if (write_failed_)
      modlist_writer_.write();
  }
  modlist_writer_.write_immediately();
}
bool ProfileManager::flush_modlist_checked() {
  write_modlist_now();
  std::lock_guard lock(mods_mutex_);
  return !write_failed_;
}
void ProfileManager::cancel_modlist_write() {
  modlist_writer_.cancel();
  std::lock_guard lock(mods_mutex_);
  write_failed_ = false;
}

void ProfileManager::do_write_modlist() {
  std::lock_guard io(modlist_io_mutex_);
  std::vector<ModListEntry> snapshot;
  const char *newline;
  {
    std::lock_guard lock(mods_mutex_);
    if (!modlist_loaded_)
      return;
    snapshot = mods_;
    newline = live_profiles().state(this).crlf ? "\r\n" : "\n";
  }

  std::string content = "# This file was automatically generated by GameModManager.";
  content += newline;
  // mods_ is sorted ascending by priority; the file's first line must be the
  // highest priority mod, so iterate in reverse.
  for (auto it = snapshot.rbegin(); it != snapshot.rend(); ++it) {
    content += it->foreign ? '*' : (it->enabled ? '+' : '-');
    content += it->mod_id;
    content += newline;
  }
  std::error_code ec;
  const bool ok = std::filesystem::is_directory(directory_, ec) &&
                  safe_write_file(modlist_path(), content);
  {
    std::lock_guard lock(mods_mutex_);
    write_failed_ = !ok;
  }
  if (!ok) {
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
