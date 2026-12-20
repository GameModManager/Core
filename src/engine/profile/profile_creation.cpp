#include "engine/profile/profile_creation.h"

#include "engine/log/logger.h"
#include "platform/platform.h"
#include "engine/profile/profile.h"
#include "engine/profile/safe_write_file.h"

#include <QString>

#include <algorithm>
#include <fstream>
#include <limits>
#include <optional>
#include <sstream>
#include <system_error>
#include <utility>

namespace engine::profile {

namespace {

  // Remove a partially-created profile directory, logging the failure. Never
  // throws (error_code overloads).
  void cleanup_failed(const std::filesystem::path &dir) {
    std::error_code ec;
    std::filesystem::remove_all(dir, ec);
    if (ec) {
      Logger::instance().error("failed to clean up profile directory " + dir.string() +
                               ": " + ec.message());
    }
  }

  // True when `path` names a game INI inside a profile directory - any *.ini
  // other than the profile's own settings.ini (MO2's findProfileSettings
  // detects local settings by the presence of the game's INI files).
  bool is_game_ini(const std::filesystem::path &path) {
    return path.extension() == ".ini" && path.filename() != "settings.ini";
  }

  // MO2's findProfileSettings, reduced to what the engine can observe without
  // a game plugin: a saves/ subdir implies LocalSaves=true, a _saves subdir
  // implies false; a game INI file in the profile implies LocalSettings=true.
  // The caller writes the defaults first, then this overrides what the
  // directory state proves (MO2 only detects when the setting is unset, which
  // is the case for a fresh profile).
  void detect_local_settings(ProfileManager &profile) {
    const auto dir = profile.directory();

    if (std::filesystem::is_directory(dir / "saves")) {
      profile.set_local_saves(true);
    } else if (std::filesystem::is_directory(dir / "_saves")) {
      profile.set_local_saves(false);
    }

    bool has_game_ini = false;
    std::error_code ec;
    for (std::filesystem::directory_iterator it(dir, ec), end; !ec && it != end;
         it.increment(ec)) {
      if (is_game_ini(it->path())) {
        has_game_ini = true;
        break;
      }
    }
    if (has_game_ini) {
      profile.set_local_settings(true);
    }
  }

  // Check each component before descending. Normalizing first could hide an
  // escape through a link followed by "..". Reject chains and dangling links.
  bool independent_link(const std::filesystem::path &root,
                        const std::filesystem::path &link,
                        const std::filesystem::path &destination) {
    namespace fs = std::filesystem;
    if (destination.empty() || destination.has_root_path())
      return false;
    auto current = link.parent_path();
    std::error_code ec;
    bool directory = true;
    for (const auto &part : destination) {
      if (!directory)
        return false;
      if (part == "..") {
        if (current == root)
          return false;
        current = current.parent_path();
      } else if (part != "." && !part.empty()) {
        current /= part;
        const auto status = fs::symlink_status(current, ec);
        directory = fs::is_directory(status);
        if (ec || (!fs::is_regular_file(status) && !directory))
          return false;
      }
    }
    // A link to an ancestor would create a recursive save tree.
    for (auto parent = link.parent_path();; parent = parent.parent_path()) {
      if (current == parent)
        return false;
      if (parent == root)
        break;
      if (parent == parent.root_path())
        return false;
    }
    return true;
  }

  QString profile_key(const std::string &name) {
    return QString::fromStdString(name).normalized(QString::NormalizationForm_C)
        .toCaseFolded();
  }

  bool fail(std::string *error, const std::string &message) {
    if (error)
      *error = message;
    return false;
  }

  // A missing file uses defaults. A dangling link, non-file, failed open or
  // short read must never be treated as an empty profile.
  bool readable_if_present(const std::filesystem::path &path, std::string *error) {
    std::error_code ec;
    const auto status = std::filesystem::symlink_status(path, ec);
    if (status.type() == std::filesystem::file_type::not_found &&
        (!ec || ec == std::errc::no_such_file_or_directory))
      return true;
    if (!ec && std::filesystem::is_regular_file(path, ec)) {
      std::ifstream in(path, std::ios::binary);
      char buffer[8192];
      while (in.read(buffer, sizeof(buffer))) {
      }
      if (in.eof() && !in.bad())
        return true;
    }
    return fail(error, "cannot read profile state: " + path.string());
  }

  // Include files and dangling links in the collision check. Only a successful
  // exclusive mkdir gives the caller ownership for cleanup_failed().
  bool prepare_target(const std::filesystem::path &root, const std::string &name,
                      bool create, std::string *error, const std::string &ignore = {}) {
    std::error_code ec;
    if (create && !root.empty())
      std::filesystem::create_directories(root, ec);
    if (ec)
      return fail(error, "cannot create profiles directory: " + ec.message());

    const auto key = profile_key(name);
    for (std::filesystem::directory_iterator it(root, ec), end; !ec && it != end;
         it.increment(ec)) {
      if (it->path().filename().string() != ignore &&
          profile_key(it->path().filename().string()) == key)
        return fail(error, "profile \"" + name + "\" already exists");
    }
    if (ec)
      return fail(error, "cannot inspect profiles directory: " + ec.message());
    if (create && !std::filesystem::create_directory(root / name, ec))
      return fail(error, ec ? "cannot create profile: " + ec.message()
                            : "profile already exists");
    return true;
  }

}  // namespace

bool profile_settings_readable(const std::filesystem::path &dir, std::string *error) {
  std::error_code ec;
  if (!std::filesystem::is_directory(dir, ec))
    return fail(error, "cannot access profile directory: " + dir.string());
  return readable_if_present(dir / "settings.ini", error);
}

bool profile_state_readable(const std::filesystem::path &dir, std::string *error) {
  if (!profile_settings_readable(dir, error))
    return false;
  for (const auto *file : {"modlist.txt", "archives.txt",
                           "plugins.txt", "loadorder.txt", "lockedorder.txt"}) {
    if (!readable_if_present(dir / file, error))
      return false;
  }
  return true;
}

bool is_valid_profile_name(const std::string &name, std::string *error) {
  if (name.empty())
    return fail(error, "profile name is empty");
  if (name.size() > 255)
    return fail(error, "profile name exceeds 255 UTF-8 bytes");
  if (name.front() == '.' || name.back() == '.' || name.back() == ' ')
    return fail(error, "profile name cannot start with a dot or end in a dot or space");
  if (name.find_first_of("<>:\"/\\|?*") != std::string::npos)
    return fail(error, "profile name contains a reserved filename character");

  const auto text = QString::fromStdString(name);
  if (text.toStdString() != name)
    return fail(error, "profile name must be valid UTF-8");
  for (const auto ch : text) {
    if (ch.category() == QChar::Other_Control)
      return fail(error, "profile name contains a control character");
  }

  // Windows reserves device names even with an extension or superscript digit.
  const auto stem = text.section('.', 0, 0).trimmed().toUpper();
  if (stem == "CON" || stem == "PRN" || stem == "AUX" || stem == "NUL" ||
      stem == "CONIN$" || stem == "CONOUT$" ||
      (stem.size() == 4 && (stem.startsWith("COM") || stem.startsWith("LPT")) &&
       QStringLiteral("123456789¹²³").contains(stem.back())))
    return fail(error, "profile name is a reserved device name");
  return true;
}

std::filesystem::path resolve_profile_directory(const std::filesystem::path &root,
                                                const std::string &name,
                                                std::string *error, bool allow_missing) {
  std::filesystem::path fallback;
  if (root.empty() || name.empty() || name == "." || name == ".." ||
      std::filesystem::path(name).has_parent_path() || name.find('\0') != std::string::npos) {
    fail(error, "invalid profile directory");
    return {};
  }
  std::error_code ec;
  const auto status = std::filesystem::symlink_status(root, ec);
  if (allow_missing && status.type() == std::filesystem::file_type::not_found &&
      (!ec || ec == std::errc::no_such_file_or_directory))
    return root / name;
  bool ambiguous = false;
  const auto key = profile_key(name);
  for (std::filesystem::directory_iterator it(root, ec), end; !ec && it != end;
       it.increment(ec)) {
    const auto candidate = it->path().filename().string();
    if (profile_key(candidate) != key)
      continue;
    if (!it->is_directory(ec)) {
      if (ec)
        break;
      if (candidate == name) {
        fail(error, "profile path is not a directory: " + name);
        return {};
      }
      continue;
    }
    if (candidate == name)
      return it->path();
    ambiguous = !fallback.empty();
    fallback = it->path();
  }
  if (ec)
    fail(error, "cannot inspect profile directory: " + ec.message());
  else if (ambiguous)
    fail(error, "ambiguous profile name: " + name);
  else if (fallback.empty() && allow_missing)
    return root / name;
  else if (fallback.empty())
    fail(error, "profile \"" + name + "\" does not exist");
  else
    return fallback;
  return {};
}

ProfileCreationResult create_fresh_profile(const std::filesystem::path &profiles_dir,
                                           const std::string &name,
                                           ProfileGameInitFn game_init,
                                           const ProfileSeed *seed) {
  ProfileCreationResult result;

  std::string name_error;
  if (!is_valid_profile_name(name, &name_error)) {
    result.error = name_error;
    return result;
  }

  const auto target = profiles_dir / name;
  if (!prepare_target(profiles_dir, name, true, &result.error))
    return result;

  // Create the base files. Empty modlist.txt / archives.txt first (MO2's
  // touchFile), then let the game plugin initialize game-specific files,
  // then detect LocalSaves/LocalSettings from the resulting directory
  // state, then write settings.ini with the detected values.
  if (!safe_write_file(target / "modlist.txt", "")) {
    result.error = "failed to create modlist.txt in " + target.string();
    Logger::instance().error(result.error);
    cleanup_failed(target);
    return result;
  }
  if (!safe_write_file(target / "archives.txt", "")) {
    result.error = "failed to create archives.txt in " + target.string();
    Logger::instance().error(result.error);
    cleanup_failed(target);
    return result;
  }

  if (game_init) {
    game_init(target);
  }

  if (!profile_settings_readable(target, &result.error)) {
    cleanup_failed(target);
    return result;
  }
  ProfileManager profile(target);
  // Defaults first (MO2's useDefaultSettings / PREFER_DEFAULTS), then
  // auto-detection overrides what the directory state proves.
  profile.set_local_saves(false);
  profile.set_local_settings(false);
  profile.set_automatic_archive_invalidation(false);
  detect_local_settings(profile);

  if (seed) {
    profile.set_local_settings(seed->local_settings);
    profile.set_local_saves(seed->local_saves);
    profile.set_automatic_archive_invalidation(seed->archive_invalidation);
  }

  if (!profile.save_settings()) {
    result.error = "failed to write settings.ini in " + target.string();
    cleanup_failed(target);
    return result;
  }

  result.success   = true;
  result.directory = target;
  return result;
}

ProfileCreationResult copy_profile(const std::filesystem::path &profiles_dir,
                                   const std::string &new_name,
                                   const std::filesystem::path &source_dir) {
  ProfileCreationResult result;

  std::string name_error;
  if (!is_valid_profile_name(new_name, &name_error)) {
    result.error = name_error;
    return result;
  }

  namespace fs = std::filesystem;
  std::error_code ec;
  auto source = fs::absolute(source_dir, ec);
  if (!source.has_filename())
    source = source.parent_path();
  if (ec || !fs::is_directory(fs::symlink_status(source, ec))) {
    result.error = "source profile is not a plain directory: " + source_dir.string();
    return result;
  }

  const auto target = profiles_dir / new_name;
  source = fs::canonical(source, ec);
  if (ec) {
    result.error = "cannot resolve source profile: " + ec.message();
    return result;
  }
  if (!ProfileManager::flush_for_copy(source)) {
    result.error = "failed to synchronize modlist.txt in " + source.string();
    return result;
  }

  // Inspect the entire tree before publishing anything. The iterator never
  // follows directory links. Recreate validated links from their original text.
  struct Entry {
    fs::path relative;
    fs::path link;
    bool directory;
  };
  std::vector<Entry> entries;
  for (fs::recursive_directory_iterator it(source, ec), end; !ec && it != end;
       it.increment(ec)) {
    const auto &path = it->path();
    const auto status = it->symlink_status(ec);
    if (ec)
      break;
    Entry entry{path.lexically_relative(source), {}, fs::is_directory(status)};
    if (fs::is_symlink(status)) {
      entry.link = fs::read_symlink(path, ec);
      if (ec || entry.relative == "settings.ini" ||
          !independent_link(source, path, entry.link)) {
        result.error = "cannot independently copy profile link " + path.string();
        return result;
      }
    } else if (!entry.directory && !fs::is_regular_file(status)) {
      result.error = "unsupported profile entry " + path.string();
      return result;
    }
    entries.push_back(std::move(entry));
  }
  if (ec) {
    result.error = "failed to inspect profile " + source.string() + ": " + ec.message();
    return result;
  }
  const auto absolute_root = std::filesystem::absolute(profiles_dir, ec);
  if (ec) {
    result.error = "cannot resolve profiles directory: " + ec.message();
    return result;
  }
  const auto parent = std::filesystem::weakly_canonical(absolute_root, ec);
  if (ec || std::mismatch(source.begin(), source.end(), parent.begin(), parent.end())
                    .first == source.end()) {
    result.error = "cannot copy a profile into itself";
    return result;
  }
  if (!prepare_target(profiles_dir, new_name, true, &result.error))
    return result;

  for (const auto &entry : entries) {
    const auto dest = target / entry.relative;
    if (!entry.link.empty())
      continue;
    if (entry.directory)
      fs::create_directory(dest, ec);
    else
      fs::copy_file(source / entry.relative, dest, ec);
    if (ec) {
      result.error = "failed to copy " + entry.relative.string() + ": " + ec.message();
      cleanup_failed(target);
      return result;
    }
  }

  if (!profile_settings_readable(target, &result.error)) {
    cleanup_failed(target);
    return result;
  }

  // Update the identity before installing links, so the settings writer
  // cannot open a copied link as its temporary file.
  ProfileManager profile(target);
  profile.set_root_setting("ProfileName", new_name);
  if (!profile.save_settings()) {
    result.error = "failed to update settings.ini in " + target.string();
    cleanup_failed(target);
    return result;
  }

  for (const auto &entry : entries) {
    if (entry.link.empty())
      continue;
    fs::create_symlink(entry.link, target / entry.relative, ec);
    if (ec) {
      result.error = "failed to copy link " + entry.relative.string() + ": " + ec.message();
      cleanup_failed(target);
      return result;
    }
  }

  result.success   = true;
  result.directory = target;
  return result;
}

namespace {

  std::string trim(const std::string &s) {
    const auto first = s.find_first_not_of(" \t\r\n");
    if (first == std::string::npos)
      return {};
    return s.substr(first, s.find_last_not_of(" \t\r\n") - first + 1);
  }

  struct RenameSettings {
    bool present;
    std::string bytes;

    bool operator==(const RenameSettings &) const = default;
  };

  // A missing file is valid. An unreadable file or a short read is not.
  std::optional<RenameSettings> read_rename_settings(const std::filesystem::path &path) {
    namespace fs = std::filesystem;
    std::error_code ec;
    const auto status = fs::symlink_status(path, ec);
    if (status.type() == fs::file_type::not_found &&
        (!ec || ec == std::errc::no_such_file_or_directory))
      return RenameSettings{false, {}};
    if (!fs::is_regular_file(status))
      return std::nullopt;

    const auto size = fs::file_size(path, ec);
    if (ec || size > std::numeric_limits<std::streamsize>::max() ||
        size > std::string{}.max_size())
      return std::nullopt;
    std::ifstream in(path, std::ios::binary);
    if (!in)
      return std::nullopt;
    std::string bytes(static_cast<std::size_t>(size), '\0');
    if (!in.read(bytes.data(), static_cast<std::streamsize>(size)) ||
        in.peek() != std::char_traits<char>::eof() || in.bad())
      return std::nullopt;
    return RenameSettings{true, std::move(bytes)};
  }

  // Match ProfileManager's root key syntax without reserializing other lines.
  std::string renamed_settings(std::string bytes, const std::string &name) {
    const std::string entry = "ProfileName=" + name;
    for (std::size_t pos = 0; pos < bytes.size();) {
      const auto end = bytes.find('\n', pos);
      const auto line = bytes.substr(pos, end - pos);
      const auto text = trim(line);
      if (text.starts_with('[') && text.find(']') != std::string::npos)
        break;
      auto sep = text.find('=');
      if (sep == std::string::npos)
        sep = text.find(':');
      if (sep != std::string::npos && trim(text.substr(0, sep)) == "ProfileName") {
        bytes.replace(pos, line.size() - (line.back() == '\r'), entry);
        return bytes;
      }
      if (end == std::string::npos)
        break;
      pos = end + 1;
    }
    return entry + (bytes.find("\r\n") == std::string::npos ? "\n" : "\r\n") + bytes;
  }

}  // namespace

bool rename_profile(const std::filesystem::path &profiles_dir,
                    const std::string &old_name, const std::string &new_name,
                    std::string *error) {
  namespace fs = std::filesystem;
  if (!is_valid_profile_name(old_name, error) || !is_valid_profile_name(new_name, error))
    return false;

  const auto fail = [&](const std::string &message) {
    Logger::instance().error(message);
    if (error)
      *error = message;
    return false;
  };
  const auto source = resolve_profile_directory(profiles_dir, old_name, error);
  if (source.empty())
    return false;
  const auto target = profiles_dir / new_name;
  if (fs::path(old_name).has_root_path() || fs::path(new_name).has_root_path())
    return fail("invalid profile path");

  std::error_code ec;

  if (source.filename().string() != old_name)
    return fail("rename requires an exact profile directory");
  if (!profile_settings_readable(source, error) ||
      !prepare_target(profiles_dir, new_name, false, error, old_name))
    return false;
  if (!fs::is_directory(fs::symlink_status(source, ec)))
    return fail("invalid source profile directory " + source.string());

  // Only an alias of the source directory can be an occupied destination.
  // Never follow a symlink, including a dangling one, as a free slot.
  const auto destination = fs::symlink_status(target, ec);
  const bool alias = fs::is_directory(destination) && fs::equivalent(source, target, ec);
  if (destination.type() != fs::file_type::not_found && (!alias || source == target))
    return fail("profile \"" + new_name + "\" already exists or is inaccessible");

  if (new_name.find_first_of("\r\n") != std::string::npos)
    return fail("profile name must not contain line breaks");
  const auto settings = source / "settings.ini";
  const auto original = read_rename_settings(settings);
  if (!original)
    return fail("cannot completely read " + settings.string());
  const auto updated = renamed_settings(original->bytes, new_name);

  auto current = source;
  const auto move_to = [&](const fs::path &path) {
    ec = engine::rename_no_replace(current, path);
    if (ec)
      return false;
    current = path;
    return true;
  };

  // Case-insensitive filesystems may treat a direct rename as a no-op.
  // Use the same intermediate slot in reverse when undoing the rename.
  fs::path intermediate;
  if (alias) {
    for (int attempt = 0; attempt < 100; ++attempt) {
      intermediate = profiles_dir / (".profile-rename-" + std::to_string(attempt));
      if (move_to(intermediate))
        break;
      if (ec != std::errc::file_exists)
        break;
    }
    if (current == source)
      return fail("cannot stage profile rename at " + intermediate.string() + ": " +
                  ec.message());
  }
  const auto rollback = [&](std::string message) {
    if ((alias && current == target && !move_to(intermediate)) || !move_to(source))
      message += "; could not restore " + source.string() + ": " + ec.message() +
                 ". Recover profile from " + current.string();
    return fail(message);
  };
  if (!move_to(target)) {
    const auto message = "failed to rename profile to " + target.string() + ": " +
                         ec.message();
    return alias ? rollback(message) : fail(message);
  }

  const auto published = target / "settings.ini";
  if (read_rename_settings(published) != original)
    return rollback("settings changed or became unreadable during rename at " +
                    target.string() + "; no settings written");
  if (original->bytes == updated || safe_write_file(published, updated))
    return true;

  // safe_write_file can fail during directory sync AFTER atomic replacement.
  // Only restore the directory when the original state is positively known.
  const auto observed = read_rename_settings(published);
  if (observed == original)
    return rollback("failed to update " + published.string());
  if (observed && observed->present && observed->bytes == updated)
    return fail("Profile renamed to " + target.string() +
                " but settings durability could not be confirmed. Back up " +
                published.string() + " and verify ProfileName after reopening.");
  return fail("Profile remains at " + target.string() +
              ". Could not confirm settings update. Back up the directory and verify "
              "the root ProfileName in " + published.string() + " is " + new_name +
              " before using the profile.");
}

std::vector<std::string> list_profiles(const std::filesystem::path &profiles_dir) {
  std::vector<std::string> names;
  std::error_code ec;
  for (std::filesystem::directory_iterator it(profiles_dir, ec), end; !ec && it != end;
       it.increment(ec)) {
    if (it->is_directory(ec) && !ec) {
      names.push_back(it->path().filename().string());
    }
  }
  std::sort(names.begin(), names.end());
  return names;
}

namespace {

  // Read a whole file. std::nullopt means the file could NOT be read, which is
  // different from a file that is empty: an unreadable modlist is a profile we
  // failed to update, an empty one simply cannot mention the mod.
  std::optional<std::string> read_whole_file(const std::filesystem::path &path) {
    std::ifstream in(path, std::ios::binary);
    if (!in)
      return std::nullopt;
    std::string content;
    char buffer[8192];
    while (in.read(buffer, sizeof buffer)) {
      content.append(buffer, sizeof buffer);
    }
    if (in.bad() || !in.eof())
      return std::nullopt;
    content.append(buffer, static_cast<std::size_t>(in.gcount()));
    return content;
  }

}  // namespace

ModRenamePlan prepare_mod_rename(const std::filesystem::path &profiles_dir,
                                  const ModRename &rename) {
  namespace fs = std::filesystem;
  ModRenamePlan result;
  if (rename.from.empty() || rename.to.empty() || rename.from == rename.to)
    return result;

  std::error_code ec;
  for (fs::directory_iterator it(profiles_dir, ec), end; !ec && it != end;
       it.increment(ec)) {
    const auto profile_dir = it->path().filename().string();
    const auto status = it->symlink_status(ec);
    if (ec)
      break;
    if (fs::is_symlink(status)) {
      result.failed.push_back(profile_dir);
      continue;
    }
    if (!fs::is_directory(status))
      continue;
    result.profile_dirs.push_back(it->path());
    const auto modlist = it->path() / "modlist.txt";
    const auto file = fs::symlink_status(modlist, ec);
    if (file.type() == fs::file_type::not_found) {
      ec.clear();
      continue;
    }
    if (ec || !fs::is_regular_file(file)) {
      result.failed.push_back(profile_dir);
      ec.clear();
      continue;
    }
    const auto read = read_whole_file(modlist);
    if (!read) {
      // Unreadable, not empty: we cannot tell whether this profile uses the
      // mod, so we cannot claim it was left alone either. It goes in `failed`.
      Logger::instance().error("cannot read " + modlist.string() +
                               "; mod rename not applied there");
      result.failed.push_back(profile_dir);
      continue;
    }
    if (read->empty()) {
      continue;
    }
    const std::string &content = *read;

    // Rewrite only the mod name, preserving each line's '+'/'-'/'*' spec and
    // its order. Order is the load order, so it must survive byte for byte;
    // comments and blank lines are passed through untouched (MO2
    // renameModInList, profile.cpp:356-371). The mod's priority is derived
    // from line position, so reordering would silently change load order.
    std::string out;
    out.reserve(content.size() + rename.to.size());
    std::istringstream stream(content);
    std::string line;
    bool saw_old = false, conflict = false;
    while (std::getline(stream, line)) {
      auto start = line.find_first_not_of(" \t\r");
      if (start != std::string::npos && line[start] != '#') {
        const bool marked = line[start] == '+' || line[start] == '-' || line[start] == '*';
        if (marked)
          start = line.find_first_not_of(" \t\r", start + 1);
        if (start != std::string::npos) {
          const auto length = line.find_last_not_of(" \t\r") - start + 1;
          const auto match = rename.match(line.substr(start, length));
          if (match == ModRename::Match::Conflict ||
              (match == ModRename::Match::Source && saw_old)) {
            conflict = true;
            break;
          }
          if (match == ModRename::Match::Source) {
            // Bare names are enabled. Escape a leading syntax character
            // by making that implicit marker explicit.
            const bool needs_marker = !marked && rename.to.find_first_of("+-*#") == 0;
            line.replace(start, length, needs_marker ? "+" + rename.to : rename.to);
            saw_old = true;
          }
        }
      }
      out += line;  // Includes any CR and surrounding whitespace.
      if (!stream.eof())
        out += '\n';
    }

    if (conflict)
      result.failed.push_back(profile_dir);
    else if (saw_old)
      result.edits.push_back({modlist, content, std::move(out)});
  }
  if (ec)
    result.failed.push_back(profiles_dir.string());
  return result;
}

ProfileModRenameResult ModRenamePlan::apply() const {
  ProfileModRenameResult result;
  result.failed = failed;
  if (!failed.empty())
    return result;
  std::size_t applied = 0;
  for (const auto &edit : edits) {
    auto state = SafeWriteResult::NotReplaced;
    if (read_whole_file(edit.path) == edit.before)
      state = safe_write_file_result(edit.path, edit.after);
    if (state != SafeWriteResult::NotReplaced)
      ++applied;
    if (state == SafeWriteResult::Replaced) {
      if (edit.path.filename() == "modlist.txt")
        ++result.rewritten;
      continue;
    }
    result.failed.push_back(edit.path.filename() == "modlist.txt"
                                ? edit.path.parent_path().filename().string()
                                : edit.path.string());
    // A sync failure can leave the replacement visible. Include that file,
    // but never restore over a subsequent edit by another writer.
    while (applied > 0) {
      const auto &prior = edits[--applied];
      if (read_whole_file(prior.path) != prior.after ||
          !safe_write_file(prior.path, prior.before))
        result.rollback_failed.push_back(prior.path.string());
    }
    result.rewritten = 0;
    break;
  }
  return result;
}

ProfileModRenameResult
rename_mod_in_all_profiles(const std::filesystem::path &profiles_dir,
                           const std::string &old_name, const std::string &new_name) {
  return prepare_mod_rename(profiles_dir, {old_name, new_name, {}}).apply();
}

}  // namespace engine::profile
