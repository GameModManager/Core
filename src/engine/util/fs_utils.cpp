#include "engine/util/fs_utils.h"
#include "engine/log/logger.h"
#include "platform/platform.h"

#include <chrono>
#include <cstdio>
#include <ctime>
#include <fstream>
#include <string>
#include <string_view>
#include <system_error>
#include <unordered_set>
#include <vector>

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <memory>

namespace engine {

// ---------------------------------------------------------------------------
// Game-root-relative -> mod-relative path bridge (shared with the overwrite
// sync dialog; see fs_utils.h).
// ---------------------------------------------------------------------------

std::string normalize_rel(std::string p) {
  std::replace(p.begin(), p.end(), '\\', '/');
  while (!p.empty() && p.front() == '/')
    p.erase(0, 1);
  while (!p.empty() && p.back() == '/')
    p.pop_back();
  return p;
}

bool starts_with_segment(const std::string &path, const std::string &prefix) {
  if (prefix.empty())
    return false;
  if (path.size() < prefix.size())
    return false;
  for (size_t i = 0; i < prefix.size(); ++i) {
    char a = path[i], b = prefix[i];
    if (a >= 'A' && a <= 'Z')
      a = static_cast<char>(a + 32);
    if (b >= 'A' && b <= 'Z')
      b = static_cast<char>(b + 32);
    if (a != b)
      return false;
  }
  return path.size() == prefix.size() || path[prefix.size()] == '/';
}

std::string strip_segment(const std::string &path, const std::string &prefix) {
  if (path.size() <= prefix.size())
    return {};
  return path.substr(prefix.size() + 1);
}

std::string overwrite_to_mod_rel(const std::string &overwrite_rel,
                                 const std::string &mods_subpath, bool include_mod_id,
                                 const std::string &mod_id) {
  auto rel     = normalize_rel(overwrite_rel);
  auto subpath = normalize_rel(mods_subpath);
  if (subpath.empty())
    return rel;

  if (starts_with_segment(rel, subpath)) {
    auto rest = strip_segment(rel, subpath);
    if (!include_mod_id || mod_id.empty())
      return rest;
    if (starts_with_segment(rest, normalize_rel(mod_id)))
      return strip_segment(rest, normalize_rel(mod_id));
    return rest;
  }
  return rel;
}

std::string sanitize_directory_name(std::string name) {
  if (name.empty())
    return {};

  constexpr std::string_view invalid_chars = ":<>\"?*|/\\";
  std::string result;
  result.reserve(name.size());
  bool previous_invalid = false;
  for (size_t i = 0; i < name.size();) {
    const auto lead = static_cast<unsigned char>(name[i]);
    if (lead < 0x80) {
      char c = name[i++];
      const bool invalid = lead < 0x20 || lead == 0x7f ||
                           invalid_chars.find(c) != std::string_view::npos;
      if (!invalid || !previous_invalid)
        result += invalid ? '_' : c;
      previous_invalid = invalid;
      continue;
    }

    // Reject malformed UTF-8 instead of mapping unrelated names to one folder.
    if (lead < 0xc2 || lead > 0xf4)
      return {};
    const size_t width = lead < 0xe0 ? 2 : lead < 0xf0 ? 3 : 4;
    if (name.size() - i < width)
      return {};
    for (size_t j = 1; j < width; ++j) {
      if ((name[i + j] & 0xc0) != 0x80)
        return {};
    }
    // Exclude overlong encodings, surrogates and values above U+10FFFF.
    const auto second = static_cast<unsigned char>(name[i + 1]);
    if ((lead == 0xe0 && second < 0xa0) || (lead == 0xed && second >= 0xa0) ||
        (lead == 0xf0 && second < 0x90) || (lead == 0xf4 && second >= 0x90))
      return {};

    if (lead == 0xc2 && second < 0xa0) {  // C1 controls
      if (!previous_invalid)
        result += '_';
      previous_invalid = true;
    } else {
      previous_invalid = false;
      result.append(name, i, width);
    }
    i += width;
  }
  name = std::move(result);

  // Strip leading dots and trailing dots/spaces.
  while (!name.empty() && name.front() == '.')
    name.erase(0, 1);
  while (!name.empty() && (name.back() == '.' || name.back() == ' '))
    name.pop_back();

  if (name.empty())
    return {};

  // Windows also reserves COM/LPT with superscript digits 1, 2 or 3,
  // including when followed by an extension.
  const auto is_reserved = [](std::string_view n) {
    n = n.substr(0, n.find('.'));
    while (!n.empty() && n.back() == ' ')
      n.remove_suffix(1);
    if (n.size() < 3 || n.size() > 5)
      return false;
    std::string prefix(n.substr(0, 3));
    for (char &c : prefix) {
      if (c >= 'A' && c <= 'Z')
        c = static_cast<char>(c + ('a' - 'A'));
    }
    if (n.size() == 3)
      return prefix == "con" || prefix == "prn" || prefix == "aux" || prefix == "nul";
    if (prefix != "com" && prefix != "lpt")
      return false;
    const auto digit = n.substr(3);
    return (digit.size() == 1 && digit[0] >= '1' && digit[0] <= '9') ||
           digit == "\xc2\xb9" || digit == "\xc2\xb2" || digit == "\xc2\xb3";
  };
  if (is_reserved(name))
    name = "_" + name;

  return name;
}

bool is_install_scratch(const std::string &name) {
  // Legacy cross-volume trash recoveries used mkdtemp(".gmm-XXXXXX").
  constexpr std::string_view prefix = ".gmm-";
  if (name.starts_with(prefix) && name.size() == prefix.size() + 6 &&
      name.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789",
                             prefix.size()) == std::string::npos)
    return true;
  return name.starts_with(".gmm_") || name.ends_with(".gmm_new") ||
         name.ends_with(".gmm_old");
}

std::string sanitize_mod_folder(std::string name) {
  name = sanitize_directory_name(std::move(name));
  // Leave 15 bytes of a 255-byte component for replacement and backup suffixes.
  constexpr size_t limit = 240;
  if (name.size() > limit) {
    size_t end = limit;
    while ((name[end] & 0xc0) == 0x80)
      --end;
    name.resize(end);
    // Trimming a newly exposed run of spaces can reveal a device stem.
    name = sanitize_directory_name(std::move(name));
  }
  // Leading dots were stripped above. Escape the replacement suffix so
  // a user-provided name cannot disappear from the scanner after install.
  if (is_install_scratch(name))
    name[name.rfind('.')] = '_';
  return name;
}

bool create_empty_file(const std::filesystem::path &path, std::error_code &ec) {
  return create_truncated_file(path, ec);
}

bool remove_path(const std::filesystem::path &path, bool permanent) {
  std::filesystem::path recovery;
  return remove_path_with_recovery(path, permanent, recovery);
}

bool remove_path_with_recovery(const std::filesystem::path &path, bool permanent,
                               std::filesystem::path &recovery) {
  recovery.clear();
  if (path.empty())
    return false;

  std::error_code ec;
  // Inspect the entry itself, including dangling links. Some libraries also
  // report not_found for ENOTDIR, which is a lookup failure.
  const auto status = std::filesystem::symlink_status(path, ec);
  if (status.type() == std::filesystem::file_type::not_found &&
      (!ec || ec == std::errc::no_such_file_or_directory))
    return true;
  if (ec || !std::filesystem::status_known(status)) {
    Logger::instance().error("Failed to inspect " + path.string() + ": " +
                             (ec ? ec.message() : "unknown file status"));
    return false;
  }

  if (permanent) {
    std::filesystem::remove_all(path, ec);
    if (ec) {
      Logger::instance().error("Failed to permanently remove " + path.string() + ": " +
                               ec.message());
      return false;
    }
    return true;
  }

  if (recycle_with_recovery(path, recovery))
    return true;

  if (!recovery.empty())
    Logger::instance().error("Incomplete cleanup of " + path.string() +
                             ". Recover from " + recovery.string());
  else
    Logger::instance().error("Failed to move " + path.string() + " to the trash");
  return false;
}

bool move_path(const std::filesystem::path &source, const std::filesystem::path &dest) {
  std::error_code ec;

  // Plain rename first (fast path, same filesystem).
  std::filesystem::rename(source, dest, ec);
  if (!ec)
    return true;

  // Overwrite semantics: rename fails if dest exists on some platforms
  // (and the copy fallback below needs an explicit overwrite flag). Remove
  // a pre-existing dest so a conflict-resolved Overwrite is portable.
  ec.clear();
  if (std::filesystem::exists(dest, ec)) {
    ec.clear();
    std::filesystem::remove_all(dest, ec);
    if (!ec) {
      std::filesystem::rename(source, dest, ec);
      if (!ec)
        return true;
    }
  }

  // Cross-device fallback (EXDEV and friends): copy then remove the source.
  ec.clear();
  std::filesystem::copy(source, dest,
                        std::filesystem::copy_options::recursive |
                            std::filesystem::copy_options::copy_symlinks |
                            std::filesystem::copy_options::overwrite_existing,
                        ec);
  if (!ec)
    std::filesystem::remove_all(source, ec);
  if (ec) {
    Logger::instance().error("move_path: failed to move " + source.string() + " -> " +
                             dest.string() + ": " + ec.message());
    return false;
  }
  return true;
}

namespace {

  // Check each component before creating parents or copying over a file.
  // weakly_canonical alone treats a dangling link like a missing component.
  bool safe_output_path(const std::filesystem::path &root,
                        const std::filesystem::path &relative) {
    namespace fs = std::filesystem;
    if (root.empty() || relative.empty() || relative.has_root_path())
      return false;
    auto path = root;
    std::error_code ec;
    for (auto it = relative.begin(); it != relative.end();) {
      const auto &part = *it;
      const auto name = part.u8string();
      if (name.empty() || name == u8"." || name == u8".." ||
          name.find_first_of(u8"/\\:") != std::u8string::npos ||
          name.find(u8'\0') != std::u8string::npos ||
          name.back() == u8' ' || name.back() == u8'.')
        return false;
      path /= part;
      ++it;
      const auto status = fs::symlink_status(path, ec);
      if (status.type() == fs::file_type::not_found)
        continue;
      if (ec || fs::is_symlink(status) ||
          (it != relative.end() && !fs::is_directory(status)))
        return false;
      // Also catch directory junctions reported as ordinary directories.
      const auto resolved = fs::canonical(path, ec);
      if (ec)
        return false;
      const auto parent = fs::canonical(path.parent_path(), ec);
      if (ec || resolved.parent_path() != parent)
        return false;
    }
    return true;
  }

}  // namespace

std::filesystem::path output_mod_path(const std::filesystem::path &mods_root,
                                      const std::filesystem::path &name) {
  if (name.has_parent_path() || !safe_output_path(mods_root, name))
    return {};
  return mods_root / name;
}

size_t relay_output_to_mod(const std::filesystem::path &scratch_dir,
                           const std::filesystem::path &mod_dir,
                           const std::filesystem::path &overwrite_dir,
                           const std::string &mods_subpath, bool include_mod_id,
                           const std::string &mod_id) {
  (void)overwrite_dir;  // P2: ALL output goes into the mod, never Overwrite
  std::error_code ec;
  if (!std::filesystem::is_directory(std::filesystem::symlink_status(scratch_dir, ec)))
    return 0;
  if (mod_dir.empty() ||
      output_mod_path(mod_dir.parent_path(), mod_dir.filename()) != mod_dir)
    return 0;

  // Collect regular files first (moving during iteration invalidates it).
  std::vector<std::filesystem::path> files, directories;
  {
    std::filesystem::recursive_directory_iterator it(scratch_dir, ec);
    auto end = std::filesystem::recursive_directory_iterator();
    while (it != end && !ec) {
      const auto status = it->symlink_status(ec);
      if (ec)
        break;
      if (std::filesystem::is_regular_file(status))
        files.push_back(it->path());
      else if (std::filesystem::is_directory(status))
        directories.push_back(it->path());
      it.increment(ec);
    }
  }

  if (ec) {
    Logger::instance().error("Output-to-mod: incomplete scratch scan: " + ec.message());
    return 0;
  }

  // Prefix stripping can collapse distinct scratch paths. Validate the entire
  // batch before move_in can overwrite a previously relayed original.
  struct Move {
    std::filesystem::path mapped;
    bool existed;
  };
  std::vector<Move> moves;
  moves.reserve(files.size());
  std::unordered_set<std::string> destinations;
  for (const auto &file : files) {
    const auto rel = file.lexically_relative(scratch_dir);
    const auto utf8 = rel.u8string();
    std::string rel_str(utf8.begin(), utf8.end());
    std::replace(rel_str.begin(), rel_str.end(), '\\', '/');

    // Route EVERY file into the mod, mapping the scratch path through the
    // same game-root-relative -> mod-relative bridge the sync dialog uses
    // (overwrite_to_mod_rel): a Skyrim "Data/meshes/x" lands at mod
    // "meshes/x"; an Isaac "<mods_subpath>/<mod_id>/x" lands at mod "x";
    // a path outside the mapping (game-root file) passes through unchanged
    // and still lands in the mod. Nothing falls through to Overwrite.
    auto mod_rel = overwrite_to_mod_rel(rel_str, mods_subpath, include_mod_id, mod_id);
    if (mod_rel.empty()) {
      // A path that maps onto the mod root itself (bare "Data") - the
      // file is the mapping root: keep its name, drop nothing.
      mod_rel = rel_str;
    }

    const std::filesystem::path mapped(std::u8string(mod_rel.begin(), mod_rel.end()));
    if (mapped.has_root_path() ||
        !safe_output_path(mod_dir.parent_path(), mod_dir.filename() / mapped)) {
      Logger::instance().error("Output-to-mod: unsafe destination for " + rel_str);
      return 0;
    }
    const auto target = mod_dir / mapped;
    const auto status = std::filesystem::symlink_status(target, ec);
    const bool existed = status.type() != std::filesystem::file_type::not_found;
    if (existed && (ec || !std::filesystem::is_regular_file(status))) {
      Logger::instance().error("Output-to-mod: invalid destination for " + rel_str);
      return 0;
    }
    const auto key = mapped.generic_u8string();
    if (!destinations.insert(toLower(std::string(key.begin(), key.end()))).second) {
      Logger::instance().error("Output-to-mod: duplicate destination for " + rel_str);
      return 0;
    }
    moves.push_back({mapped, existed});
  }
  for (const auto &key : destinations) {
    for (auto pos = key.find('/'); pos != std::string::npos; pos = key.find('/', pos + 1)) {
      if (destinations.contains(key.substr(0, pos))) {
        Logger::instance().error("Output-to-mod: file also required as directory: " + key);
        return 0;
      }
    }
  }

  size_t relayed = 0;
  for (size_t i = 0; i < files.size(); ++i) {
    const auto &file = files[i];
    const auto &[mapped, existed] = moves[i];
    // The filesystem may recognize aliases beyond our case folding.
    if (!safe_output_path(mod_dir.parent_path(), mod_dir.filename() / mapped) ||
        (!existed && std::filesystem::symlink_status(mod_dir / mapped, ec).type() !=
                         std::filesystem::file_type::not_found)) {
      Logger::instance().error("Output-to-mod: destination changed during relay");
      break;
    }
    OutputDirectory parent;
    bool created = false;
    if (!parent.open_tree(mod_dir / mapped.parent_path(), true, created) ||
        !parent.move_in(file, mapped.filename())) {
      const auto utf8 = file.lexically_relative(scratch_dir).generic_u8string();
      Logger::instance().error("Output-to-mod: refused or failed to move " +
                               std::string(utf8.begin(), utf8.end()));
    } else {
      ++relayed;
    }
  }

  // Children precede their parents. Refused files keep directories nonempty.
  for (auto it = directories.rbegin(); it != directories.rend(); ++it)
    (void)OutputDirectory::remove_empty(*it);
  return relayed;
}

// Settings can change during a conflict scan. Access the slot atomically and
// keep each snapshot alive until the worker finishes iterating its list.
static std::shared_ptr<const Workarounds> &workarounds_slot() {
  static auto slot = std::make_shared<const Workarounds>();
  return slot;
}

void set_workarounds(Workarounds workarounds) {
  std::atomic_store_explicit(&workarounds_slot(),
                             std::make_shared<const Workarounds>(std::move(workarounds)),
                             std::memory_order_release);
}

static std::shared_ptr<const Workarounds> workarounds() {
  return std::atomic_load_explicit(&workarounds_slot(), std::memory_order_acquire);
}

bool is_blacklisted_executable(const std::string &name, const std::string &blacklist) {
  if (name.empty() || blacklist.empty())
    return false;
  // Compare basenames so an entry written as "Steam.exe" also drops the
  // absolute path a scan may have produced.
  const auto base = toLower(std::filesystem::path(name).filename().string());
  std::istringstream ss(blacklist);
  std::string token;
  while (std::getline(ss, token, ';')) {
    const auto first = token.find_first_not_of(" \t");
    if (first == std::string::npos)
      continue;
    const auto last = token.find_last_not_of(" \t");
    if (toLower(token.substr(first, last - first + 1)) == base)
      return true;
  }
  return false;
}

bool is_hidden_file(const std::filesystem::path &path) {
  const auto name = path.filename().string();
  const auto gmm  = std::string(kGmmHiddenSuffix);
  const auto mo2  = std::string(kMo2HiddenSuffix);
  if (name.size() > gmm.size() &&
      name.compare(name.size() - gmm.size(), gmm.size(), gmm) == 0)
    return true;
  if (name.size() > mo2.size() &&
      name.compare(name.size() - mo2.size(), mo2.size(), mo2) == 0)
    return true;
  // User-configured "Skip file suffixes". Compared case-insensitively against a
  // lowercased name because the entry comes from a free-text field and a
  // Windows-authored mod folder can spell the suffix any way it likes.
  const auto lower = toLower(name);
  const auto snapshot = workarounds();
  for (const auto &raw : snapshot->hidden_suffixes) {
    if (raw.empty())
      continue;
    const auto suffix = toLower(raw.front() == '.' ? raw.substr(1) : raw);
    const auto dotted = "." + suffix;
    if (lower.size() > dotted.size() &&
        lower.compare(lower.size() - dotted.size(), dotted.size(), dotted) == 0)
      return true;
  }
  return false;
}

bool is_skipped_directory(const std::string &name) {
  if (name.empty() || name.find('/') != std::string::npos ||
      name.find('\\') != std::string::npos)
    return false;
  const auto lower = toLower(name);
  const auto snapshot = workarounds();
  for (const auto &raw : snapshot->skipped_dirs) {
    if (raw.empty())
      continue;
    // Tolerate a trailing separator so ".git/" reads the same as ".git".
    auto entry = raw;
    while (!entry.empty() && (entry.back() == '/' || entry.back() == '\\'))
      entry.pop_back();
    if (toLower(entry) == lower)
      return true;
  }
  return false;
}

bool hide_file(const std::filesystem::path &path) {
  if (is_hidden_file(path))
    return true;

  const auto hidden_path = path.string() + kGmmHiddenSuffix;
  std::error_code ec;
  std::filesystem::rename(path, hidden_path, ec);
  if (ec) {
    Logger::instance().error("hide_file: failed to rename " + path.string() + " -> " +
                             hidden_path + ": " + ec.message());
    return false;
  }
  Logger::instance().debug("hide_file: " + path.string() + " -> " + hidden_path);
  return true;
}

bool unhide_file(const std::filesystem::path &path) {
  const auto name = path.filename().string();
  const auto gmm  = std::string(kGmmHiddenSuffix);
  const auto mo2  = std::string(kMo2HiddenSuffix);

  std::string stem = name;
  if (name.size() > gmm.size() &&
      name.compare(name.size() - gmm.size(), gmm.size(), gmm) == 0)
    stem = name.substr(0, name.size() - gmm.size());
  else if (name.size() > mo2.size() &&
           name.compare(name.size() - mo2.size(), mo2.size(), mo2) == 0)
    stem = name.substr(0, name.size() - mo2.size());
  else
    return true;  // not hidden

  auto visible_path = path.parent_path() / stem;
  if (visible_path == path)
    return true;

  std::error_code ec;
  std::filesystem::rename(path, visible_path, ec);
  if (ec) {
    Logger::instance().error("unhide_file: failed to rename " + path.string() + " -> " +
                             visible_path.string() + ": " + ec.message());
    return false;
  }
  Logger::instance().debug("unhide_file: " + path.string() + " -> " +
                           visible_path.string());
  return true;
}

std::filesystem::path merged_view_file_resolve(const std::filesystem::path &game_dir,
                                               const std::filesystem::path &staging_dir,
                                               const std::filesystem::path &exec_path) {
  std::error_code ec;
  if (std::filesystem::exists(exec_path, ec))
    return exec_path;
  if (staging_dir.empty() || game_dir.empty())
    return {};

  // Resolution in the merged view covers three cases:
  //  1) the file physically exists (native game file, live overlay mount,
  //     or a legacy absolute path already resolved into the real mods
  //     folder) - handled above;
  //  2) it is a game-relative path that only exists once deployed into
  //     staging (e.g. a root-override mod's skse64_loader.exe);
  //  3) the same as 2 but reached through the ~/.steam symlink spelling,
  //     which weakly_canonical dissolves before the relative comparison.
  auto canon_exec = std::filesystem::weakly_canonical(exec_path, ec);
  if (ec || canon_exec.empty())
    return {};
  ec.clear();
  auto canon_game = std::filesystem::weakly_canonical(game_dir, ec);
  if (ec || canon_game.empty())
    return {};

  ec.clear();
  auto rel = std::filesystem::relative(canon_exec, canon_game, ec);
  if (ec || rel.empty() || rel.is_absolute())
    return {};
  auto candidate = staging_dir / rel;
  if (std::filesystem::exists(candidate, ec))
    return candidate;
  return {};
}

bool merged_view_file_exists(const std::filesystem::path &game_dir,
                             const std::filesystem::path &staging_dir,
                             const std::filesystem::path &exec_path) {
  return !merged_view_file_resolve(game_dir, staging_dir, exec_path).empty();
}

bool merged_view_executable_reachable(const std::filesystem::path &game_dir,
                                      const std::filesystem::path &staging_dir,
                                      const std::filesystem::path &exec_path) {
  auto resolved = merged_view_file_resolve(game_dir, staging_dir, exec_path);
  if (resolved.empty())
    return false;
  std::error_code ec;
  // is_regular_file follows symlinks, so symlinked deploy strategies still
  // resolve to their target. Directories and special entries (e.g. a mod's
  // bin/ folder) are rejected - the launch chain cannot exec them.
  return std::filesystem::is_regular_file(resolved, ec);
}

}  // namespace engine
