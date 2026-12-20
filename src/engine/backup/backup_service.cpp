#include "engine/backup/backup_service.h"

#include "engine/profile/safe_write_file.h"
#include "engine/game/registry/game_knowledge.h"
#include "engine/modpack/gmmpack/sha256.h"
#include "engine/util/fs_utils.h"
#include "platform/platform.h"

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <ctime>
#include <fstream>
#include <iterator>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>

namespace engine::backup {

namespace {

  // MO2's PATTERN_BACKUP_DATE (mainwindow.cpp:3826). Local time, zero padded.
  constexpr std::size_t kStampLength = 19;  // yyyy_MM_dd_hh_mm_ss
  // Ceiling on the `-N` disambiguator's digits: `copy` is an int, so 9 is the
  // largest count that cannot overflow it.
  constexpr std::size_t kMaxCopyDigits = 9;

  std::tm local_calendar(std::chrono::system_clock::time_point tp) {
    return engine::local_time(std::chrono::system_clock::to_time_t(tp));
  }

  std::string format_stamp(std::chrono::system_clock::time_point tp) {
    const auto tm = local_calendar(tp);
    std::string out;
    // Appended field by field rather than through one snprintf: a format string
    // cannot prove its own output fits the buffer, and the compiler is right to
    // warn about it.
    auto append_padded = [&out](int value, std::size_t width) {
      const std::string text = std::to_string(value);
      if (text.size() < width)
        out.append(width - text.size(), '0');
      out += text;
    };
    append_padded(tm.tm_year + 1900, 4);
    for (const int value :
         {tm.tm_mon + 1, tm.tm_mday, tm.tm_hour, tm.tm_min, tm.tm_sec}) {
      out.push_back('_');
      append_padded(value, 2);
    }
    return out;
  }

  // Exactly `count` digits from `at`. A hand-rolled check beats <cctype> here:
  // isdigit() is UB on a negative char and locale-dependent.
  bool all_digits(std::string_view text, std::size_t at, std::size_t count) {
    for (std::size_t i = 0; i < count; ++i) {
      const char c = text[at + i];
      if (c < '0' || c > '9')
        return false;
    }
    return true;
  }

  int field(std::string_view text, std::size_t at, std::size_t count) {
    int value = 0;
    for (std::size_t i = 0; i < count; ++i)
      value = value * 10 + (text[at + i] - '0');
    return value;
  }

  // Six ASCII letters and nothing else. MO2's regex is `\.([A-Za-z]{6})`
  // (mainwindow.cpp:3862): it identifies an orphaned atomic-write temporary
  // left by a crash, which is not a backup and must be labelled as such.
  bool is_six_letters(const std::string &text) {
    if (text.size() != 6)
      return false;
    return std::all_of(text.begin(), text.end(), [](unsigned char c) {
      return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z');
    });
  }

  // OUR OWN atomic-write temporary: safe_write_file names its temp
  // `<target>.tmp<pid>_<counter>` (safe_write_file.cpp:64), so the suffix is
  // `tmp<pid>_<n>`. MO2's six-letter test never matches it, which would leave a
  // half-written plugins.txt - exactly the bad backup design 6.1 calls the
  // realistic one - listed with no warning at all.
  bool is_our_atomic_temp(const std::string &text) {
    const std::string prefix = "tmp";
    if (text.size() <= prefix.size() + 2 || text.compare(0, prefix.size(), prefix) != 0)
      return false;
    const std::size_t underscore = text.find('_', prefix.size());
    if (underscore == std::string::npos || underscore == prefix.size() ||
        underscore + 1 == text.size())
      return false;
    return all_digits(text, prefix.size(), underscore - prefix.size()) &&
           all_digits(text, underscore + 1, text.size() - underscore - 1);
  }

  struct SourceRead {
    bool exists   = false;
    bool readable = false;
    std::string bytes;
  };

  SourceRead read_source(const std::filesystem::path &source) {
    SourceRead read;
    std::error_code ec;
    read.exists = std::filesystem::is_regular_file(source, ec);
    if (!read.exists)
      return read;
    std::ifstream in(source, std::ios::binary);
    if (!in)
      return read;
    read.bytes.assign(std::istreambuf_iterator<char>(in),
                      std::istreambuf_iterator<char>());
    // An empty backup is legal; a stream that died mid-read is not.
    read.readable = in.good() || in.eof();
    return read;
  }

  // Can `file` be opened for writing WITHOUT creating it? `std::ofstream` with
  // any mode creates a missing file, which on the error path would leave a
  // 0-byte live file behind - and an empty plugins.txt reads as a perfectly
  // valid load order of zero plugins. fstream(in|out) opens only an existing
  // file and touches nothing.
  //
  // This replaces a permissions-mode pre-check on the PARENT directory, which
  // was both wrong (it refused a writable directory whose owner bit was clear -
  // ntfs-3g, exFAT, CIFS - and accepted a read-only file in a writable one) and
  // redundant: safe_write_file already returns a bool and leaves the target
  // untouched when it fails.
  bool file_is_openable(const std::filesystem::path &file) {
    std::fstream probe(file, std::ios::in | std::ios::out);
    return probe.is_open();
  }

  // Claim a fresh sibling directory so safe_write_file can replace only our
  // staging file. The live name may have reappeared since the safety copy.
  std::error_code recreate_missing(const std::filesystem::path &file,
                                   const std::string &bytes) {
    static std::atomic<unsigned long long> counter{0};
    const auto prefix =
        ".restore-" + std::to_string(engine::current_process_id()) + "-";
    for (int attempt = 0; attempt < 32; ++attempt) {
      const auto scratch =
          file.parent_path() / (prefix + std::to_string(counter.fetch_add(1)));
      std::error_code ec;
      if (!std::filesystem::create_directory(scratch, ec)) {
        if (!ec || ec == std::errc::file_exists)
          continue;
        return ec;
      }

      const auto staged = scratch / "content";
      const auto error = profile::safe_write_file(staged, bytes)
                             ? engine::rename_no_replace(staged, file)
                             : std::make_error_code(std::errc::io_error);
      if (error)
        std::filesystem::remove(staged, ec);
      std::filesystem::remove(scratch, ec);
      return error;
    }
    return std::make_error_code(std::errc::file_exists);
  }

  // Every `<live file name>.<suffix>` regular sibling of `live`.
  std::vector<BackupEntry> siblings_of(const std::filesystem::path &live) {
    std::vector<BackupEntry> entries;
    const auto directory = live.parent_path();
    if (directory.empty())
      return entries;

    const std::string prefix = live.filename().string() + ".";
    std::error_code ec;
    for (const auto &entry : std::filesystem::directory_iterator(directory, ec)) {
      if (ec)
        break;
      std::error_code file_ec;
      // Regular files only: a directory cannot be a backup.
      if (!entry.is_regular_file(file_ec))
        continue;
      const auto name = entry.path().filename().string();
      if (name.size() <= prefix.size() || name.compare(0, prefix.size(), prefix) != 0)
        continue;
      BackupEntry be;
      be.suffix         = name.substr(prefix.size());
      be.path           = entry.path();
      be.stamp_key      = stamp_key(be.suffix);
      be.copy_index     = stamp_copy_index(be.suffix);
      be.is_stamp       = be.stamp_key != 0;
      be.is_orphan_temp = is_six_letters(be.suffix) || is_our_atomic_temp(be.suffix);
      entries.push_back(std::move(be));
    }
    return entries;
  }

  // Keep the `kKeepCount` newest stamped backups of `live`; evict the rest.
  //
  // Entries whose suffix must never be evicted. Two reasons to be on the list:
  //   - the stamp just created, because a backwards clock jump (or a DST
  //     fall-back that repeats a local hour) makes it the OLDEST by stamp, and
  //     evicting it would delete the newest thing the user did - the exact
  //     outcome the rule exists to prevent;
  //   - on the restore path, the stamp being restored, so the backup the user
  //     picked cannot be pushed out of history by the safety copy that restore
  //     takes. It vanishes from the picker afterwards if it does.
  // A protected entry in the eviction set is skipped and the next-oldest goes.
  void sweep(const std::filesystem::path &live,
             const std::vector<std::string> &protected_stamps) {
    std::vector<BackupEntry> stamped;
    for (auto &entry : siblings_of(live)) {
      if (entry.is_stamp)
        stamped.push_back(std::move(entry));
    }
    if (stamped.size() <= kKeepCount)
      return;

    // Oldest first. Two copies of the SAME second share a stamp_key, so the
    // copy index breaks the tie numerically: a name sort puts "...-10" before
    // "...-2" and would evict the newest of them.
    std::stable_sort(stamped.begin(), stamped.end(),
                     [](const BackupEntry &a, const BackupEntry &b) {
                       if (a.stamp_key != b.stamp_key)
                         return a.stamp_key < b.stamp_key;
                       return a.copy_index < b.copy_index;
                     });

    std::size_t to_drop = stamped.size() - kKeepCount;
    for (const auto &entry : stamped) {
      if (to_drop == 0)
        return;
      if (std::find(protected_stamps.begin(), protected_stamps.end(), entry.suffix) !=
          protected_stamps.end())
        continue;
      std::error_code ec;
      std::filesystem::remove(entry.path, ec);
      --to_drop;
    }
  }

  // The first unused `<file>.<stamp>`, appending `-2`, `-3`, ... while the
  // plain stamp is taken. MO2 has no such check, so a same-second double click
  // silently overwrites the first backup (design 6.7).
  std::string unique_stamp(const std::vector<std::filesystem::path> &files,
                           std::chrono::system_clock::time_point now) {
    const std::string base = format_stamp(now);
    auto taken             = [&](const std::string &candidate) {
      std::error_code ec;
      return std::any_of(
          files.begin(), files.end(), [&](const std::filesystem::path &f) {
            return std::filesystem::exists(backup_path_for(f, candidate), ec);
          });
    };
    std::string stamp = base;
    for (int n = 2; taken(stamp); ++n)
      stamp = base + "-" + std::to_string(n);
    return stamp;
  }

  // Copy every file to `<file>.<stamp>`, then sweep each file's own history.
  // No flush: the caller decides whether the live files need making current
  // first (that is what separates a backup from the safety copy taken on the
  // restore path). `extra_protected` holds any further suffix the sweep must
  // not evict - the restore path passes the stamp being restored.
  BackupResult copy_with_stamp(const std::vector<std::filesystem::path> &files,
                               const std::string &stamp,
                               const std::vector<std::string> &extra_protected = {}) {
    BackupResult result;
    result.stamp = stamp;

    // The stamp just created is always protected from the sweep; the restore
    // path adds the stamp it is restoring, so the safety copy cannot push the
    // backup the user picked out of the history they are looking at.
    std::vector<std::string> protected_stamps;
    protected_stamps.reserve(extra_protected.size() + 1);
    protected_stamps.push_back(stamp);
    protected_stamps.insert(protected_stamps.end(), extra_protected.begin(),
                            extra_protected.end());

    for (const auto &file : files) {
      FileResult fr;
      fr.file = file.filename().string();
      std::error_code ec;
      if (!std::filesystem::is_regular_file(file, ec)) {
        fr.failure = RestoreFailure::MissingLiveFile;
        fr.detail  = "the file does not exist";
        result.files.push_back(std::move(fr));
        continue;
      }
      // copy_file's result IS the feature: ignoring it is how a backup reports
      // success while having done nothing (design 6.6).
      if (!std::filesystem::copy_file(file, backup_path_for(file, stamp),
                                      std::filesystem::copy_options::overwrite_existing,
                                      ec)) {
        fr.failure = RestoreFailure::WriteFailed;
        fr.detail  = ec.message();
        result.files.push_back(std::move(fr));
        // No sweep on a failed copy: nothing was added to this file's history,
        // and evicting now would make room for nothing while quietly dropping
        // an existing backup the user may still want.
        continue;
      }
      fr.ok = true;
      result.files.push_back(std::move(fr));
      // Swept per source file, so a failure on one never takes another's
      // history with it (MO2 :3833-3834 also sweeps once per source file), and
      // only after the copy landed.
      sweep(file, protected_stamps);
    }
    return result;
  }

  // The calendar key. Monotonic in the wall-clock fields (years, then months,
  // days, hours, minutes, seconds) and nothing else: no timezone offset and no
  // DST folding, so two stamps compare the way their names read. That is the
  // point of parsing instead of string-comparing - MO2's QDir::Name order only
  // works because the stamp happens to be fixed-width (design 6.4).
  constexpr std::int64_t calendar_key(int year, int month, int day, int hour,
                                      int minute, int second) {
    // Append each two-digit field to form YYYYMMDDhhmmss.
    std::int64_t key = year;
    key = key * 100 + month;
    key = key * 100 + day;
    key = key * 100 + hour;
    key = key * 100 + minute;
    return key * 100 + second;
  }

  // Split a suffix into its calendar key and its same-second disambiguator. The
  // key is 0 and the copy index 0 when the suffix is not a stamp at all.
  void parse_stamp(const std::string &suffix, std::int64_t *key, int *copy) {
    *key  = 0;
    *copy = 0;
    if (suffix.size() < kStampLength)
      return;

    // Fixed shape first: `yyyy_MM_dd_hh_mm_ss`, so the separators sit at
    // indices 4, 7, 10, 13 and 16 and every other character of the 19 is a
    // digit.
    if (suffix[4] != '_' || suffix[7] != '_' || suffix[10] != '_' ||
        suffix[13] != '_' || suffix[16] != '_')
      return;
    if (!all_digits(suffix, 0, 4) || !all_digits(suffix, 5, 2) ||
        !all_digits(suffix, 8, 2) || !all_digits(suffix, 11, 2) ||
        !all_digits(suffix, 14, 2) || !all_digits(suffix, 17, 2))
      return;

    // Range check: `9999_99_99_99_99_99` has the right shape and is not a moment
    // in time. MO2's strict regex accepts it; we do not, because a name that is
    // not a stamp must never be a candidate for eviction (design 6.5).
    const int year   = field(suffix, 0, 4);
    const int month  = field(suffix, 5, 2);
    const int day    = field(suffix, 8, 2);
    const int hour   = field(suffix, 11, 2);
    const int minute = field(suffix, 14, 2);
    const int second = field(suffix, 17, 2);
    if (month < 1 || month > 12 || day < 1 || day > 31 || hour > 23 || minute > 59 ||
        second > 59)
      return;

    // Optional `-N` same-second disambiguator, at least one digit and at most
    // kMaxCopyDigits of them: `copy` is an int and the suffix comes from a file
    // NAME, so an unbounded parse of `...-99999999999` is signed-overflow UB
    // and would order the entry by garbage.
    if (suffix.size() > kStampLength) {
      const std::size_t digits = suffix.size() - kStampLength - 1;
      if (suffix[kStampLength] != '-' || digits == 0 || digits > kMaxCopyDigits ||
          !all_digits(suffix, kStampLength + 1, digits))
        return;
      for (std::size_t i = kStampLength + 1; i < suffix.size(); ++i)
        *copy = *copy * 10 + (suffix[i] - '0');
    }

    *key = calendar_key(year, month, day, hour, minute, second);
  }

}  // namespace

std::int64_t stamp_key(const std::string &suffix) {
  std::int64_t key = 0;
  int copy         = 0;
  parse_stamp(suffix, &key, &copy);
  return key;
}

int stamp_copy_index(const std::string &suffix) {
  std::int64_t key = 0;
  int copy         = 0;
  parse_stamp(suffix, &key, &copy);
  return copy;
}

bool is_backup_stamp(const std::string &suffix) {
  return stamp_key(suffix) != 0;
}

std::filesystem::path backup_path_for(const std::filesystem::path &live,
                                      const std::string &stamp) {
  return live.parent_path() / (live.filename().string() + "." + stamp);
}

bool BackupResult::ok() const {
  return !files.empty() &&
         std::all_of(files.begin(), files.end(), [](const FileResult &f) {
           return f.ok;
         });
}

bool RestoreResult::ok() const {
  return !files.empty() &&
         std::all_of(files.begin(), files.end(), [](const FileResult &f) {
           return f.ok;
         });
}

bool RestoreResult::any_restored() const {
  return std::any_of(files.begin(), files.end(), [](const FileResult &f) {
    return f.ok;
  });
}

std::vector<std::filesystem::path>
backup_files(BackupKind kind, const profile::ProfileManager &profile) {
  switch (kind) {
  case BackupKind::LoadOrder:
    return {profile.plugins_path(), profile.loadorder_path(),
            profile.lockedorder_path()};
  case BackupKind::ModList:
    return {profile.modlist_path()};
  }
  return {};
}

std::vector<BackupEntry> list_backups(const std::filesystem::path &anchor) {
  auto entries = siblings_of(anchor);
  // Newest first by the parsed stamp, then by the same-second copy index
  // numerically; suffix-descending as the final tiebreak so the order is total
  // and deterministic. MO2 sorts by name and iterates in reverse
  // (mainwindow.cpp:3855-3867); the parsed key replaces the string comparison,
  // and the non-stamp branches (crash-orphan temporary, hand-made copy) sink
  // below every real backup, which is where a user should look last.
  std::stable_sort(entries.begin(), entries.end(),
                   [](const BackupEntry &a, const BackupEntry &b) {
                     if (a.stamp_key != b.stamp_key)
                       return a.stamp_key > b.stamp_key;
                     if (a.copy_index != b.copy_index)
                       return a.copy_index > b.copy_index;
                     return a.suffix > b.suffix;
                   });
  return entries;
}

BackupResult create_backup(const std::vector<std::filesystem::path> &files,
                           const FlushFn &flush,
                           std::chrono::system_clock::time_point now) {
  BackupResult result;
  if (files.empty())
    return result;

  // Flush FIRST (MO2 does too: savePluginList :3843, writeModlistNow :3920) so
  // the copy is of current state and not of whatever the debounced writer last
  // happened to emit. A flush that fails aborts the whole backup.
  if (!flush || !flush()) {
    for (const auto &file : files) {
      FileResult fr;
      fr.file    = file.filename().string();
      fr.failure = RestoreFailure::FlushFailed;
      result.files.push_back(std::move(fr));
    }
    return result;
  }

  return copy_with_stamp(files, unique_stamp(files, now));
}

BackupResult create_backup(BackupKind kind, const profile::ProfileManager &profile,
                           const FlushFn &flush,
                           std::chrono::system_clock::time_point now) {
  return create_backup(backup_files(kind, profile), flush, now);
}

RestoreResult restore_backup(const std::vector<std::filesystem::path> &files,
                             const std::string &stamp,
                             std::chrono::system_clock::time_point now) {
  RestoreResult result;
  if (files.empty())
    return result;

  // 1. Read every source up front. Reading later would race the safety backup's
  //    retention sweep, which can evict the very backup being restored - the
  //    oldest of ten is a perfectly ordinary thing to pick.
  std::vector<SourceRead> reads;
  reads.reserve(files.size());
  std::transform(files.begin(), files.end(), std::back_inserter(reads),
                 [&stamp](const std::filesystem::path &file) {
                   return read_source(backup_path_for(file, stamp));
                 });

  // 2. Safety backup of the live files, before the first write and attempted
  //    whatever happens next: MO2 has no such copy, so a wrong restore there
  //    leaves the user with nothing to go back to. No flush here - the point is
  //    to capture the on-disk bytes as they are right now. The stamp being
  //    restored is protected from the sweep so the copy cannot push the backup
  //    the user picked out of history.
  const auto safety = copy_with_stamp(files, unique_stamp(files, now), {stamp});
  if (std::any_of(safety.files.begin(), safety.files.end(),
                  [](const FileResult &copy) { return copy.ok; }))
    result.safety_stamp = safety.stamp;
  result.safety_ok = safety.ok();

  // 3. Write each file independently. Never short-circuit: MO2 ||-chains its
  //    three copies (mainwindow.cpp:3904-3906), so a plugins.txt failure skips
  //    the other two and the profile ends up mixed with no statement that it
  //    is. Every failure is reported by name so the user knows which half of
  //    the profile is now stale.
  for (std::size_t i = 0; i < files.size(); ++i) {
    const auto &file = files[i];
    FileResult fr;
    fr.file = file.filename().string();

    // MissingLiveFile also covers non-files and failed status queries. Only
    // recreate a confirmed absent entry, never replace a dangling symlink.
    std::error_code ec;
    const bool can_recreate =
        safety.files[i].failure == RestoreFailure::MissingLiveFile &&
        reads[i].readable &&
        std::filesystem::symlink_status(file, ec).type() ==
            std::filesystem::file_type::not_found &&
        (!ec || ec == std::errc::no_such_file_or_directory);
    if (!safety.files[i].ok && !can_recreate) {
      // The safety copy of THIS file failed. Writing it now would destroy a
      // state there is no copy of, which is the one outcome the safety backup
      // exists to prevent - so leave it alone and say so. Its siblings still
      // restore, which is why this is per file and not a set-wide abort.
      fr.failure = RestoreFailure::SafetyBackupFailed;
      fr.detail  = safety.files[i].detail;
    } else if (!reads[i].exists) {
      fr.failure = RestoreFailure::NoSuchBackup;
      fr.detail  = stamp;
    } else if (!reads[i].readable) {
      fr.failure = RestoreFailure::UnreadableBackup;
    } else if (can_recreate) {
      if (const auto error = recreate_missing(file, reads[i].bytes)) {
        fr.failure = error == std::errc::permission_denied
                         ? RestoreFailure::NotWritable
                         : RestoreFailure::WriteFailed;
        fr.detail = error.message();
      } else {
        fr.ok = true;
      }
    } else if (!profile::safe_write_file(file, reads[i].bytes)) {
      // safe_write_file reports a bool and nothing else; re-probe the target so
      // the report can name the reason instead of shrugging with "failed". The
      // probe opens WITHOUT creating, so a file that was missing cannot be left
      // behind as a 0-byte file that reads as a valid empty load order.
      fr.failure = file_is_openable(file) ? RestoreFailure::WriteFailed
                                          : RestoreFailure::NotWritable;
      fr.detail  = fr.failure == RestoreFailure::NotWritable
                       ? "permission denied"
                       : "the write did not complete";
    } else {
      fr.ok = true;
    }
    result.files.push_back(std::move(fr));
  }
  return result;
}

namespace {
  namespace fs = std::filesystem;

  // A dangling link occupies a name too. Only a definite "not found" is free.
  bool vacant(const fs::path &path, std::error_code &ec) {
    if (fs::symlink_status(path, ec).type() != fs::file_type::not_found ||
        (ec && ec != std::errc::no_such_file_or_directory))
      return false;
    ec.clear();
    return true;
  }

  fs::path next_backup(const fs::path &mod_dir, fs::path *staging,
                       std::error_code &ec) {
    for (std::size_t index = 1; index <= 10000; ++index) {
      auto target = mod_dir;
      target += "_backup";
      if (index > 1)
        target += std::to_string(index);
      if (!vacant(target, ec)) {
        if (ec)
          return {};
        continue;
      }

      // Claim a scanner-excluded sibling per destination. Concurrent writers
      // and interrupted copies occupy their own slots, never reused or swept.
      // Hash only to bound the filename length. A collision skips a slot.
      auto scratch = mod_dir.parent_path() /
                     (".gmm_backup_" + std::to_string(fs::hash_value(target.filename())));
      if (!vacant(scratch, ec)) {
        if (ec)
          return {};
        continue;
      }
      if (staging) {
        if (!fs::create_directory(scratch, ec)) {
          if (ec)
            return {};
          continue;
        }
        // Another writer may have published between the first probe
        // and our reservation, freeing the staging name in the process.
        if (!vacant(target, ec)) {
          std::error_code cleanup;
          fs::remove(scratch, cleanup);
          if (!ec)
            ec = cleanup;
          if (ec)
            return {};
          continue;
        }
        *staging = std::move(scratch);
      }
      return target;
    }
    ec = std::make_error_code(std::errc::file_exists);
    return {};
  }

  bool valid_marker(const std::string &file) {
    return !file.empty() && file != "." && file != ".." &&
           file.find_first_of("/\\:") == std::string::npos &&
           file.find('\0') == std::string::npos;
  }

  // An ordinary sentinel (including an empty one) belongs to the source.
  // Only this exact payload is ours to consume when promoting a backup.
  const std::string kEnabledBackup = "GameModManager: enabled before backup v1\n";

  bool synthetic_marker(const fs::path &path, std::error_code &ec) {
    if (vacant(path, ec) || ec)
      return false;
    if (!fs::is_regular_file(fs::symlink_status(path, ec))) {
      if (!ec)
        ec = std::make_error_code(std::errc::invalid_argument);
      return false;
    }
    if (fs::file_size(path, ec) != kEnabledBackup.size() || ec)
      return false;
    std::ifstream in(path, std::ios::binary);
    std::string bytes(kEnabledBackup.size(), ' ');
    if (!in.read(bytes.data(), bytes.size()))
      ec = std::make_error_code(std::errc::io_error);
    return !ec && bytes == kEnabledBackup;
  }

  // A copied root can be read-only. Never chmod a replacement directory
  // or follow a link, and drop temporary access before any lengthy recheck.
  class MarkerAccess {
  public:
    MarkerAccess(const fs::path &root, const DirectoryMatch &matches)
        : root_(root), matches_(matches) {}

    bool grant(fs::perms needed, std::error_code &ec) {
      const auto status = fs::symlink_status(root_, ec);
      if (ec || !fs::is_directory(status) || !matches_(root_) ||
          status.permissions() == fs::perms::unknown)
        return false;
      if ((status.permissions() & needed) == needed)
        return true;
      fs::permissions(root_, status.permissions() | needed,
                      fs::perm_options::replace | fs::perm_options::nofollow, ec);
      if (ec)
        return false;
      if (!original_)
        original_ = status.permissions();
      return matches_(root_);
    }

    bool reset() {
      if (!original_)
        return true;
      if (!matches_(root_))
        return false;
      std::error_code ec;
      fs::permissions(root_, *original_,
                      fs::perm_options::replace | fs::perm_options::nofollow, ec);
      if (ec)
        return false;
      original_.reset();
      return true;
    }

    ~MarkerAccess() { reset(); }

  private:
    const fs::path &root_;
    const DirectoryMatch &matches_;
    std::optional<fs::perms> original_;
  };

  struct BackupDirectory {
    fs::path path;
    fs::perms mode;
  };

  void copy_mod_tree(const fs::path &source, const fs::path &staging,
                     std::vector<BackupDirectory> &directories, std::error_code &ec) {
    fs::recursive_directory_iterator it(source, ec), end;
    for (; !ec && it != end; it.increment(ec)) {
      const auto &path = it->path();
      const auto status = it->symlink_status(ec);
      if (ec)
        return;
      const auto dest = staging / path.lexically_relative(source);
      if (fs::is_directory(status)) {
        if (fs::create_directory(dest, ec)) {
          directories.push_back({dest, status.permissions()});
          fs::permissions(dest, fs::perms::owner_all, ec);
          if (ec)
            return;
          continue;
        }
      } else if (fs::is_symlink(status)) {
        fs::copy_symlink(path, dest, ec);
        if (!ec)
          continue;
      } else if (fs::is_regular_file(status)) {
        if (fs::copy_file(path, dest, ec))
          continue;
      } else {
        ec = std::make_error_code(std::errc::operation_not_supported);
        return;
      }
      if (!ec)
        ec = std::make_error_code(std::errc::file_exists);
      return;
    }
  }
}  // namespace

std::filesystem::path generate_backup_name(const std::filesystem::path &mod_dir) {
  std::error_code ec;
  return next_backup(mod_dir, nullptr, ec);
}

ModBackupResult create_mod_backup(const std::filesystem::path &mod_dir) {
  return create_mod_backup(mod_dir, kDefaultDisableMechanism);
}

ModBackupResult create_mod_backup(const fs::path &mod_dir,
                                  const std::string &disable_file) {
  ModBackupResult result;
  std::error_code ec;
  const auto filename = mod_dir.filename().u8string();
  const std::string name(filename.begin(), filename.end());
  const auto source = fs::symlink_status(mod_dir, ec);
  if (name.empty() || name == "." || name == ".." || name.starts_with(".gmm_") ||
      name.find('\0') != std::string::npos ||
      !restored_mod_name(name).empty() || ec || !fs::is_directory(source)) {
    result.error = ec ? ec.message() : "invalid mod folder for backup";
    return result;
  }

  if (!valid_marker(disable_file)) {
    result.error = "invalid disable sentinel";
    return result;
  }
  fs::path staging;
  const auto target = next_backup(mod_dir, &staging, ec);
  if (ec) {
    result.error = ec.message();
    return result;
  }
  // Keep the entire tree private while populating it. Apply access modes
  // children first so read-only parents never prevent copying or chmod.
  std::vector<BackupDirectory> directories{{staging, source.permissions()}};
  fs::permissions(staging, fs::perms::owner_all, ec);
  if (!ec)
    copy_mod_tree(mod_dir, staging, directories, ec);
  const auto marker = staging / disable_file;
  if (!ec && synthetic_marker(marker, ec))
    ec = std::make_error_code(std::errc::file_exists);
  if (!ec && vacant(marker, ec) &&
      write_exclusive_file(marker, kEnabledBackup,
                           fs::perms::owner_read | fs::perms::owner_write) !=
          ExclusiveWriteResult::Written)
    ec = std::make_error_code(std::errc::io_error);
  constexpr auto access =
      fs::perms::owner_all | fs::perms::group_all | fs::perms::others_all;
  auto finalized = directories.end();
  while (!ec && finalized != directories.begin()) {
    const auto &directory = *std::prev(finalized);
    if (directory.mode == fs::perms::unknown)
      ec = std::make_error_code(std::errc::operation_not_supported);
    else
      fs::permissions(directory.path, directory.mode & access, ec);
    if (!ec)
      --finalized;
  }
  if (!ec)
    ec = rename_no_replace(staging, target);
  if (ec) {
    result.error = ec.message();
    std::error_code cleanup;
    // A failed publication may leave read-only directories. Restore owner
    // access from the root down before removing only our staging tree.
    for (; finalized != directories.end(); ++finalized) {
      fs::permissions(finalized->path, fs::perms::owner_all,
                      fs::perm_options::replace | fs::perm_options::nofollow, cleanup);
      if (cleanup)
        break;
    }
    if (!cleanup)
      fs::remove_all(staging, cleanup);
    if (cleanup)
      result.error += "; failed to remove " + staging.filename().string() +
                      ": " + cleanup.message();
    return result;
  }
  result.ok   = true;
  result.path = target;
  return result;
}

std::string restored_mod_name(const std::string &backup_name) {
  static constexpr std::string_view kSuffix = "_backup";
  // MO2's regex is `(.*)_backup[0-9]*$`: the digits come AFTER the suffix, so
  // the scan peels them off first and then requires the suffix to end there.
  // Digits anywhere else are part of the name, which is what keeps "Foo_backup2x"
  // what it is.
  std::size_t end = backup_name.size();
  while (end > 0 && backup_name[end - 1] >= '0' && backup_name[end - 1] <= '9')
    --end;
  if (end <= kSuffix.size())
    return {};
  if (backup_name.compare(end - kSuffix.size(), kSuffix.size(), kSuffix) != 0)
    return {};
  // MO2's `(.*)` also matches the empty string; a mod with no name is not a
  // mod, and restoring into one would be a rename onto the mods dir itself.
  return backup_name.substr(0, end - kSuffix.size());
}

ModBackupResult restore_mod_backup(const std::filesystem::path &mods_dir,
                                   const std::filesystem::path &backup_dir,
                                   const std::string &restored_name) {
  return restore_mod_backup(mods_dir, backup_dir, restored_name, kDefaultDisableMechanism);
}

fs::path install_backup_root(const fs::path &mods_dir) {
  std::error_code ec;
  if (mods_dir.empty())
    return {};
  auto root = fs::canonical(mods_dir, ec);
  if (ec || root == root.root_path() || !fs::is_directory(root, ec))
    return {};
  root += ".backups";
  return root;
}

namespace {
  bool install_backup_name(const fs::path &path, const std::string &mod_name) {
    const auto file = path_to_utf8(path.filename());
    // InstallStage emits the bare suffix, then 1, 2, ... without leading zeros.
    return !mod_name.empty() && restored_mod_name(file) == mod_name &&
           sanitize_mod_folder(mod_name) == mod_name &&
           !file.starts_with(mod_name + "_backup0");
  }

  struct RestoreEntry {
    fs::file_type type;
    fs::path::string_type link;
    std::string chunks;
    bool operator==(const RestoreEntry &) const = default;
  };

  using RestoreTree = std::map<fs::path, RestoreEntry>;
  enum class Capture { Mod, InstallBackup, InspectForPicker };

  // Compare names relative to the root so parking it does not change the
  // snapshot. Record raw link text, never the contents of a link's referent.
  std::optional<RestoreTree> capture_tree(const fs::path &root,
                                          const DirectoryMatch &matches,
                                          Capture kind = Capture::Mod) {
    if (!matches || !matches(root))
      return std::nullopt;
    RestoreTree tree;
    std::error_code ec;
    std::vector<uint8_t> buffer;
    fs::recursive_directory_iterator it(root, ec), end;
    for (; !ec && it != end; it.increment(ec)) {
      const auto &path = it->path();
      const auto status = it->symlink_status(ec);
      if (ec)
        return std::nullopt;
      RestoreEntry entry;
      entry.type = status.type();
      if (fs::is_symlink(status)) {
        // InstallStage accepts only ordinary files and directories.
        if (kind != Capture::Mod)
          return std::nullopt;
        it.disable_recursion_pending();
        entry.link = fs::read_symlink(path, ec).native();
        if (ec)
          return std::nullopt;
      } else if (fs::is_directory(status)) {
        // Reject directory reparse points reported as ordinary directories.
        if (!pin_directory(path))
          return std::nullopt;
      } else if (fs::is_regular_file(status)) {
        std::ifstream in(path, std::ios::binary);
        if (!in)
          return std::nullopt;
        if (kind == Capture::InspectForPicker)
          continue;
        if (buffer.empty())
          buffer.resize(256 * 1024);
        while (in) {
          in.read(reinterpret_cast<char *>(buffer.data()), buffer.size());
          if (in.gcount() > 0)
            entry.chunks += gmmpack::sha256_hex(buffer.data(), in.gcount());
        }
        if (in.bad() || !in.eof())
          return std::nullopt;
      } else {
        return std::nullopt;
      }
      if (kind != Capture::InspectForPicker)
        tree.emplace(path.lexically_relative(root), std::move(entry));
    }
    if (ec || !matches(root))
      return std::nullopt;
    return tree;
  }
}  // namespace

std::vector<InstallBackup> list_install_backups(const fs::path &mods_dir,
                                                const std::string &mod_name) {
  const auto root = install_backup_root(mods_dir);
  if (root.empty())
    return {};
  const auto matches_root = pin_directory(root);
  if (!matches_root)
    return {};
  std::vector<InstallBackup> backups;
  std::error_code ec;
  for (fs::directory_iterator it(root, ec), end; !ec && it != end; it.increment(ec)) {
    const auto path = it->path();
    if (!install_backup_name(path, mod_name))
      continue;
    const auto matches = pin_directory(path);
    if (!matches_root(root) || !capture_tree(path, matches, Capture::InspectForPicker))
      continue;
    backups.push_back({path, [root, path, matches_root, matches] {
                         return matches_root(root) && matches(path);
                       }});
  }
  if (ec || !matches_root(root))
    return {};
  std::sort(backups.begin(), backups.end(), [](const auto &a, const auto &b) {
    // The common prefix makes length followed by lexical order numeric.
    const auto &x = a.path.native();
    const auto &y = b.path.native();
    return x.size() == y.size() ? x < y : x.size() < y.size();
  });
  return backups;
}

ModBackupResult restore_mod_backup(const fs::path &mods_dir, const fs::path &backup_dir,
                                   const std::string &restored_name,
                                   const std::string &disable_file) {
  return restore_mod_backup(mods_dir, backup_dir, restored_name, disable_file,
                            [] { return true; });
}

ModBackupResult restore_mod_backup(const fs::path &mods_dir, const fs::path &backup_dir,
                                   const std::string &restored_name,
                                   const std::string &disable_file,
                                   const std::function<bool()> &confirm_overwrite) {
  namespace fs = std::filesystem;
  ModBackupResult result;
  std::error_code ec;
  const auto name = path_from_utf8(restored_name);
  const bool install = backup_dir != mods_dir / backup_dir.filename();
  if (name.empty() || name != name.filename() || name == "." || name == ".." ||
      restored_name.find('\0') != std::string::npos ||
      restored_mod_name(path_to_utf8(backup_dir.filename())) != restored_name) {
    result.error = "this is not a backup directory";
    return result;
  }
  const auto root = backup_dir.parent_path();
  DirectoryMatch root_matches;
  DirectoryMatch mods_matches;
  fs::path canonical_mods;
  if (install)
    canonical_mods = fs::canonical(mods_dir, ec);
  if (install && (ec || root.empty() || root != install_backup_root(mods_dir) ||
                  !install_backup_name(backup_dir, restored_name) ||
                  !(mods_matches = pin_directory(canonical_mods)) ||
                  !(root_matches = pin_directory(root)))) {
    result.error = "this is not an install backup directory";
    return result;
  }
  // Pin both ends of a cross-directory restore. A redirect of the configured
  // mods root during confirmation must not change the authorized sibling.
  const auto root_intact = [&] {
    return !install || (root_matches(root) && mods_matches(canonical_mods) &&
                        root == install_backup_root(mods_dir));
  };
  const auto backup_matches = pin_directory(backup_dir);
  std::optional<RestoreTree> selected;
  if (!backup_matches ||
      (install && !(selected = capture_tree(backup_dir, backup_matches,
                                            Capture::InstallBackup)))) {
    result.error = "the backup is not an accessible directory";
    return result;
  }
  const auto backup_intact = [&](const fs::path &path) {
    return root_intact() && backup_matches(path) &&
           (!install || capture_tree(path, backup_matches, Capture::InstallBackup) == selected);
  };
  if (!valid_marker(disable_file)) {
    result.error = "invalid disable sentinel";
    return result;
  }
  // Only Create Backup writes a synthetic sentinel. Keep Backup copies
  // user data verbatim, even if a real marker happens to contain our text.
  bool enable = !install && synthetic_marker(backup_dir / disable_file, ec);
  if (ec == std::errc::permission_denied) {
    // A readable directory can also lack search permission. Inspect it
    // without holding elevated access across the confirmation dialog.
    MarkerAccess access(backup_dir, backup_matches);
    if (!access.grant(fs::perms::owner_exec, ec)) {
      result.error = "Cannot inspect the backup disable marker";
      return result;
    }
    enable = synthetic_marker(backup_dir / disable_file, ec);
    if (!access.reset()) {
      result.error = "Cannot restore the backup directory permissions";
      return result;
    }
  }
  if (ec) {
    result.error = ec.message();
    return result;
  }
  const auto target = mods_dir / name;
  fs::path staging;
  fs::path original;
  DirectoryMatch matches;
  DirectoryMatch staging_matches;
  std::optional<RestoreTree> approved;
  auto rollback = [&] {
    if (original.empty())
      return;
    if (!staging_matches(staging) || rename_no_replace(original, target)) {
      result.error += ". Could not roll back from " + original.string() +
                      " to " + target.string();
    } else {
      fs::remove(staging, ec);
    }
  };
  if (!vacant(target, ec)) {
    matches = pin_directory(target);
    if (!matches || !(approved = capture_tree(target, matches))) {
      result.error = "Cannot verify the existing mod at " + target.string();
      return result;
    }
    if (!confirm_overwrite || !confirm_overwrite()) {
      result.error = "Restore cancelled";
      return result;
    }

    if (!root_intact()) {
      result.error = "Mod or backup directory changed before restore";
      return result;
    }

    // ModScanner skips .gmm_* directories. Claim a fresh one atomically,
    // leaving any previous recovery directories untouched.
    for (unsigned i = 0;; ++i) {
      staging = mods_dir / (".gmm_restore_" + std::to_string(i));
      if (fs::create_directory(staging, ec))
        break;
      if (ec && ec != std::errc::file_exists) {
        result.error = "failed to create restore directory: " + ec.message();
        return result;
      }
    }
    staging_matches = pin_directory(staging);
    if (!staging_matches || !backup_intact(backup_dir) ||
        capture_tree(target, matches) != approved || !staging_matches(staging)) {
      result.error = "Mod or backup changed before restore: " + target.string();
      if (staging_matches && staging_matches(staging))
        fs::remove(staging, ec);
      return result;
    }
    original = staging / name;
    ec = rename_no_replace(target, original);
    if (ec) {
      result.error = "failed to stage mod \"" + restored_name + "\": " + ec.message();
      // Never recursively clean up after an uncertain rename.
      if (!staging_matches(staging) || (!fs::remove(staging, ec) && ec))
        result.error += ". Check for the original at " + original.string();
      return result;
    }
  }

  const auto original_unchanged = [&] {
    return original.empty() || (staging_matches(staging) &&
                                capture_tree(original, matches) == approved);
  };
  if (!original_unchanged() || !root_intact() || !backup_matches(backup_dir)) {
    result.error = "Mod or backup changed during restore: " + target.string();
    rollback();
    return result;
  }
  ec = rename_no_replace(backup_dir, target);
  if (ec) {
    result.error = "Failed to restore " + target.string() + ": " + ec.message();
    rollback();
    return result;
  }

  // Check again after promotion, while the backup's enablement marker is
  // still intact and both moves can be reversed without replacing anything.
  if (!backup_intact(target) || !original_unchanged() || !backup_matches(target)) {
    result.error = "Mod or backup changed during restore: " + target.string();
  } else if (enable) {
    const auto marker = target / disable_file;
    constexpr auto needed = fs::perms::owner_write | fs::perms::owner_exec;
    MarkerAccess access(target, backup_matches);
    const bool removed = access.grant(needed, ec) && synthetic_marker(marker, ec) &&
                         backup_matches(target) && fs::remove(marker, ec);
    if (!removed)
      result.error = "Failed to enable " + target.string() +
                     (ec ? ": " + ec.message() : ": disable marker changed");
    if (!access.reset())
      result.error += " Cannot restore the backup directory permissions.";

    // Recheck the parked contents with the original permissions back in
    // force. If we must unwind, put back only the marker we removed.
    if (removed && (!result.error.empty() || !original_unchanged() ||
                    !backup_matches(target))) {
      if (result.error.empty())
        result.error = "Mod or backup changed during cleanup: " + target.string();
      if (!access.grant(needed, ec) ||
          write_exclusive_file(marker, kEnabledBackup,
                               fs::perms::owner_read | fs::perms::owner_write) !=
              ExclusiveWriteResult::Written)
        result.error += ". Could not restore the backup disable marker";
      if (!access.reset())
        result.error += ". Could not restore the backup directory permissions";
    }
  }
  if (!result.error.empty()) {
    if (!root_intact() || !backup_matches(target) || rename_no_replace(target, backup_dir))
      result.error += ". Cannot return " + target.string() + " to " + backup_dir.string();
    rollback();
    return result;
  }

  // The backup has been consumed. Cleanup failure cannot undo the restore.
  if (!original.empty()) {
    matches = {};
    fs::remove_all(original, ec);
    if (!ec)
      fs::remove(staging, ec);
    if (ec)
      result.error = "restored, but failed to clean up " + staging.string() +
                     ": " + ec.message();
  }
  result.ok   = true;
  result.path = target;
  return result;
}

}  // namespace engine::backup