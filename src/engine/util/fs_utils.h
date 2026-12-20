#pragma once

#include <algorithm>
#include <cctype>
#include <filesystem>
#include <sstream>
#include <string>
#include <system_error>
#include <vector>

#include "engine/vfs/path_resolver.h"

namespace engine {

inline std::filesystem::path path_from_utf8(const std::string &text) {
  return std::filesystem::path(std::u8string(text.begin(), text.end()));
}

inline std::string path_to_utf8(const std::filesystem::path &path) {
  const auto text = path.u8string();
  return {text.begin(), text.end()};
}

// ---------------------------------------------------------------------------
// Game-root-relative -> mod-relative path bridge
// ---------------------------------------------------------------------------
// Canonical, shared by relay_output_to_mod (the "Output to mod" relay) AND the
// overwrite sync dialog (Sync Overwrite to Mods). Lives here in fs_utils so a
// file captured at a game-root-relative path can be relocated into a flat mod
// folder without the relay pulling in the overwrite/conflict engine stack. See
// overwrite_utils.h for the path-space model.

// Normalize a relative path string to forward slashes, no trailing slash.
[[nodiscard]] std::string normalize_rel(std::string p);

// True when path starts with the segment prefix ("prefix/..." or equals it).
// ASCII case-insensitive: Isaac's game dir writes "Mods/" while the knowledge
// registry says "mods", and Windows filesystems ignore case.
[[nodiscard]] bool starts_with_segment(const std::string &path,
                                       const std::string &prefix);

// Strip a leading segment prefix ("prefix/rest" -> "rest", "prefix" -> "").
[[nodiscard]] std::string strip_segment(const std::string &path,
                                        const std::string &prefix);

// Normalize an overwrite-relative (game-root-relative) path into the
// mod-relative path the file should have inside a mod folder.
//
// Mirrors relay_output_to_mod's mapping rules:
//   - mods_subpath non-empty and path under "<mods_subpath>/" ->
//     strip "<mods_subpath>/" (Skyrim: "Data/meshes/x" -> "meshes/x").
//     The prefix match is case-insensitive: Isaac's game dir writes "Mods/"
//     while the knowledge registry says "mods".
//   - include_mod_id and path under "<mods_subpath>/<mod_id>/" ->
//     strip both (Isaac: "mods/MyMod/resources/x" -> "resources/x").
//   - otherwise the path is passed through unchanged.
[[nodiscard]] std::string overwrite_to_mod_rel(const std::string &overwrite_rel,
                                               const std::string &mods_subpath,
                                               bool include_mod_id       = false,
                                               const std::string &mod_id = {});

// Lowercase a copy of the string.
[[nodiscard]] inline std::string toLower(std::string str) {
  std::transform(str.begin(), str.end(), str.begin(), [](unsigned char c) {
    return static_cast<char>(std::tolower(c));
  });
  return str;
}

// Translate Windows backslash separators to '/'.
[[nodiscard]] inline std::string normalize_separators(std::string path) {
  std::replace(path.begin(), path.end(), '\\', '/');
  return path;
}

// True when path's filename matches name case-insensitively (either side may
// be any casing).
[[nodiscard]] inline bool name_matches_ci(const std::filesystem::path &p,
                                          const std::string &name) {
  return toLower(p.filename().string()) == toLower(name);
}

// Case-insensitive lookup of a regular file by its (already-lowercased) name in
// a directory, routed through the canonical PathResolver. Replaces the removed
// find_file_ci shim: lists the directory via PathResolver and matches the entry
// filename case-insensitively, requiring a regular file (directories are not a
// match). `lowerName` is compared case-insensitively against the on-disk name.
[[nodiscard]] inline std::filesystem::path
resolve_regular_file_ci(const std::filesystem::path &dir,
                        const std::string &lowerName) {
  const auto resolver = vfs::PathResolver(dir);
  for (const auto &gf : resolver.list("")) {
    std::error_code ec;
    if (std::filesystem::is_regular_file(gf.absolute(), ec) &&
        toLower(gf.absolute().filename().string()) == toLower(lowerName)) {
      return gf.absolute();
    }
  }
  return {};
}

// Settings > Workarounds > "Executable blacklist": names that must never be
// offered as a launch target, because they are not the game's - a browser, a
// launcher, an overlay helper. The stored value is a ';'-separated list, the
// shape the MO2 blacklist uses, and names are compared case-insensitively on
// the basename, so an entry also matches an absolute path.
[[nodiscard]] bool is_blacklisted_executable(const std::string &name,
                                             const std::string &blacklist);

// Filter a plugin's comma-separated executable declarations down to the ones
// that physically exist under game_dir (detection only - never consults the
// deploy overlay; use merged_view_file_exists for that). Kept entries retain
// their declared game-relative spelling and declaration order (first = the
// default). A candidate counts as found when PathResolver locates it AND it
// is launchable-shaped: a regular file, or - for macOS app bundles - a
// ".app"-suffixed directory. Missing names are silently dropped, so one
// declaration list doubles as a cross-platform candidate set: the scan itself
// is the platform filter. Names in `blacklist` are dropped before the
// existence check, so a blacklisted file never reaches the launch list.
[[nodiscard]] inline std::vector<std::string>
filter_existing_executables(const std::filesystem::path &game_dir,
                            const std::string &csv, const std::string &blacklist = {}) {
  std::vector<std::string> out;
  if (game_dir.empty() || csv.empty())
    return out;
  const vfs::PathResolver resolver(game_dir);
  std::istringstream ss(csv);
  std::string token;
  while (std::getline(ss, token, ',')) {
    const auto first = token.find_first_not_of(" \t");
    if (first == std::string::npos)
      continue;
    const auto last        = token.find_last_not_of(" \t");
    const std::string name = token.substr(first, last - first + 1);
    if (is_blacklisted_executable(name, blacklist))
      continue;
    const auto gf = resolver.resolve(name);
    if (!gf)
      continue;
    std::error_code ec;
    const bool is_app =
        name.size() >= 4 && toLower(name.substr(name.size() - 4)) == ".app";
    if ((std::filesystem::is_regular_file(gf->absolute(), ec) && !ec) ||
        (is_app && std::filesystem::is_directory(gf->absolute(), ec) && !ec)) {
      out.push_back(name);
    }
  }
  return out;
}

// ---------------------------------------------------------------------------
// Workarounds (Settings > Workarounds > Miscellaneous)
// ---------------------------------------------------------------------------
// The two lists the Workarounds tab writes, held here because the engine is
// Qt-free and cannot reach QSettings. The UI pushes them through
// set_workarounds() once at startup and again whenever the tab writes a new
// value. Both default to empty, which is exactly what the tab stores until the
// user types something, so an untouched install deploys and walks everything.
struct Workarounds {
  // "Skip file suffixes": extra filename suffixes held to the same contract as
  // the two built-in hidden markers - never deployed, and reported as hidden
  // everywhere a file is listed. Entries are stored without the dot
  // ("mohidden" and ".mohidden" mean the same thing) and matched
  // case-insensitively against the filename.
  std::vector<std::string> hidden_suffixes;
  // "Skip directories": directory names never descended into during a deploy,
  // conflict scan or mod scan. One path segment each, matched
  // case-insensitively; a trailing slash in the entry is ignored, so ".git/"
  // and ".git" behave the same.
  std::vector<std::string> skipped_dirs;
};

void set_workarounds(Workarounds workarounds);

// Hidden-file markers. GMM hides a mod file by renaming it to <name>.gmmhidden;
// .mohidden is MO2's marker and is recognized so instances shared with MO2 hide
// the same files. Both suffixes are skipped by deployment and shown as hidden
// in the Data tab. A suffix listed in Workarounds::hidden_suffixes is treated
// identically.
inline constexpr const char *kGmmHiddenSuffix = ".gmmhidden";
inline constexpr const char *kMo2HiddenSuffix = ".mohidden";

// True if the file is hidden by either marker suffix (.gmmhidden or .mohidden)
// or by a suffix the user added under "Skip file suffixes".
[[nodiscard]] bool is_hidden_file(const std::filesystem::path &path);

// True when `name` - a single directory name, no path - is listed under
// "Skip directories". A tree walk calls this on each directory node and skips
// the whole subtree when it returns true.
[[nodiscard]] bool is_skipped_directory(const std::string &name);

// Returns true when `exec_path` is reachable in the game's merged view:
// either physically on disk (native game file, live overlay mount, or a
// legacy absolute entry) or as a deployed mod file under `staging_dir`
// (game-relative paths only). `staging_dir` is typically the populated
// `.gmm_staging` dir; pass empty to skip the deploy fallback. Both paths
// are weakly-canonicalized first, so the ~/.steam vs ~/.local/share/Steam
// spelling mismatch never defeats the relative comparison.
[[nodiscard]] bool merged_view_file_exists(const std::filesystem::path &game_dir,
                                           const std::filesystem::path &staging_dir,
                                           const std::filesystem::path &exec_path);

// Returns the physical candidate that backs `exec_path` in the merged view:
// the host path itself when it exists, otherwise the deployed copy under
// `staging_dir` (game-relative paths only), otherwise empty. Same
// canonicalization rules as merged_view_file_exists.
[[nodiscard]] std::filesystem::path
merged_view_file_resolve(const std::filesystem::path &game_dir,
                         const std::filesystem::path &staging_dir,
                         const std::filesystem::path &exec_path);

// True when `exec_path` resolves in the merged view to a regular file - the
// launchable-executable check. Rejects directories and special entries (e.g.
// a mod's bin/ folder) that the launchers cannot exec.
[[nodiscard]] bool
merged_view_executable_reachable(const std::filesystem::path &game_dir,
                                 const std::filesystem::path &staging_dir,
                                 const std::filesystem::path &exec_path);

// Create `path` as an empty file, creating it or truncating an existing one.
//
// std::filesystem has no create-file operation, and a bare std::ofstream
// cannot say why it failed - which is exactly the case a caller has to
// explain to the user (a disable sentinel that will not write). So the file
// is opened through the platform C API and the OS code is carried in `ec`
// like every other filesystem call here, ready for ec.message().
// Returns true on success; on failure returns false with `ec` set.
bool create_empty_file(const std::filesystem::path &path, std::error_code &ec);

// Hide a file by renaming it to <name>.gmmhidden. No-op if already hidden.
// Returns true on success, false on failure (file kept intact).
bool hide_file(const std::filesystem::path &path);

// Un-hide a file by stripping whichever marker suffix it carries (.gmmhidden
// or .mohidden, restoring the original MO2-compatible name). No-op if not
// hidden. Returns true on success, false on failure.
bool unhide_file(const std::filesystem::path &path);

// Preserve UTF-8 spelling regardless of locale. Replace Windows-invalid
// characters, both separators and C0/DEL/C1 controls with underscores,
// preserving literal underscores. Strip leading dots and trailing dots
// and spaces, and prefix reserved Windows device names with an underscore.
// Return empty for malformed UTF-8 or if nothing usable remains.
[[nodiscard]] std::string sanitize_directory_name(std::string name);

// Install-only component budget. Archive filenames must keep their extension.
[[nodiscard]] std::string sanitize_mod_folder(std::string name);
[[nodiscard]] bool is_install_scratch(const std::string &name);

// Remove a file or directory from disk.
//
// By default the path is moved to the platform trash bin (recoverable).
// Pass permanent=true to delete it irreversibly - a "permanently delete"
// user setting will drive this later. Returns true if the path was removed
// (or was already missing), false on lookup or removal failure. A dangling
// symlink counts as an entry to remove.
//
// This is the single canonical removal function: every mod / separator /
// download removal in the app routes through it.
bool remove_path(const std::filesystem::path &path, bool permanent = false);

// As above, returning the parked original or trash path on incomplete cleanup.
bool remove_path_with_recovery(const std::filesystem::path &path, bool permanent,
                               std::filesystem::path &recovery);

// Move a file or directory from source to dest.
//
// Uses a rename; on a cross-device error (EXDEV) falls back to a recursive
// copy followed by removal of the source, so moves work across filesystems.
// dest is overwritten if it already exists (rename semantics on POSIX); the
// caller is responsible for resolving a name conflict first if a prompt is
// wanted. Returns true on success, false on failure (source kept intact on
// failure).
bool move_path(const std::filesystem::path &source, const std::filesystem::path &dest);

// Resolve one output mod name under the configured mods root. Empty on
// invalid input, links or inspection errors. Recheck before delayed capture.
[[nodiscard]] std::filesystem::path
output_mod_path(const std::filesystem::path &mods_root,
                const std::filesystem::path &name);

// Relay a per-session captured output dir into a mod folder.
//
// scratch_dir holds game-root-relative files captured during a single
// "Output to mod" launch. EVERY captured file is moved into mod_dir -
// nothing falls through to overwrite_dir (P2: the output mod is the full
// write target, MO2 Custom Overwrites parity). overwrite_dir is ignored and
// kept only for API stability. Only empty scratch subdirectories are
// pruned. An incomplete scan, unsafe mapping, duplicate destination or
// file/directory conflict leaves the entire capture in scratch. Individual
// move failures also leave their originals in scratch for recovery.
//
// Mapping rules (mirror the game plugin's on-disk layout, via the same
// overwrite_to_mod_rel bridge the sync dialog uses):
//  - Skyrim-style (include_mod_id=false): flat mods, a scratch
//    <mods_subpath>/<rest> file maps to mod_dir/<rest> (mods_subpath is e.g.
//    "Data"); a path outside the mapping passes through under its own name.
//  - Isaac-style (include_mod_id=true): scratch/<mods_subpath>/<mod_id>/<rest>
//    maps to mod_dir/<rest>  (mod_id is the mod's folder name).
// A path that maps onto the mod root itself (bare "Data") keeps its filename
// at the mod root.
//
// Returns the number of files relayed into mod_dir.
size_t relay_output_to_mod(const std::filesystem::path &scratch_dir,
                           const std::filesystem::path &mod_dir,
                           const std::filesystem::path &overwrite_dir,
                           const std::string &mods_subpath, bool include_mod_id,
                           const std::string &mod_id);

}  // namespace engine
