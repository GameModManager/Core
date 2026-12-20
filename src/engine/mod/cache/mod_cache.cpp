#include "engine/mod/cache/mod_cache.h"
#include "engine/log/logger.h"

#include <sqlite3.h>

namespace engine {
namespace {

CachedMod read_mod(sqlite3_stmt *stmt) {
  auto text = [stmt](int column) {
    const auto *value = sqlite3_column_text(stmt, column);
    return value ? reinterpret_cast<const char *>(value) : "";
  };
  return {text(0), text(1), text(2), text(3), text(4),
          sqlite3_column_int(stmt, 5), sqlite3_column_int(stmt, 6) != 0};
}

}  // namespace

ModCache::ModCache(const std::string &db_path) : db_path_(db_path) {}

ModCache::~ModCache() {
  close();
}

bool ModCache::open() {
  if (is_open())
    return true;

  int rc = sqlite3_open(db_path_.c_str(), &db_);
  if (rc != SQLITE_OK) {
    close();
    Logger::instance().error("Failed to open mod cache: " + db_path_);
    return false;
  }
  if (!create_tables()) {
    close();
    return false;
  }
  Logger::instance().debug("Mod cache opened: " + db_path_);
  return true;
}

void ModCache::close() {
  if (db_) {
    sqlite3_close(db_);
    db_ = nullptr;
  }
}

bool ModCache::create_tables() {
  const char *sql = R"(
        CREATE TABLE IF NOT EXISTS mods (
            id TEXT PRIMARY KEY,
            name TEXT NOT NULL,
            version TEXT DEFAULT '',
            state TEXT DEFAULT 'downloaded',
            path TEXT DEFAULT '',
            priority INTEGER DEFAULT 0,
            enabled INTEGER DEFAULT 1
        );
    )";

  char *err = nullptr;
  int rc    = sqlite3_exec(db_, sql, nullptr, nullptr, &err);
  if (rc != SQLITE_OK) {
    Logger::instance().error(std::string("Failed to create tables: ") +
                             (err ? err : "unknown"));
    sqlite3_free(err);
    return false;
  }
  return true;
}

bool ModCache::add_mod(const CachedMod &mod) {
  const char *sql =
      "INSERT INTO mods (id, name, version, state, path, priority, enabled) "
      "VALUES (?, ?, ?, ?, ?, ?, ?);";

  sqlite3_stmt *stmt = nullptr;
  if (!db_ || sqlite3_prepare_v2(db_, sql, -1, &stmt, nullptr) != SQLITE_OK)
    return false;

  sqlite3_bind_text(stmt, 1, mod.id.c_str(), -1, SQLITE_TRANSIENT);
  sqlite3_bind_text(stmt, 2, mod.name.c_str(), -1, SQLITE_TRANSIENT);
  sqlite3_bind_text(stmt, 3, mod.version.c_str(), -1, SQLITE_TRANSIENT);
  sqlite3_bind_text(stmt, 4, mod.state.c_str(), -1, SQLITE_TRANSIENT);
  sqlite3_bind_text(stmt, 5, mod.path.c_str(), -1, SQLITE_TRANSIENT);
  sqlite3_bind_int(stmt, 6, mod.priority);
  sqlite3_bind_int(stmt, 7, mod.enabled ? 1 : 0);

  const int rc = sqlite3_step(stmt);
  if (rc == SQLITE_CONSTRAINT &&
      sqlite3_extended_errcode(db_) == SQLITE_CONSTRAINT_PRIMARYKEY)
    Logger::instance().warn("Mod cache already contains this ID");
  sqlite3_finalize(stmt);
  return rc == SQLITE_DONE;
}

bool ModCache::update_mod(const CachedMod &mod) {
  const char *sql =
      "UPDATE mods SET name=?, version=?, state=?, path=?, priority=?, enabled=? "
      "WHERE id=?;";

  sqlite3_stmt *stmt = nullptr;
  if (!db_ || sqlite3_prepare_v2(db_, sql, -1, &stmt, nullptr) != SQLITE_OK)
    return false;

  sqlite3_bind_text(stmt, 1, mod.name.c_str(), -1, SQLITE_TRANSIENT);
  sqlite3_bind_text(stmt, 2, mod.version.c_str(), -1, SQLITE_TRANSIENT);
  sqlite3_bind_text(stmt, 3, mod.state.c_str(), -1, SQLITE_TRANSIENT);
  sqlite3_bind_text(stmt, 4, mod.path.c_str(), -1, SQLITE_TRANSIENT);
  sqlite3_bind_int(stmt, 5, mod.priority);
  sqlite3_bind_int(stmt, 6, mod.enabled ? 1 : 0);
  sqlite3_bind_text(stmt, 7, mod.id.c_str(), -1, SQLITE_TRANSIENT);

  const int rc = sqlite3_step(stmt);
  sqlite3_finalize(stmt);
  return rc == SQLITE_DONE;
}

bool ModCache::remove_mod(const std::string &id) {
  const char *sql = "DELETE FROM mods WHERE id=?;";

  sqlite3_stmt *stmt = nullptr;
  if (!db_ || sqlite3_prepare_v2(db_, sql, -1, &stmt, nullptr) != SQLITE_OK)
    return false;

  sqlite3_bind_text(stmt, 1, id.c_str(), -1, SQLITE_TRANSIENT);

  const int rc = sqlite3_step(stmt);
  sqlite3_finalize(stmt);
  return rc == SQLITE_DONE;
}

bool ModCache::set_enabled(const std::string &id, bool enabled) {
  const char *sql = "UPDATE mods SET enabled=? WHERE id=?;";

  sqlite3_stmt *stmt = nullptr;
  if (!db_ || sqlite3_prepare_v2(db_, sql, -1, &stmt, nullptr) != SQLITE_OK)
    return false;

  sqlite3_bind_int(stmt, 1, enabled ? 1 : 0);
  sqlite3_bind_text(stmt, 2, id.c_str(), -1, SQLITE_TRANSIENT);

  const int rc = sqlite3_step(stmt);
  sqlite3_finalize(stmt);
  return rc == SQLITE_DONE;
}

bool ModCache::set_priority(const std::string &id, int priority) {
  const char *sql = "UPDATE mods SET priority=? WHERE id=?;";

  sqlite3_stmt *stmt = nullptr;
  if (!db_ || sqlite3_prepare_v2(db_, sql, -1, &stmt, nullptr) != SQLITE_OK)
    return false;

  sqlite3_bind_int(stmt, 1, priority);
  sqlite3_bind_text(stmt, 2, id.c_str(), -1, SQLITE_TRANSIENT);

  const int rc = sqlite3_step(stmt);
  sqlite3_finalize(stmt);
  return rc == SQLITE_DONE;
}

CachedMod ModCache::get_mod(const std::string &id) const {
  CachedMod mod;
  const char *sql =
      "SELECT id, name, version, state, path, priority, enabled FROM mods WHERE id=?;";

  sqlite3_stmt *stmt = nullptr;
  if (!db_ || sqlite3_prepare_v2(db_, sql, -1, &stmt, nullptr) != SQLITE_OK)
    return mod;

  sqlite3_bind_text(stmt, 1, id.c_str(), -1, SQLITE_TRANSIENT);

  if (sqlite3_step(stmt) == SQLITE_ROW) {
    mod = read_mod(stmt);
  }

  sqlite3_finalize(stmt);
  return mod;
}

std::vector<CachedMod> ModCache::get_all_mods() const {
  std::vector<CachedMod> mods;
  const char *sql =
      "SELECT id, name, version, state, path, priority, enabled FROM mods "
      "ORDER BY priority ASC;";

  sqlite3_stmt *stmt = nullptr;
  if (!db_ || sqlite3_prepare_v2(db_, sql, -1, &stmt, nullptr) != SQLITE_OK)
    return mods;

  while (sqlite3_step(stmt) == SQLITE_ROW) {
    mods.push_back(read_mod(stmt));
  }

  sqlite3_finalize(stmt);
  return mods;
}

std::vector<CachedMod> ModCache::get_enabled_mods() const {
  std::vector<CachedMod> mods;
  const char *sql =
      "SELECT id, name, version, state, path, priority, enabled FROM mods "
      "WHERE enabled=1 ORDER BY priority ASC;";

  sqlite3_stmt *stmt = nullptr;
  if (!db_ || sqlite3_prepare_v2(db_, sql, -1, &stmt, nullptr) != SQLITE_OK)
    return mods;

  while (sqlite3_step(stmt) == SQLITE_ROW) {
    mods.push_back(read_mod(stmt));
  }

  sqlite3_finalize(stmt);
  return mods;
}

}  // namespace engine
