#include "engine/game/saves/local_saves.h"

#include "engine/log/logger.h"
#include "engine/profile/safe_write_file.h"

#include <algorithm>
#include <cctype>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>
#include <vector>

namespace fs = std::filesystem;

namespace engine {

namespace {

  // ---------------------------------------------------------------------------
  // Minimal line-preserving INI editor (Qt-free).
  //
  // MO2 uses Win32 GetPrivateProfileStringW / WriteRegistryValue, which operate
  // on plain [Section] key=value text files, rewriting only the touched keys and
  // leaving comments + unrelated keys alone. This is the same contract, enough
  // for the sLocalSavePath / bUseMyGamesDirectory keys we manage. We never
  // rewrite keys we do not own, so a game's other INI content survives.
  // ---------------------------------------------------------------------------

  std::string trim(std::string s) {
    if (s.starts_with("\xef\xbb\xbf"))
      s.erase(0, 3);
    auto first = s.find_first_not_of(" \t\r\n");
    if (first == std::string::npos)
      return {};
    auto last = s.find_last_not_of(" \t\r\n");
    return s.substr(first, last - first + 1);
  }

  bool iequals(std::string a, std::string b) {
    if (a.size() != b.size())
      return false;
    for (size_t i = 0; i < a.size(); ++i) {
      if (std::tolower(static_cast<unsigned char>(a[i])) !=
          std::tolower(static_cast<unsigned char>(b[i])))
        return false;
    }
    return true;
  }

  using Lines = std::vector<std::string>;

  bool read_ini(const fs::path &path, Lines &lines,
                std::optional<std::string> *bytes = nullptr) {
    std::error_code ec;
    auto status = fs::symlink_status(path, ec);
    if (ec == std::errc::no_such_file_or_directory)
      return true;
    if (ec || !fs::is_regular_file(status))
      return false;
    std::ifstream in(path, bytes ? std::ios::binary : std::ios::in);
    if (bytes)
      bytes->emplace();
    std::string line;
    while (std::getline(in, line)) {
      if (bytes) {
        **bytes += line;
        if (!in.eof())
          **bytes += '\n';
      }
      lines.push_back(line);
    }
    return in.eof() && !in.bad();
  }

  std::string ini_get(const Lines &lines, const std::string &section,
                      const std::string &key, bool *ambiguous = nullptr) {
    std::string value;
    bool found = false;
    bool seen_section = false;
    bool in_section = section.empty();
    for (const auto &line : lines) {
      auto t = trim(line);
      if (t.empty() || t[0] == ';' || t[0] == '#')
        continue;
      if (t[0] == '[') {
        auto close = t.find(']');
        if (close == std::string::npos)
          continue;
        auto name  = trim(t.substr(1, close - 1));
        in_section = iequals(name, section);
        if (in_section && seen_section && ambiguous)
          *ambiguous = true;
        seen_section |= in_section;
        continue;
      }
      if (!in_section)
        continue;
      auto eq = t.find('=');
      if (eq == std::string::npos)
        continue;
      auto k = trim(t.substr(0, eq));
      if (!iequals(k, key))
        continue;
      auto v = trim(t.substr(eq + 1));
      // Strip a trailing comment? Win32 does not treat ";" as comment in
      // values; leave the value as-is.
      if (!ambiguous)
        return v;
      if (found)
        *ambiguous = true;
      else
        value = v;
      found = true;
    }
    return value;
  }

  // Set or remove a key. value == "" removes the key line (Win32 NULL-parity).
  // Comments and unrelated lines are preserved byte-for-byte; new keys are
  // inserted after the section header (or appended at the end when the section
  // is new / absent). Rewrites the file only when something changed.
  void ini_set(Lines &lines, const std::string &section, const std::string &key,
               const std::string &value) {
    const bool removing = value.empty();

    // Locate section span.
    int section_header = -1;
    int section_end    = -1;  // index of last line in section (inclusive)
    {
      bool in_section = section.empty();
      for (size_t i = 0; i < lines.size(); ++i) {
        auto t = trim(lines[i]);
        if (t.empty() || t[0] == ';' || t[0] == '#')
          continue;
        if (t[0] == '[') {
          auto close = t.find(']');
          if (close == std::string::npos)
            continue;
          auto name = trim(t.substr(1, close - 1));
          if (in_section) {
            section_end = static_cast<int>(i) - 1;
            break;
          }
          in_section = iequals(name, section);
          if (in_section)
            section_header = static_cast<int>(i);
          continue;
        }
      }
      if (section_header >= 0 && section_end < 0)
        section_end = static_cast<int>(lines.size()) - 1;
    }

    // Remove the existing key line if present (within section or before first
    // header for the global case).
    bool found = false;
    {
      int hi = section_header >= 0 ? section_end : -1;
      std::vector<std::string> kept;
      if (section.empty()) {
        // Global keys: only look at lines before the first section header.
        for (size_t i = 0; i < lines.size(); ++i) {
          auto t = trim(lines[i]);
          if (!t.empty() && t[0] == '[')
            break;
          auto eq = t.find('=');
          if (eq != std::string::npos && iequals(trim(t.substr(0, eq)), key)) {
            found = true;
            continue;
          }
          kept.push_back(lines[i]);
        }
        lines = kept;
      } else if (section_header >= 0) {
        for (int i = 0; i <= hi; ++i) {
          if (i <= section_header) {
            kept.push_back(lines[i]);
            continue;
          }
          auto t  = trim(lines[i]);
          auto eq = t.find('=');
          if (eq != std::string::npos && iequals(trim(t.substr(0, eq)), key)) {
            found = true;
            continue;
          }
          kept.push_back(lines[i]);
        }
        // Append the section tail (lines after section_end).
        for (size_t i = static_cast<size_t>(hi + 1); i < lines.size(); ++i)
          kept.push_back(lines[i]);
        lines = kept;
      }
    }

    if (removing) {
      if (!found)
        return;  // nothing to do
    } else {
      // Build the key line "key=value" (MO2/Win32 format has no spaces).
      std::string kv = key + "=" + value;
      if (found) {
        // Replace the (already removed) key line: we removed it above, so
        // re-insert in the same section position - append after header.
      }
      if (section_header >= 0) {
        auto it = lines.begin() + section_header + 1;
        lines.insert(it, kv);
      } else {
        // New section: append header + key at the end (with a blank line
        // separator for readability, Win32 emits [Section]\nKey=Value).
        if (!lines.empty() && !lines.back().empty())
          lines.push_back("");
        lines.push_back("[" + section + "]");
        lines.push_back(kv);
      }
    }
  }

  std::string ini_bytes(const Lines &lines) {
    std::string content;
    for (const auto &line : lines)
      content += line + "\n";
    return content;
  }

  bool write_ini(const fs::path &path, const Lines &lines) {
    return profile::safe_write_file(path, ini_bytes(lines));
  }

}  // namespace

LocalSaveRedirect::~LocalSaveRedirect() {
  rollback();
}

std::string LocalSaveRedirect::rollback() {
  if (!std::exchange(pending_, false))
    return {};
  std::error_code ec;
  Lines lines;
  std::optional<std::string> current;
  const auto parent = path_.parent_path();
  if (file_matches_ && parent_matches_(parent) && file_matches_(path_) &&
      read_ini(path_, lines, &current) && current == prepared_ &&
      parent_matches_(parent) && file_matches_(path_)) {
    // Restore exact bytes (including a missing final newline) or absence.
    // The persistent backup belongs to the user and survives this rollback.
    if (original_ ? profile::safe_write_file(path_, *original_)
                  : fs::remove(path_, ec) && !ec && sync_replacement_directory(parent))
      return {};
  }
  Logger::instance().error(recovery_);
  return recovery_;
}

// ---------------------------------------------------------------------------
// resolve_local_saves
// ---------------------------------------------------------------------------

LocalSavesConfig resolve_local_saves(const fs::path &my_games_dir,
                                     const fs::path &instance_root,
                                     const std::string &profile_sub_name,
                                     const std::string &ini_file_name, bool enabled) {
  LocalSavesConfig cfg;
  cfg.enabled = enabled;
  if (enabled && (my_games_dir.empty() || instance_root.empty() ||
                  profile_sub_name.empty() || ini_file_name.empty())) {
    cfg.enabled = false;
    Logger::instance().warn(
        "local saves: disabled - missing my_games_dir/instance/profile/ini input");
    return cfg;
  }
  cfg.ini_path          = my_games_dir / ini_file_name;
  cfg.profile_saves_dir = instance_root / "profiles" / profile_sub_name / "saves";
  cfg.backup_path     = instance_root / "profiles" / profile_sub_name / "savepath.ini";
  cfg.local_saves_dir = my_games_dir / kLocalSavesDummy;
  return cfg;
}

// ---------------------------------------------------------------------------
// apply_local_saves (MO2 prepareProfile parity)
// ---------------------------------------------------------------------------

LocalSavesConfig resolve_profile_saves(const fs::path &my_games_dir,
                                       const fs::path &profile_dir,
                                       const std::string &ini_file_name, bool enabled) {
  if (my_games_dir.empty() || profile_dir.empty() || ini_file_name.empty() ||
      fs::path(ini_file_name).has_parent_path() || ini_file_name == "." ||
      ini_file_name == "..")
    return {};
  const auto ini = my_games_dir / ini_file_name;
  auto backup = ini;
  backup += ".gmm-savepath.ini";
  return {enabled, ini, backup, profile_dir / "saves", my_games_dir / kLocalSavesDummy};
}

LocalSavesResult prepare_local_saves(const LocalSavesConfig &cfg) {
  std::string recovery;
  return prepare_local_saves(cfg, {}, recovery);
}

LocalSavesResult prepare_local_saves(const LocalSavesConfig &cfg,
                                     const fs::path &instance_root,
                                     std::string &recovery,
                                     std::shared_ptr<LocalSaveRedirect> *redirect) {
  recovery.clear();
  using Result = LocalSavesResult;
  if (cfg.ini_path.empty() || cfg.backup_path.empty() ||
      cfg.profile_saves_dir.empty() || cfg.local_saves_dir.empty())
    return Result::Error;

  Lines lines;
  std::optional<std::string> before;
  if (!read_ini(cfg.ini_path, lines, redirect && cfg.enabled ? &before : nullptr))
    return Result::Error;
  bool duplicate = false;
  const auto path = ini_get(lines, kLocalSaveSection, kLocalSavesPathKey, &duplicate);
  const auto use = ini_get(lines, kLocalSaveSection, kLocalUseMyGamesKey, &duplicate);
  if (duplicate) {
    recovery = "Duplicate save keys or [General] sections in " + cfg.ini_path.string() +
               ". Resolve the duplicates before retrying launch.";
    return Result::Error;
  }
  const std::string dummy = std::string(kLocalSavesDummy) + "\\";
  const bool local = iequals(path, dummy) || iequals(path, kLocalSavesDummy);
  if (!cfg.enabled && !local)
    return Result::Unchanged;

  std::error_code ec;
  if (cfg.enabled) {
    for (const auto &dir : {cfg.local_saves_dir, cfg.profile_saves_dir}) {
      fs::create_directories(dir, ec);
      if (ec || !fs::is_directory(fs::symlink_status(dir, ec)) || ec)
        return Result::Error;
    }
    if (local && use == "1")
      return Result::Unchanged;
  }

  // Atomic replacement alone would allow overwriting a read-only game INI.
  if (fs::exists(cfg.ini_path, ec) &&
      !std::fstream(cfg.ini_path, std::ios::in | std::ios::out))
    return Result::Error;
  if (ec)
    return Result::Error;

  auto shared_backup = cfg.ini_path;
  shared_backup += ".gmm-savepath.ini";
  const bool shared = cfg.backup_path == shared_backup;
  const auto restore_point = [shared](const std::string &save_path,
                                      const std::string &my_games) {
    Lines original;
    if (shared)
      original.emplace_back("; GameModManager save path backup");
    original.push_back("[" + std::string(kLocalSaveSection) + "]");
    ini_set(original, kLocalSaveSection, kLocalSavesPathKey, save_path);
    ini_set(original, kLocalSaveSection, kLocalUseMyGamesKey, my_games);
    return original;
  };
  auto backup_path = cfg.backup_path;
  const auto ambiguous = [&]() {
    recovery = "Cannot verify the save redirect in " + cfg.ini_path.string() +
               ". Back up the INI and check " + backup_path.string() +
               " before manually restoring [General] sLocalSavePath and "
               "bUseMyGamesDirectory to their original values. Then retry launch.";
    return Result::Error;
  };
  Lines backup;
  if (!read_ini(backup_path, backup))
    return shared && !cfg.enabled ? ambiguous() : Result::Error;
  if (cfg.enabled) {
    if (!local && (shared || !path.empty() || !use.empty())) {
      const auto original = restore_point(path, use);
      // A retry after a failed INI write may already have the same backup.
      if (backup.empty()) {
        if (fs::exists(cfg.backup_path, ec) || ec || !write_ini(cfg.backup_path, original))
          return Result::Error;
      } else if (backup != original) {
        return Result::Error;
      }
    }
    ini_set(lines, kLocalSaveSection, kLocalSavesPathKey, dummy);
    ini_set(lines, kLocalSaveSection, kLocalUseMyGamesKey, "1");
  } else {
    // The old launcher always used Default, even for another active profile.
    // Never infer the instance from a potentially relocated profile directory.
    const bool legacy = shared && backup.empty();
    if (legacy) {
      if (fs::exists(backup_path, ec) || ec || instance_root.empty())
        return ambiguous();
      const auto profiles = instance_root / "profiles";
      const auto dir = profiles / "Default";
      backup_path = dir / "savepath.ini";
      for (const auto &parent : {instance_root, profiles, dir}) {
        if (!fs::is_directory(fs::symlink_status(parent, ec)) || ec)
          return ambiguous();
      }
      if (!read_ini(backup_path, backup))
        return ambiguous();
    }
    // Both writers set this pair together. A changed flag or duplicate keys
    // make it unsafe to replace the user's current settings.
    if (shared && use != "1")
      return ambiguous();
    const auto old_path = ini_get(backup, kLocalSaveSection, kLocalSavesPathKey, &duplicate);
    const auto old_use = ini_get(backup, kLocalSaveSection, kLocalUseMyGamesKey, &duplicate);
    if (duplicate)
      return ambiguous();
    if (legacy) {
      // The old append-only writer emitted exactly one path-first record.
      // Multiple records, absent paths and redirects cannot identify an original.
      Lines record{"[General]", std::string(kLocalSavesPathKey) + "=" + old_path};
      if (!old_use.empty())
        record.push_back(std::string(kLocalUseMyGamesKey) + "=" + old_use);
      if (backup != record || old_path.empty() || iequals(old_path, dummy) ||
          iequals(old_path, kLocalSavesDummy))
        return ambiguous();
    } else if (shared && backup != restore_point(old_path, old_use)) {
      return ambiguous();
    }
    Lines current;
    if (!read_ini(cfg.ini_path, current) || current != lines)
      return ambiguous();
    ini_set(lines, kLocalSaveSection, kLocalSavesPathKey, old_path);
    ini_set(lines, kLocalSaveSection, kLocalUseMyGamesKey, old_use);
  }
  if (redirect && cfg.enabled) {
    auto change = std::make_shared<LocalSaveRedirect>();
    change->path_ = cfg.ini_path;
    change->parent_matches_ = pin_directory(cfg.ini_path.parent_path());
    change->prepared_ = ini_bytes(lines);
    change->recovery_ = "Cannot confirm restoration of " + cfg.ini_path.string() +
                        ". After all game processes exit, check the save settings "
                        "and any backup at " + cfg.backup_path.string() + ".";
    Lines check;
    std::optional<std::string> current;
    if (!change->parent_matches_ || !read_ini(cfg.ini_path, check, &current) ||
        current != before || !change->parent_matches_(cfg.ini_path.parent_path()))
      return ambiguous();
    change->original_ = std::move(before);
    const auto written = profile::safe_write_file_result(cfg.ini_path, change->prepared_);
    if (written == profile::SafeWriteResult::NotReplaced)
      return Result::Error;
    change->pending_ = true;
    change->file_matches_ = pin_save_redirect(cfg.ini_path);
    if (!change->file_matches_ || written != profile::SafeWriteResult::Replaced) {
      recovery = change->rollback();
      return Result::Error;
    }
    *redirect = std::move(change);
  } else if (!write_ini(cfg.ini_path, lines)) {
    return Result::Error;
  }
  if (!cfg.enabled && !backup.empty()) {
    Lines current;
    if (!read_ini(backup_path, current) || current != backup)
      return Result::Error;
    fs::remove(backup_path, ec);
    if (ec)
      return Result::Error;
  }
  return Result::Changed;
}

bool apply_local_saves(const LocalSavesConfig &cfg) {
  return prepare_local_saves(cfg) == LocalSavesResult::Changed;
}

// ---------------------------------------------------------------------------
// local_saves_mount
// ---------------------------------------------------------------------------

std::pair<fs::path, fs::path> local_saves_mount(const LocalSavesConfig &cfg) {
  if (!cfg.enabled || cfg.profile_saves_dir.empty() || cfg.local_saves_dir.empty())
    return {};
  // {source = real profile saves dir, target = game-facing My Games dummy dir}
  return {cfg.profile_saves_dir, cfg.local_saves_dir};
}

}  // namespace engine
