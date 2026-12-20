#pragma once

// The deploy ledger: the ONE record of what the manager put into the game
// directory. It lives in a single file (.gmm_deploy_ledger) and this module is
// the only code that reads, writes or interprets it.
//
// Per deployed target it records the source it came from, what KIND of
// artifact was created (symlink or real copy) and, for a copy, the size and
// mtime the copy had when it was made. That is what makes "is this still ours?"
// answerable: cleanup only ever removes a target that still matches its entry,
// so a file the user (or a game update) replaced in the meantime is left alone.
//
// File format (UTF-8 text, one entry per line, tab separated):
//   #gmm-ledger<TAB>2
//   <target><TAB><source><TAB><kind L|C|?><TAB><size><TAB><mtime>
// Optional suffix: digest, owner, deploy root, backup root, parked and staged paths.
// Backslash, tab and newline inside paths are escaped as \\ \t \n. Version 1
// files (just "<target><TAB><source>", unescaped) still load; their entries
// have kind '?' and are upgraded the next time the deploy touches them.

#include <cstdint>
#include <filesystem>
#include <map>
#include <string>

namespace engine {

struct LedgerEntry {
  enum class Kind : char { Link = 'L', Copy = 'C', Unknown = '?' };

  std::filesystem::path source;
  Kind kind           = Kind::Unknown;
  std::uintmax_t size = 0;  // Copy: size of the deployed copy
  std::int64_t mtime  = 0;  // Copy: last-write time of the deployed copy (ticks)
  // Optional trailing v2 fields. Parked paths are relative to backup_root.
  std::string digest;
  std::string owner;
  std::filesystem::path root;
  std::filesystem::path backup_root;
  std::filesystem::path parked;
  std::filesystem::path staged;  // only in the pending journal
};

// What is at a target right now, compared with its ledger entry.
enum class TargetState {
  Missing,  // nothing there (already gone)
  Ours,     // still exactly what the deploy created
  Changed,  // something else is there now: do not touch it
};

class DeployLedger {
public:
  using Map = std::map<std::filesystem::path, LedgerEntry>;

  // A missing file is a valid empty ledger. Check read_failed() before mutating targets.
  [[nodiscard]] static DeployLedger load(const std::filesystem::path &file);

  [[nodiscard]] bool read_failed() const { return read_failed_; }

  // Atomic (engine::profile::safe_write_file): a crash leaves either the old
  // ledger or the new one, never a truncated file.
  [[nodiscard]] bool save(const std::filesystem::path &file) const;

  // Describes what is at `target` right now (symlink or regular file) as an
  // entry for `source`. Called right after the deploy created the target.
  [[nodiscard]] static LedgerEntry describe(const std::filesystem::path &target,
                                            const std::filesystem::path &source);

  [[nodiscard]] static TargetState state_of(const std::filesystem::path &target,
                                            const LedgerEntry &entry);

  // target -> source view for callers that only need the mapping.
  [[nodiscard]] std::map<std::filesystem::path, std::filesystem::path> sources() const;

  [[nodiscard]] static std::string record(const LedgerEntry &entry);
  [[nodiscard]] bool valid() const { return !read_failed_; }
  Map entries;

private:
  bool read_failed_ = false;
};

}  // namespace engine
