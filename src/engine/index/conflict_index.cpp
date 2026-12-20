#include "engine/index/conflict_index.h"

#include "engine/parallel/parallel.h"
#include "engine/mod/meta/mod_meta.h"
#include "engine/mod/meta/priority_store.h"
#include "engine/index/conflict_engine.h"
#include "engine/profile/profile.h"
#include "engine/util/fs_utils.h"

#include <algorithm>
#include <filesystem>
#include <functional>
#include <mutex>
#include <optional>
#include <sqlite3.h>
#include <sstream>
#include <unordered_set>
#include <utility>

namespace fs = std::filesystem;

namespace engine {

void ConflictIndex::set_mods_path(const std::string &mods_path) {
  mods_path_ = mods_path;
}

void ConflictIndex::set_conflict_extensions(
    const std::unordered_set<std::string> &extensions) {
  conflict_extensions_ = extensions;
}

void ConflictIndex::set_ignored_files(const std::unordered_set<std::string> &ignored) {
  ignored_files_ = ignored;
}

void ConflictIndex::scan(const std::string &db_path) {
  clear();
  ensure_schema(db_path);

  if (!fs::exists(mods_path_) || !fs::is_directory(mods_path_))
    return;

  const auto active = profile::ActiveModOrder::for_directory(mods_path_);
  reversed_ = active && active->reversed;
  const auto stored = PriorityStore::load(mods_path_);
  std::vector<std::string> mod_folders;
  for (const auto &entry : fs::directory_iterator(mods_path_)) {
    const auto folder = entry.path().filename().string();
    if (is_install_scratch(folder) || !entry.is_directory() ||
        (active && !active->enabled.count(folder)))
      continue;
    mod_folders.push_back(folder);
    priorities_[folder] = active ? active->enabled.at(folder)
                                 : stored.get(folder, ModMeta::load(mods_path_, folder).priority());
  }
  std::sort(mod_folders.begin(), mod_folders.end(), [&](const auto &a, const auto &b) {
    return conflict_priority_wins(priorities_.at(a), a, priorities_.at(b), b, reversed_);
  });

  // Per-mod work is embarrassingly parallel: each mod's directory is
  // independent, the filesystem read is read-only, and the SQLite cache
  // access is either a per-mod primary-key lookup (WAL allows concurrent
  // readers) or an INSERT OR REPLACE that we collect and apply sequentially
  // after the parallel phase to keep write contention off the hot path.
  //
  // Layout:
  //   - mod_files_per_thread[i]  - the unordered_set of relative paths for
  //                                mod_folders[i], written only by one
  //                                worker. Pre-sized slots avoid any mutex
  //                                on the hot path; the final move into
  //                                mod_files_ is sequential.
  //   - pending_writes           - cache entries that need INSERT OR
  //                                REPLACE; drained sequentially after the
  //                                parallel phase (SQLite single-writer
  //                                contract).
  //   - no shared mutation: mod_files_/conflicts_ are written after join.
  struct PendingCacheWrite {
    std::string folder;
    std::string fingerprint;
    std::vector<std::string> files;
    std::string token;
  };

  const size_t n = mod_folders.size();
  std::vector<std::unordered_set<std::string>> mod_files_per_thread(n);
  std::vector<PendingCacheWrite> pending_writes;
  pending_writes.reserve(n);
  std::mutex pending_mu;

  parallel::for_each(n, [&](size_t i) {
    const std::string &folder = mod_folders[i];
    fs::path mod_path         = fs::path(mods_path_) / folder;

    // Quick token check - skip full walk if unchanged
    std::string token = quick_token(mod_path.string());
    auto cached       = load_cache(db_path, folder);
    if (cached && cached->token == token) {
      // Cache hit - parse the stored file list into our local slot.
      // No SQLite write, no mutex needed.
      std::istringstream ss(cached->files_json);
      std::string file;
      while (std::getline(ss, file, '\n')) {
        if (!file.empty()) {
          mod_files_per_thread[i].insert(file);
        }
      }
    } else {
      // Cache miss - full walk into our local slot, defer the
      // fingerprint save until the sequential post-join phase so we
      // never have two threads issuing INSERT OR REPLACE against the
      // same SQLite file at once.
      auto &slot = mod_files_per_thread[i];
      slot       = walk_mod(mod_path.string());

      std::vector<std::string> sorted_files(slot.begin(), slot.end());
      std::sort(sorted_files.begin(), sorted_files.end());

      PendingCacheWrite w;
      w.folder      = folder;
      w.fingerprint = fingerprint_folder(mod_path.string());
      w.files       = std::move(sorted_files);
      w.token       = std::move(token);
      std::lock_guard<std::mutex> lock(pending_mu);
      pending_writes.push_back(std::move(w));
    }
  });

  // Drain pending cache writes sequentially (SQLite single-writer contract).
  // WAL mode from ensure_schema lets readers proceed concurrently, but
  // INSERT OR REPLACE still serializes internally; doing it here keeps the
  // contention off the parallel phase entirely.
  for (auto &w : pending_writes) {
    save_cache(db_path, w.folder, w.fingerprint, w.files, w.token);
  }

  // Move per-thread slots into mod_files_ in folder order (priority order)
  // so any downstream code that depends on insertion order stays
  // deterministic.
  mod_files_.reserve(n);
  for (size_t i = 0; i < n; i++) {
    mod_files_[mod_folders[i]] = std::move(mod_files_per_thread[i]);
  }

  // Build conflict index
  for (const auto &[folder, files] : mod_files_) {
    int priority = priorities_.count(folder) ? priorities_[folder] : -1;
    for (const auto &rel_path : files) {
      conflicts_[rel_path].emplace_back(folder, priority);
    }
  }

  // Sort each path's owners winner first
  for (auto &[path, owners] : conflicts_) {
    std::sort(owners.begin(), owners.end(), [this](const auto &a, const auto &b) {
      return conflict_priority_wins(a.second, a.first, b.second, b.first, reversed_);
    });
  }
}

void ConflictIndex::rescan_mod(const std::string &mod_folder,
                               const std::string &db_path) {
  if (mod_folder.empty())
    return;
  if (profile::ActiveModOrder::for_directory(mods_path_)) {
    // A profile change can alter every owner, including untouched folders.
    scan(db_path);
    return;
  }
  remove_mod(mod_folder);
  if (is_install_scratch(mod_folder))
    return;

  fs::path mod_path = fs::path(mods_path_) / mod_folder;
  if (!fs::exists(mod_path) || !fs::is_directory(mod_path))
    return;

  auto files             = walk_mod(mod_path.string());
  mod_files_[mod_folder] = files;

  std::string token = quick_token(mod_path.string());
  std::vector<std::string> sorted_files(files.begin(), files.end());
  std::sort(sorted_files.begin(), sorted_files.end());
  save_cache(db_path, mod_folder, fingerprint_folder(mod_path.string()), sorted_files,
             token);

  const int priority = PriorityStore::load(mods_path_).get(
      mod_folder, ModMeta::load(mods_path_, mod_folder).priority());
  priorities_[mod_folder] = priority;
  for (const auto &rel_path : files) {
    conflicts_[rel_path].emplace_back(mod_folder, priority);
  }
  for (auto &[path, owners] : conflicts_) {
    std::sort(owners.begin(), owners.end(), [this](const auto &a, const auto &b) {
      return conflict_priority_wins(a.second, a.first, b.second, b.first, reversed_);
    });
  }
}

void ConflictIndex::remove_mod(const std::string &mod_folder) {
  mod_files_.erase(mod_folder);
  priorities_.erase(mod_folder);

  // Rebuild conflicts from scratch
  ConflictMap rebuilt;
  for (const auto &[folder, files] : mod_files_) {
    int priority = priorities_.count(folder) ? priorities_[folder] : -1;
    for (const auto &rel_path : files) {
      rebuilt[rel_path].emplace_back(folder, priority);
    }
  }
  for (auto &[path, owners] : rebuilt) {
    std::sort(owners.begin(), owners.end(), [this](const auto &a, const auto &b) {
      return conflict_priority_wins(a.second, a.first, b.second, b.first, reversed_);
    });
  }
  conflicts_ = std::move(rebuilt);
}

std::vector<std::pair<std::string, int>>
ConflictIndex::owners_of(const std::string &relative_path) const {
  auto it = conflicts_.find(relative_path);
  if (it == conflicts_.end())
    return {};
  return it->second;
}

bool ConflictIndex::has_conflict(const std::string &relative_path) const {
  auto it = conflicts_.find(relative_path);
  return it != conflicts_.end() && it->second.size() > 1;
}

std::string ConflictIndex::winner_of(const std::string &relative_path) const {
  auto it = conflicts_.find(relative_path);
  if (it == conflicts_.end() || it->second.empty())
    return {};
  return it->second.front().first;
}

std::unordered_set<std::string>
ConflictIndex::files_for_mod(const std::string &mod_folder) const {
  auto it = mod_files_.find(mod_folder);
  if (it == mod_files_.end())
    return {};
  return it->second;
}

void ConflictIndex::add_file(const std::string &relative_path,
                             const std::string &mod_id, int priority) {
  if (mod_id.empty())
    return;
  priorities_[mod_id] = priority;
  mod_files_[mod_id].insert(relative_path);
  // Maintain the winner incrementally: front() is always the entry with the
  // highest priority, the rest are in insertion order. Since add_file only
  // ever adds entries (priorities never decrease in-place), a single compare-
  // and-swap with the back is sufficient to keep front() as the winner.
  // This makes the common bulk-insert path O(1) per call instead of O(k log k)
  // from a full std::sort over the growing vector. remove_mod(), scan(),
  // and rescan_mod() rebuild the index and re-sort there, so the invariant
  // for their outputs is unaffected.
  auto &entries = conflicts_[relative_path];
  entries.push_back({mod_id, priority});
  if (entries.size() > 1 &&
      conflict_priority_wins(priority, mod_id, entries.front().second,
                             entries.front().first, reversed_)) {
    std::swap(entries.front(), entries.back());
  }
}

void ConflictIndex::clear() {
  reversed_ = false;
  mod_files_.clear();
  conflicts_.clear();
  priorities_.clear();
}

// -- Private helpers --

std::unordered_set<std::string>
ConflictIndex::walk_mod(const std::string &mod_path) const {
  std::unordered_set<std::string> files;
  fs::path mod_dir(mod_path);

  std::error_code ec;
  // skip_permission_denied: a permission-denied subdirectory makes the
  // throwing operator++ abort the whole walk (SIGABRT).
  for (auto it = fs::recursive_directory_iterator(
           mod_dir, fs::directory_options::skip_permission_denied, ec);
       it != fs::recursive_directory_iterator(); ++it) {
    if (!it->is_regular_file())
      continue;

    auto fname = it->path().filename().string();
    if (ignored_files_.count(fname))
      continue;

    // Skip ignored directories
    bool skip       = false;
    fs::path parent = it->path().parent_path();
    while (parent != mod_dir) {
      if (ignored_files_.count(parent.filename().string())) {
        skip = true;
        break;
      }
      parent = parent.parent_path();
    }
    if (skip)
      continue;

    // Check extension
    auto ext = it->path().extension().string();
    std::transform(ext.begin(), ext.end(), ext.begin(), ::tolower);
    if (!conflict_extensions_.count(ext))
      continue;

    // Skip top-level files (no directory component in relative path)
    auto rel = fs::relative(it->path(), mod_dir).string();
    if (rel.find('/') == std::string::npos && rel.find('\\') == std::string::npos)
      continue;

    files.insert(rel);
  }

  return files;
}

std::string ConflictIndex::fingerprint_folder(const std::string &mod_path) const {
  std::hash<std::string> hasher;
  size_t h = 0;

  std::error_code ec;
  auto ftime = fs::last_write_time(mod_path, ec);
  auto mtime =
      std::chrono::duration_cast<std::chrono::seconds>(ftime.time_since_epoch())
          .count();
  h ^= hasher(std::to_string(mtime)) + 0x9e3779b9 + (h << 6) + (h >> 2);

  // Include conflict-relevant files with their mtimes
  fs::path mod_dir(mod_path);
  for (auto it = fs::recursive_directory_iterator(
           mod_dir, fs::directory_options::skip_permission_denied, ec);
       it != fs::recursive_directory_iterator(); ++it) {
    if (!it->is_regular_file())
      continue;

    auto fname = it->path().filename().string();
    if (ignored_files_.count(fname))
      continue;

    auto ext = it->path().extension().string();
    std::transform(ext.begin(), ext.end(), ext.begin(), ::tolower);
    if (!conflict_extensions_.count(ext))
      continue;

    auto rel = fs::relative(it->path(), mod_dir).string();
    h ^= hasher(rel) + 0x9e3779b9 + (h << 6) + (h >> 2);

    auto file_mtime = fs::last_write_time(it->path(), ec);
    auto file_time =
        std::chrono::duration_cast<std::chrono::seconds>(file_mtime.time_since_epoch())
            .count();
    h ^= hasher(std::to_string(file_time)) + 0x9e3779b9 + (h << 6) + (h >> 2);
  }

  char buf[32];
  snprintf(buf, sizeof(buf), "%016zx", h);
  return std::string(buf);
}

std::string ConflictIndex::quick_token(const std::string &mod_path) const {
  std::hash<std::string> hasher;
  size_t h = 0;

  std::error_code ec;
  auto mtime = fs::last_write_time(mod_path, ec);
  auto secs = std::chrono::duration_cast<std::chrono::seconds>(mtime.time_since_epoch())
                  .count();
  h ^= hasher(std::to_string(secs)) + 0x9e3779b9 + (h << 6) + (h >> 2);

  // Sorted top-level entries with their mtimes
  std::vector<std::string> entries;
  for (const auto &entry : fs::directory_iterator(mod_path, ec)) {
    auto name = entry.path().filename().string();
    if (ignored_files_.count(name))
      continue;
    entries.push_back(name);
  }
  std::sort(entries.begin(), entries.end());

  for (const auto &name : entries) {
    h ^= hasher(name) + 0x9e3779b9 + (h << 6) + (h >> 2);
    auto entry_mtime = fs::last_write_time(fs::path(mod_path) / name, ec);
    auto entry_secs =
        std::chrono::duration_cast<std::chrono::seconds>(entry_mtime.time_since_epoch())
            .count();
    h ^= hasher(std::to_string(entry_secs)) + 0x9e3779b9 + (h << 6) + (h >> 2);
  }

  char buf[32];
  snprintf(buf, sizeof(buf), "%016zx", h);
  return std::string(buf);
}

// -- SQLite cache helpers --

void ConflictIndex::ensure_schema(const std::string &db_path) const {
  sqlite3 *db = nullptr;
  if (sqlite3_open(db_path.c_str(), &db) != SQLITE_OK)
    return;

  sqlite3_exec(db, "PRAGMA journal_mode=WAL", nullptr, nullptr, nullptr);
  sqlite3_exec(db,
               "CREATE TABLE IF NOT EXISTS isaac_mod_fingerprints ("
               "  folder TEXT PRIMARY KEY,"
               "  fingerprint TEXT NOT NULL,"
               "  files_json TEXT NOT NULL DEFAULT '',"
               "  token TEXT NOT NULL DEFAULT ''"
               ")",
               nullptr, nullptr, nullptr);

  sqlite3_close(db);
}

std::optional<ConflictIndex::CachedFingerprint>
ConflictIndex::load_cache(const std::string &db_path,
                          const std::string &mod_folder) const {
  sqlite3 *db = nullptr;
  if (sqlite3_open(db_path.c_str(), &db) != SQLITE_OK)
    return std::nullopt;

  sqlite3_stmt *stmt = nullptr;
  const char *sql    = "SELECT fingerprint, files_json, token "
                       "FROM isaac_mod_fingerprints WHERE folder = ?";
  if (sqlite3_prepare_v2(db, sql, -1, &stmt, nullptr) != SQLITE_OK) {
    sqlite3_close(db);
    return std::nullopt;
  }
  sqlite3_bind_text(stmt, 1, mod_folder.c_str(), -1, SQLITE_STATIC);

  CachedFingerprint result;
  if (sqlite3_step(stmt) == SQLITE_ROW) {
    result.fingerprint = reinterpret_cast<const char *>(sqlite3_column_text(stmt, 0));
    result.files_json  = reinterpret_cast<const char *>(sqlite3_column_text(stmt, 1));
    result.token       = reinterpret_cast<const char *>(sqlite3_column_text(stmt, 2));
    sqlite3_finalize(stmt);
    sqlite3_close(db);
    return result;
  }

  sqlite3_finalize(stmt);
  sqlite3_close(db);
  return std::nullopt;
}

void ConflictIndex::save_cache(const std::string &db_path,
                               const std::string &mod_folder,
                               const std::string &fingerprint,
                               const std::vector<std::string> &files,
                               const std::string &token) const {
  sqlite3 *db = nullptr;
  if (sqlite3_open(db_path.c_str(), &db) != SQLITE_OK)
    return;

  std::string files_json;
  for (size_t i = 0; i < files.size(); i++) {
    if (i > 0)
      files_json += '\n';
    files_json += files[i];
  }

  sqlite3_stmt *stmt = nullptr;
  const char *sql    = "INSERT OR REPLACE INTO isaac_mod_fingerprints "
                       "(folder, fingerprint, files_json, token) "
                       "VALUES (?, ?, ?, ?)";
  if (sqlite3_prepare_v2(db, sql, -1, &stmt, nullptr) == SQLITE_OK) {
    sqlite3_bind_text(stmt, 1, mod_folder.c_str(), -1, SQLITE_STATIC);
    sqlite3_bind_text(stmt, 2, fingerprint.c_str(), -1, SQLITE_STATIC);
    sqlite3_bind_text(stmt, 3, files_json.c_str(), -1, SQLITE_STATIC);
    sqlite3_bind_text(stmt, 4, token.c_str(), -1, SQLITE_STATIC);
    sqlite3_step(stmt);
    sqlite3_finalize(stmt);
  }

  sqlite3_close(db);
}

void ConflictIndex::delete_cache(const std::string &db_path,
                                 const std::string &mod_folder) const {
  sqlite3 *db = nullptr;
  if (sqlite3_open(db_path.c_str(), &db) != SQLITE_OK)
    return;

  sqlite3_stmt *stmt = nullptr;
  const char *sql    = "DELETE FROM isaac_mod_fingerprints WHERE folder = ?";
  if (sqlite3_prepare_v2(db, sql, -1, &stmt, nullptr) == SQLITE_OK) {
    sqlite3_bind_text(stmt, 1, mod_folder.c_str(), -1, SQLITE_STATIC);
    sqlite3_step(stmt);
    sqlite3_finalize(stmt);
  }

  sqlite3_close(db);
}

}  // namespace engine
