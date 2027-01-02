#include "engine/deploy/deploy_ledger.h"
#include "engine/deploy/deploy_utils.h"
#include "engine/index/conflict_engine.h"
#include "engine/log/logger.h"
#include "engine/instance/instance_utils.h"
#include "engine/util/fs_utils.h"
#include "engine/vfs/path_resolver_registry.h"
#include "engine/deploy/interface.h"
#include "engine/deploy/overlay_fs_deploy.h"
#include "engine/deploy/strategy.h"
#include "engine/deploy/symlink.h"
#include "engine/mod/filetree/dir_file_tree.h"
#include "engine/mod/meta/mod_meta.h"
#include "engine/mod/meta/priority_store.h"
#include "engine/plugin_host/hook_registry.h"
#include "engine/profile/profile.h"
#include "platform/platform.h"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cstdint>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <map>
#include <exception>
#include <mutex>
#include <set>
#include <system_error>
#include <thread>
#include <unordered_set>

namespace engine {
namespace fs = std::filesystem;

// Pull Deploy:: names into engine:: for internal use (short names).
using Deploy::OverlayFsDeploy;
using Deploy::Symlink;

namespace {
  // Read Mach-O fields without depending on the host's byte order or SDK.
  std::uint32_t read_word(const unsigned char *p, bool little = false) {
    std::uint32_t value = 0;
    for (int i = 0; i < 4; ++i)
      value = (value << 8) | p[little ? 3 - i : i];
    return value;
  }

  bool is_mach_launcher(std::ifstream &in, unsigned char *header) {
    auto magic = read_word(header);
    // Universal binaries wrap thin slices. Check the first slice since
    // Java classes share the fat magic and libraries can also be universal.
    if (magic == 0xcafebabe || magic == 0xcafebabf) {
      const auto count = read_word(header + 4);
      if (!count || count > 64 || !in.read(reinterpret_cast<char *>(header), 8))
        return false;
      const bool fat64 = magic == 0xcafebabf;
      if (fat64 && read_word(header) != 0)
        return false;
      const auto offset = read_word(header + (fat64 ? 4 : 0));
      if (offset < 8 + count * (fat64 ? 32 : 20))
        return false;
      in.seekg(offset);
      if (!in.read(reinterpret_cast<char *>(header), 16))
        return false;
      magic = read_word(header);
    }
    const bool little = magic == 0xcefaedfe || magic == 0xcffaedfe;
    return (little || magic == 0xfeedface || magic == 0xfeedfacf) &&
           read_word(header + 12, little) == 2;  // MH_EXECUTE
  }
}  // namespace

bool is_executable_binary(const std::filesystem::path &path) {
  auto ext = path.extension().string();
  std::transform(ext.begin(), ext.end(), ext.begin(), [](unsigned char c) {
    return static_cast<char>(std::tolower(c));
  });

  if (ext == ".exe" || ext == ".elf" || ext == ".sh" ||
      ext == ".bat" || ext == ".cmd")
    return true;

  // Avoid opening every asset during incremental deployment. A Python
  // module, for example, only qualifies as a script with a shebang.
  if (!ext.empty() && ext != ".command" && ext != ".py" && ext != ".bash" &&
      ext != ".zsh" && ext != ".appimage" && ext != ".run")
    return false;

  std::error_code ec;
  if (!std::filesystem::is_regular_file(path, ec))
    return false;
  std::ifstream in(path, std::ios::binary);
  unsigned char header[16] = {};
  in.read(reinterpret_cast<char *>(header), sizeof(header));
  if (in.gcount() >= 2 && header[0] == '#' && header[1] == '!')
    return true;
  if (in.gcount() >= 4 && read_word(header) == 0x7f454c46)  // ELF
    return true;
  return in.gcount() == 16 && is_mach_launcher(in, header);
}

// Persistent deploy ledger: target path -> source path of what's currently
// deployed, written as a TSV. In overlay mode it lives inside the staging dir
// (wiped together with .gmm_staging at session end, so the next launch is a
// full parallel deploy by design); in direct-symlink mode it lives at the
// instance root where the session-end wipe can't reach it, so owner changes
// across sessions are detected. Round-trips byte-exactly on Linux.
std::map<std::filesystem::path, std::filesystem::path>
load_deploy_ledger(const std::filesystem::path &ledger_file) {
  return DeployLedger::load(ledger_file).sources();
}

namespace {

  // One enabled mod, with its walked file list (relative path -> absolute
  // source).
  struct ModSnapshot {
    std::string folder;
    bool root_override = false;
    int priority       = -1;
    std::vector<std::pair<std::filesystem::path, std::filesystem::path>> files;
  };

  // Farm `n` indexed tasks over a small thread pool. num_threads == 0 selects
  // hardware_concurrency (capped at 16); the index-order dispatch keeps the
  // work items independent, so the callback needs no internal synchronization.
  template <typename Fn>
  void run_parallel(size_t n, unsigned int num_threads, Fn &&fn) {
    if (n == 0)
      return;
    unsigned int t = num_threads;
    if (t == 0)
      t = std::max(1u, std::thread::hardware_concurrency());
    if (t == 0)
      t = 1;
    t = std::min(t, 16u);
    t = std::min<unsigned int>(t, static_cast<unsigned int>(n));
    if (t <= 1) {
      for (size_t i = 0; i < n; ++i)
        fn(i);
      return;
    }
    std::atomic<size_t> next{0};
    std::vector<std::thread> pool;
    pool.reserve(t);
    std::exception_ptr first_error;
    std::mutex error_mutex;
    try {
      for (unsigned int k = 0; k < t; ++k) {
        pool.emplace_back([&fn, &next, n, &first_error, &error_mutex]() {
          for (;;) {
            size_t i = next.fetch_add(1, std::memory_order_relaxed);
            if (i >= n)
              break;
            try {
              fn(i);
            } catch (...) {
              std::lock_guard<std::mutex> lock(error_mutex);
              if (!first_error)
                first_error = std::current_exception();
              return;
            }
          }
        });
      }
    } catch (...) {
      std::lock_guard<std::mutex> lock(error_mutex);
      if (!first_error)
        first_error = std::current_exception();
    }
    for (auto &th : pool)
      if (th.joinable())
        th.join();
    if (first_error)
      std::rethrow_exception(first_error);
  }

  // Persistent deploy ledger: target path -> source path of what's currently
  // deployed, written as a TSV. In overlay mode it lives inside the staging dir
  // (wiped together with .gmm_staging at session end, so the next launch is a
  // full parallel deploy by design); in direct-symlink mode it lives at the
  // instance root where the session-end wipe can't reach it, so owner changes
  // across sessions are detected. Round-trips byte-exactly on Linux.
  std::filesystem::path ledger_path(const std::filesystem::path &staging_dir) {
    return staging_dir / ".gmm_deploy_ledger";
  }

  // True when `p` is a strict descendant of `root` (same filesystem spelling).
  // Guards the backup store against backing up into itself when a root-override
  // mod ships a path that happens to collide with the Original_Files folder.
  bool is_within(const std::filesystem::path &p, const std::filesystem::path &root) {
    const auto rel = p.lexically_relative(root);
    return !rel.empty() && rel != "." && *rel.begin() != "..";
  }

  // Stable per-process stamp for the _drift folder, so one deploy's parked
  // files land together.
  std::string drift_stamp() {
    static const std::string stamp = [] {
      const auto t = std::time(nullptr);
      char buf[32] = {};
      const auto tm = local_time(t);
      std::strftime(buf, sizeof(buf), "%Y%m%d-%H%M%S", &tm);
      return std::string(buf);
    }();
    return stamp;
  }

  bool duplicate_original(const std::filesystem::path &a, const std::filesystem::path &b) {
    namespace fs = std::filesystem;
    std::error_code ec;
    if (!fs::is_regular_file(fs::symlink_status(a, ec)) || ec ||
        !fs::is_regular_file(fs::symlink_status(b, ec)) || ec)
      return false;
    const auto size = fs::file_size(a, ec);
    if (ec || fs::file_size(b, ec) != size || ec)
      return false;
    const auto mtime = fs::last_write_time(a, ec);
    if (ec || fs::last_write_time(b, ec) != mtime || ec)
      return false;

    std::ifstream left(a, std::ios::binary), right(b, std::ios::binary);
    if (!left || !right)
      return false;
    char x[16384], y[16384];
    for (auto remaining = size; remaining > 0;) {
      const auto n = std::min<std::uintmax_t>(remaining, sizeof(x));
      const auto count = static_cast<std::streamsize>(n);
      if (!left.read(x, count) || !right.read(y, count) || !std::equal(x, x + n, y))
        return false;
      remaining -= n;
    }
    return left.peek() == std::char_traits<char>::eof() && left.eof() && !left.bad() &&
           right.peek() == std::char_traits<char>::eof() && right.eof() && !right.bad() &&
           fs::last_write_time(a, ec) == mtime && !ec &&
           fs::last_write_time(b, ec) == mtime && !ec;
  }

  // Failures of the last deploy; see deploy_utils.h.
  std::mutex g_extra_mutex;
  std::vector<ExtraMapping> g_extra_mappings;
  std::mutex g_failures_mutex;
  std::vector<DeployFailure> g_failures;

  // Walk only directories, never the artifact itself. A missing suffix can
  // be recreated for restore. Reject redirected parents (including junctions)
  // even when they lead to another location inside the same tree.
  bool safe_cleanup_dir(path root, const path &relative_dir) {
    while (root.has_relative_path() && (!root.has_filename() || root.filename() == "."))
      root = root.parent_path();
    std::error_code ec;
    auto current = root.parent_path();
    auto expected = fs::canonical(current.empty() ? path(".") : current, ec);
    if (ec)
      return false;
    const auto dirs = root.filename() / relative_dir;
    for (const auto &part : dirs) {
      if (part.empty() || part == ".")
        continue;
      if (part == ".." || part.has_root_path())
        return false;
      current /= part;
      expected /= part;
      const auto st = fs::symlink_status(current, ec);
      if (st.type() == fs::file_type::not_found)
        return !ec || ec == std::errc::no_such_file_or_directory;
      if (ec || !fs::is_directory(st))
        return false;
      const auto resolved = fs::canonical(current, ec);
      if (ec || resolved != expected)
        return false;
    }
    return true;
  }

  bool safe_parent(const path &root, const path &file) {
    if (root.empty() || !file.has_filename() || file.filename() == "." ||
        std::find(file.begin(), file.end(), "..") != file.end() ||
        !is_within(file, root))
      return false;
    return safe_cleanup_dir(root, file.lexically_relative(root).parent_path());
  }

  bool reserved_target(const path &target, const path &file, const path &backup) {
    const auto normalized = target.lexically_normal();
    auto journal = file.lexically_normal();
    journal += ".pending";
    return normalized == file.lexically_normal() || normalized == journal ||
           (!backup.empty() && (normalized == backup.lexically_normal() ||
                                is_within(normalized, backup.lexically_normal())));
  }

  bool absent(const path &file) {
    std::error_code ec;
    return fs::symlink_status(file, ec).type() == fs::file_type::not_found &&
           (!ec || ec == std::errc::no_such_file_or_directory);
  }

  path pending_path(path ledger) {
    ledger += ".pending";
    return ledger;
  }

  // Never infer a new root from a common suffix. Only rebase a recorded
  // relative target if the old location vanished and the new artifact verifies.
  bool align_root(DeployLedger &ledger, const path &root, const path &backup) {
    DeployLedger::Map aligned;
    for (auto &[target, entry] : ledger.entries) {
      const auto &previous = entry.root.empty() ? root : entry.root;
      if (!safe_parent(previous, target))
        return false;
      auto current = target;
      if (previous != root) {
        current = root / target.lexically_relative(previous);
        if (!safe_parent(root, current) ||
            DeployLedger::state_of(target, entry) != TargetState::Missing ||
            DeployLedger::state_of(current, entry) != TargetState::Ours)
          return false;
      }
      if (!entry.backup_root.empty() && entry.backup_root != backup) {
        if (previous == root || backup.empty() ||
            entry.backup_root.lexically_relative(previous) != backup.lexically_relative(root))
          return false;
      }
      if (!entry.parked.empty()) {
        if (entry.parked.has_root_path() || backup.empty())
          return false;
        const auto rel = current.lexically_relative(root);
        const auto parked = backup / entry.parked;
        if (!safe_parent(backup, parked))
          return false;
        if (entry.parked != rel) {
          const auto drift = entry.parked.begin();
          if (*drift != "_drift" || std::distance(drift, entry.parked.end()) < 3 ||
              entry.parked.lexically_relative(*drift / *std::next(drift)) != rel)
            return false;
        }
      }
      entry.root = root;
      entry.backup_root = backup;
      if (!aligned.emplace(current, entry).second)
        return false;
    }
    ledger.entries.swap(aligned);
    return true;
  }

  void journal_restore(DeployLedger &pending, const path &target, const LedgerEntry &entry) {
    if (entry.backup_root.empty() || (!entry.owner.empty() && entry.parked.empty()))
      return;
    const auto rel = entry.parked.empty() ? target.lexically_relative(entry.root) : entry.parked;
    const auto backup = entry.backup_root / rel;
    if (!safe_parent(entry.backup_root, backup))
      return;
    auto original = DeployLedger::describe(backup, backup);
    if (original.kind != LedgerEntry::Kind::Copy)
      return;
    original.root = entry.root;
    original.backup_root = entry.backup_root;
    original.parked = rel;
    pending.entries.emplace(target, std::move(original));
  }

  bool recover(DeployLedger &ledger, const path &file, const path &root,
               const path &backup) {
    const auto journal = pending_path(file);
    auto pending = DeployLedger::load(journal);
    if (!ledger.valid() || !pending.valid() || !align_root(ledger, root, backup))
      return false;
    // Journal records always have an explicit root. A restore describes
    // the parked file itself, never a mod source or an inferred legacy row.
    for (const auto &row : pending.entries) {
      const auto &entry = row.second;
      if (entry.root.empty() || (!entry.parked.empty() && entry.backup_root.empty()) ||
          (entry.staged.empty() && (!entry.owner.empty() ||
                                    entry.source != entry.backup_root / entry.parked)))
        return false;
    }
    if (!align_root(pending, root, backup))
      return false;
    for (const auto &[target, entry] : ledger.entries) {
      if (!entry.staged.empty() || reserved_target(target, file, backup))
        return false;
    }
    if (pending.entries.empty())
      return absent(journal);
    std::vector<std::pair<path, LedgerEntry>> unpublished;
    for (auto &[target, entry] : pending.entries) {
      if (reserved_target(target, file, backup) ||
          entry.kind == LedgerEntry::Kind::Unknown ||
          (entry.kind == LedgerEntry::Kind::Copy && entry.digest.empty()))
        return false;
      const auto state = DeployLedger::state_of(target, entry);
      std::error_code ec;
      const auto stage = root / entry.staged;
      if (entry.staged.empty()) {
        if (entry.parked.empty() || entry.kind != LedgerEntry::Kind::Copy)
          return false;
        // A restored original is no longer a deployed artifact. Never
        // adopt it as one, even if its bytes match the mod.
        const auto original = backup / entry.parked;
        if (absent(original)) {
          if (state != TargetState::Ours)
            return false;
          ledger.entries.erase(target);
        } else {
          const auto old = ledger.entries.find(target);
          if (old == ledger.entries.end() ||
              DeployLedger::state_of(original, entry) != TargetState::Ours ||
              DeployLedger::state_of(target, old->second) == TargetState::Changed)
            return false;
        }
        continue;
      }
      const auto dir = entry.staged.parent_path().string();
      const auto leaf = entry.staged.filename().string();
      const std::string prefix = ".gmm-pending-";
      if (!safe_parent(root, stage) || dir.rfind(prefix, 0) != 0 ||
          dir.size() == prefix.size() ||
          dir.find_first_not_of("0123456789", prefix.size()) != std::string::npos ||
          leaf.empty() || leaf.find_first_not_of("0123456789") != std::string::npos ||
          stage == target || ledger.entries.count(stage) || pending.entries.count(stage))
        return false;
      if (!absent(stage)) {
        if (DeployLedger::state_of(stage, entry) != TargetState::Ours)
          return false;
        unpublished.emplace_back(stage, entry);
        // A remaining stage proves this attempt did not publish. Keep the
        // old record unless we must remember a newly displaced original.
        if (const auto old = ledger.entries.find(target); old != ledger.entries.end()) {
          if (DeployLedger::state_of(target, old->second) == TargetState::Changed)
            return false;
          continue;
        }
        if (entry.parked.empty()) {
          if (state != TargetState::Missing)
            return false;
          continue;
        }
        if (state != TargetState::Missing) {
          if (!absent(backup / entry.parked))
            return false;  // Both live and parked originals need inspection.
          continue;
        }
      } else if (state != TargetState::Ours) {
        return false;
      }
      if (!entry.parked.empty() &&
          (!fs::is_regular_file(fs::symlink_status(backup / entry.parked, ec)) || ec))
        return false;
      entry.staged.clear();
      ledger.entries[target] = entry;
    }
    std::error_code ec;
    if (!ledger.save(file) || !fs::remove(journal, ec) || ec)
      return false;
    for (const auto &[stage, entry] : unpublished) {
      if (safe_parent(root, stage) && DeployLedger::state_of(stage, entry) == TargetState::Ours &&
          fs::remove(stage, ec))
        fs::remove(stage.parent_path(), ec);  // only if empty
    }
    return true;
  }

  // Choose the actual backup before journaling. A collision after this
  // point must fail publication instead of silently choosing a different path.
  path plan_backup(const path &root, const path &relative) {
    path candidate = relative;
    for (size_t attempt = 0;; ++attempt) {
      std::error_code ec;
      if (!safe_parent(root, root / candidate))
        return {};
      if (fs::symlink_status(root / candidate, ec).type() == fs::file_type::not_found &&
          (!ec || ec == std::errc::no_such_file_or_directory))
        return candidate;
      if (ec)
        return {};
      const auto suffix = attempt == 0 ? std::string{} : "-" + std::to_string(attempt);
      candidate = path("_drift") / (drift_stamp() + suffix) / relative;
    }
  }

  bool backup_original(const path &target, const path &root, const path &backup_root,
                       const path &backup, path &parked, std::string &why) {
    std::error_code ec;
    fs::create_directories(backup.parent_path(), ec);
    if (!ec) {
      if (!safe_parent(root, target) || !safe_parent(backup_root, backup) ||
          !fs::is_regular_file(fs::symlink_status(target, ec)) || ec) {
        why = "original changed before backup";
        return false;
      }
      // EXDEV is a hard refusal. Never degrade to copy/unlink across
      // volumes or allow the strategy to overwrite an unparked original.
      ec = rename_no_replace(target, backup);
    }
    if (ec) {
      why = "could not back up original to " + backup.string() + ": " + ec.message();
      return false;
    }
    parked = backup;
    return fs::is_regular_file(fs::symlink_status(parked, ec)) && !ec;
  }

  // Remove a deployed artifact (symlink or copied executable) and, when an
  // original was parked for it, restore it from backup_root to the same relative
  // location. Used by the incremental remove pass (a disabled mod's files) and by
  // remove_deployed_files. Returns false if any step failed.
  bool remove_and_restore(const std::filesystem::path &target,
                          const std::filesystem::path &deploy_root,
                          const std::filesystem::path &backup_root,
                          const LedgerEntry &recorded, const DeployLedger &journal) {
    if (deploy_root.empty() || !target.has_filename() || target.filename() == "." ||
        std::find(target.begin(), target.end(), "..") != target.end())
      return false;
    const auto rel =
        target.lexically_normal().lexically_relative(deploy_root.lexically_normal());
    if (rel.empty() || rel == "." || *rel.begin() == ".." ||
        !safe_cleanup_dir(deploy_root, rel.parent_path()))
      return false;

    std::error_code ec;
    path backup;
    const auto restore = journal.entries.find(target);
    if (!backup_root.empty() && (recorded.owner.empty() || !recorded.parked.empty())) {
      const auto candidate = backup_root / (recorded.parked.empty() ? rel : recorded.parked);
      if (!safe_parent(backup_root, candidate))
        return false;
      const auto st = fs::symlink_status(candidate, ec);
      if (ec && ec != std::errc::no_such_file_or_directory)
        return false;
      if (st.type() != fs::file_type::not_found) {
        if (fs::is_directory(st)) {
          Logger::instance().error(
              "deploy: cannot verify ownership of legacy backup directory " +
              candidate.string() + ". Left " + target.string() +
              " untouched. Inspect both paths, move the backup to a safe location "
              "and retry cleanup before restoring it manually.");
          return false;
        }
        if (!fs::is_regular_file(st) || restore == journal.entries.end() ||
            DeployLedger::state_of(candidate, restore->second) != TargetState::Ours)
          return false;
        backup = candidate;
      } else if (!recorded.parked.empty() || restore != journal.entries.end()) {
        return false;
      }
    }
    // Only remove what the ledger says we deployed and that is still exactly
    // that. A target a user, a game update or another tool replaced since is
    // left alone, and a directory is never removed.
    const auto state = DeployLedger::state_of(target, recorded);
    if (state == TargetState::Changed) {
      Logger::instance().warn("deploy: refusing cleanup of changed target " +
                              target.string());
      return false;
    }
    if (state == TargetState::Ours) {
      if (!safe_parent(deploy_root, target))
        return false;
      std::filesystem::remove(target, ec);
      if (ec) {
        Logger::instance().error("deploy: failed to remove " + target.string() + ": " +
                                 ec.message());
        return false;
      }
    }
    if (backup.empty())
      return true;

    std::error_code rec;
    std::filesystem::create_directories(target.parent_path(), rec);
    if (rec) {
      Logger::instance().error("deploy: failed to prepare restore dir for " +
                               target.string() + ": " + rec.message());
      return false;
    }
    if (!safe_cleanup_dir(deploy_root, rel.parent_path()) ||
        !safe_parent(backup_root, backup) ||
        DeployLedger::state_of(backup, restore->second) != TargetState::Ours)
      return false;
    rec = rename_no_replace(backup, target);
    if (rec) {
      Logger::instance().error("deploy: failed to restore original " + backup.string() +
                               " -> " + target.string() + ": " + rec.message());
      return false;
    }
    return true;
  }

  // Remove empty directories under root, deepest first. Only ever called on the
  // backup store (our own folder) after restoring originals out of it; never on
  // game_dir.
  void prune_empty_dirs(const std::filesystem::path &root) {
    std::error_code ec;
    if (!safe_cleanup_dir(root, {}))
      return;
    std::vector<std::filesystem::path> dirs;
    std::filesystem::recursive_directory_iterator it(
        root, std::filesystem::directory_options::skip_permission_denied, ec);
    const std::filesystem::recursive_directory_iterator end;
    for (; it != end; it.increment(ec)) {
      if (ec)
        break;
      std::error_code sec;
      if (!fs::is_directory(it->symlink_status(sec)) ||
          !safe_cleanup_dir(root, it->path().lexically_relative(root))) {
        it.disable_recursion_pending();
        continue;
      }
      dirs.push_back(it->path());
    }
    std::sort(dirs.begin(), dirs.end(),
              [](const std::filesystem::path &a, const std::filesystem::path &b) {
                return a.native().size() > b.native().size();
              });
    for (const auto &d : dirs) {
      std::error_code rec;
      if (std::filesystem::is_empty(d, rec))
        std::filesystem::remove(d, rec);
    }
  }

}  // namespace

std::size_t add_case_insensitive_aliases(const std::filesystem::path &staging_dir) {
  std::error_code ec;
  if (!std::filesystem::exists(staging_dir, ec) || ec)
    return 0;

  std::size_t created = 0;

  std::filesystem::recursive_directory_iterator it(
      staging_dir, std::filesystem::directory_options::skip_permission_denied, ec);
  const std::filesystem::recursive_directory_iterator end;
  for (; it != end; it.increment(ec)) {
    if (ec)
      break;

    // Only real directories get aliases. Files and symlinks (every staged
    // file is a symlink to its mod copy) are skipped; symlinked
    // directories - none exist in a normal deploy - are never descended.
    std::error_code sec;
    const auto st = std::filesystem::symlink_status(it->path(), sec);
    if (sec || !std::filesystem::is_directory(st))
      continue;

    const std::string name = it->path().filename().string();
    const auto parent      = it->path().parent_path();
    std::string lower      = name;
    std::transform(lower.begin(), lower.end(), lower.begin(), [](unsigned char c) {
      return static_cast<char>(std::tolower(c));
    });
    if (lower == name)
      continue;

    // Only the lowercase lookup is needed. Never replace an existing entry
    // (including staged file links), or point a directory back at itself.
    std::filesystem::create_directory_symlink(name, parent / lower, sec);
    if (!sec)
      ++created;
    else if (sec != std::errc::file_exists)
      Logger::instance().warn("case-insensitive alias: failed to create " +
                              (parent / lower).string() + ": " + sec.message());
  }

  if (created > 0)
    Logger::instance().debug("case-insensitive aliases created: " +
                             std::to_string(created));
  return created;
}

// Shared executor for both deploy modes. deploy_root is the base directory
// targets are rooted at (the overlay staging dir, or game_dir for the
// direct-symlink mode). strategy performs the per-file link/copy work and
// decides how a target is created; ledger_file is where the target -> source
// TSV persists across runs. When add_ci_aliases is true (overlay mode for
// case-insensitive games), lowercase directory alias symlinks are added after
// the link phase so a Windows game's lowercase spellings resolve on the
// case-sensitive overlay mount.
bool deploy_impl(const path &mods_dir, const path &deploy_root,
                 const std::string &deploy_prefix, bool deploy_include_mod_id,
                 const std::string &disable_mechanism, bool case_sensitive,
                 Deploy::Interface &strategy, const path &ledger_file,
                 bool add_ci_aliases, const path &backup_root, unsigned int num_threads,
                 const DeployProgressFn &progress, bool conflict_reversed,
                 const std::string &game_id,
                 const std::string &excluding = {}) {
  auto fail = [&](const path &target, const std::string &why) {
    Logger::instance().error("deploy: " + target.string() + ": " + why);
    std::lock_guard<std::mutex> lock(g_failures_mutex);
    g_failures = {{target, {}, why}};
    return false;
  };
  auto old_full = DeployLedger::load(ledger_file);
  if (!recover(old_full, ledger_file, deploy_root, backup_root))
    return fail(ledger_file, "Cannot verify the previous deployment or its location.");
  auto affected = [&](const LedgerEntry &entry) {
    return excluding.empty() || entry.owner == excluding ||
           is_within(entry.source, mods_dir / excluding);
  };
  if (!excluding.empty() && std::none_of(old_full.entries.begin(), old_full.entries.end(),
      [&](const auto &row) { return affected(row.second); }))
    return true;
  std::error_code ec;
  if (!std::filesystem::is_directory(mods_dir, ec)) {
    Logger::instance().warn("deploy_all_enabled_mods: mods_dir not found: " +
                            mods_dir.string());
    return false;
  }

  // --- Phase 0: snapshot enabled mods (one listing + one sentinel stat +
  //     one meta.ini read per mod; cheap, single-threaded). ---------------
  std::vector<ModSnapshot> mods;
  const auto active = profile::ActiveModOrder::for_directory(mods_dir);
  const auto stored_priorities = PriorityStore::load(mods_dir);
  for (const auto &entry : std::filesystem::directory_iterator(mods_dir, ec)) {
    if (ec)
      return fail(mods_dir, ec.message());
    std::error_code entry_ec;
    if (!entry.is_directory(entry_ec) || entry_ec)
      continue;

    auto folder = entry.path().filename().string();
    if (folder == excluding)
      continue;

    // Skip the special overwrite dir, merged dir, and MO2-style separators.
    // Separators are UI-only folders and must never be deployed into a game.
    if (is_install_scratch(folder) || folder == "Overwrite" || folder == "MERGED" ||
        folder == ".merged" || toLower(folder).ends_with("_separator"))
      continue;

    // The marker is a compatibility fallback for callers without a profile.
    try {
      if (active ? !active->enabled.count(folder)
                 : !disable_mechanism.empty() &&
                       std::filesystem::exists(entry.path() / disable_mechanism))
        continue;
    } catch (const std::filesystem::filesystem_error &ex) {
      Logger::instance().warn(
          "deploy_all_enabled_mods: cannot check enable state for " + folder + ": " +
          ex.what());
      continue;
    }

    // Root-override mods (meta.ini [General] rootOverride) deploy into the
    // staging root - the game root - instead of the data dir. A leading
    // Data/ folder inside such a mod lands in Data/ naturally.
    bool root_override = false;
    int priority = active ? active->enabled.at(folder) : stored_priorities.get(folder, -1);
    {
      std::error_code meta_ec;
      auto meta_ini = entry.path() / "meta.ini";
      if (std::filesystem::is_regular_file(meta_ini, meta_ec)) {
        try {
          engine::ModMeta meta = engine::ModMeta::load_file(meta_ini);
          root_override        = meta.get("General", "rootOverride") == "1";
          if (!active && priority < 0)
            priority = meta.priority();
          // Hybrid games (Isaac-style, deploy_include_mod_id): mods deploy
          // into mods/<ModName>/, so a rootOverride flag would scatter a
          // managed (manually installed, workshop_id==0) mod's files into
          // the mods root instead of its own folder. Honor rootOverride only
          // for Steam Workshop mods (workshop_id != 0); managed mods always
          // deploy to their own folder. workshop_id is read from meta.ini
          // ([SteamWorkshop]workshop_id or source_type=steam) and, as a
          // fallback, from a trailing _<digits> in the folder name (Isaac's
          // workshop_id_pattern).
          if (deploy_include_mod_id && root_override) {
            bool is_workshop =
                !meta.get("SteamWorkshop", "workshop_id").empty() ||
                meta.get("GameModManager", "source_type") == "steam" ||
                meta.get("GameModManager", "source_type") == "steam_workshop";
            if (!is_workshop)
              root_override = false;
          }
        } catch (const std::exception &ex) {
          Logger::instance().warn("deploy_all_enabled_mods: cannot read meta for " +
                                  folder + ": " + ex.what());
        }
      }
    }
    mods.push_back({folder, root_override, priority, {}});
  }

  if (ec)
    return fail(mods_dir, ec.message());

  // One notification per full deployment, after resolving profile membership.
  // Reconciling an individual removal does not start a new deployment.
  if (excluding.empty())
    ::HookRegistry::instance().dispatch_event("before_deploy", game_id, mods.size());

  // Visit winners first so both target matching modes keep the first source.
  const bool reversed = active ? active->reversed : conflict_reversed;
  std::sort(mods.begin(), mods.end(), [reversed](const ModSnapshot &a,
                                                 const ModSnapshot &b) {
    return conflict_priority_wins(a.priority, a.folder, b.priority, b.folder,
                                  reversed);
  });

  // --- Phase A: walk every enabled mod's tree in parallel, collecting
  //     (rel, source) file pairs. Purely discovery - no deploy work.
  run_parallel(mods.size(), num_threads, [&](size_t i) {
    ModSnapshot &m     = mods[i];
    const auto mod_dir = mods_dir / m.folder;

    // Walk through the unified tree (PLAN §19.4 P1.1) instead of a
    // per-context recursive_directory_iterator. DirectoryFileTree
    // population is permission-hardened (do_populate increments with ec, a
    // permission-denied subdirectory is skipped, not a SIGABRT), and a
    // symlinked subdirectory is skipped to match the legacy iterator,
    // which never descends into one.
    std::error_code dir_ec;
    if (!std::filesystem::is_directory(mod_dir, dir_ec)) {
      Logger::instance().warn("deploy_all_enabled_mods: error iterating " + m.folder +
                              ": not a directory");
      return;
    }
    auto tree = DirectoryFileTree::make_tree(mod_dir, NameCompare::CaseInsensitive,
                                             /*ignore_meta_ini=*/true);
    tree->walk([&](const std::string &prefix, const FileTree::const_reference &entry) {
      if (!entry->is_file()) {
        auto dir = std::dynamic_pointer_cast<const DirectoryFileTree>(entry);
        if (dir != nullptr && dir->is_symlink())
          return FileTree::WalkReturn::Skip;
        // "Skip directories" (Settings > Workarounds): the subtree is never
        // descended into, so nothing under it can reach the game. A name the
        // user typed is matched case-insensitively on one segment.
        if (dir != nullptr && is_skipped_directory(dir->name()))
          return FileTree::WalkReturn::Skip;
        return FileTree::WalkReturn::Continue;
      }

      // Hidden files (.gmmhidden here, .mohidden from MO2-imported
      // instances) and the disable sentinel must not reach the game.
      const std::string rel = prefix + entry->name();
      if (is_hidden_file(std::filesystem::path(entry->name())) ||
          rel == disable_mechanism) {
        return FileTree::WalkReturn::Continue;
      }
      m.files.emplace_back(std::filesystem::path(rel), mod_dir / rel);
      return FileTree::WalkReturn::Continue;
    });
    // Sort within the mod so CI-equal dir spellings merge into a
    // deterministic casing (first-seen wins).
    std::sort(m.files.begin(), m.files.end(), [](const auto &a, const auto &b) {
      return a.first < b.first;
    });
  });

  // --- Phase B: resolve the deterministic winner per final target.
  std::filesystem::create_directories(deploy_root, ec);
  if (ec) {
    Logger::instance().error("deploy_all_enabled_mods: failed to create deploy root: " +
                             ec.message());
    return false;
  }
  auto target_base = deploy_root / deploy_prefix;
  if (!safe_parent(deploy_root, target_base / ".gmmprobe"))
    return fail(target_base, "Cannot verify the deployment prefix.");
  // Probe before even preparing the case-insensitive directory tree.
  const auto probe = [&] {
    return probe_file_symlink(deploy_root) ||
           fail(deploy_root, "Cannot create file symlinks here. Enable Windows Developer "
                             "Mode or run elevated, and check folder permissions.");
  };
  if (excluding.empty() && std::any_of(mods.begin(), mods.end(), [](const auto &mod) {
        return std::any_of(mod.files.begin(), mod.files.end(), [](const auto &file) {
          return !is_executable_binary(file.second);
        });
      }) && !probe())
    return false;
  if (excluding.empty())
    std::filesystem::create_directories(target_base, ec);

  auto deploy_root_for = [&](const ModSnapshot &m) -> std::filesystem::path {
    return m.root_override
               ? deploy_root
               : (deploy_include_mod_id ? target_base / m.folder : target_base);
  };

  std::map<std::filesystem::path, std::filesystem::path> winners;  // target -> source
  // CI-equal directory spellings seen across mods, keyed by folded relative
  // path. Used in Phase F to alias every requested casing to the canonical
  // merged directory, not just the lowercase spelling.
  std::map<std::string, std::set<std::filesystem::path>> ci_spellings;

  // One PathResolver per deploy root: its index is a cache derived from the
  // on-disk tree (the ledger stays the source of truth). CI games route
  // directory resolution through it so dual-case mod dirs (Meshes/ + meshes/)
  // collapse into one on-disk casing, exactly as resolve_deploy_target_ci did.
  auto &resolver = vfs::PathResolverRegistry::instance().resolver(
      deploy_root, case_sensitive ? vfs::NameCompare::CaseSensitive
                                  : vfs::NameCompare::CaseInsensitive);
  if (case_sensitive) {
    for (const auto &m : mods) {
      auto base = deploy_root_for(m);
      for (const auto &[rel, source] : m.files) {
        winners.emplace(base / rel, source);
      }
    }
  } else {
    // Case-insensitive games: the resolver matches existing directory
    // components, so CI-equal spellings (Meshes/ vs meshes/) merge into the
    // FIRST-created casing. Pre-create every unique parent directory
    // single-threaded in deterministic order BEFORE resolving targets, so
    // the later resolution sees the merged tree and the parallel deploy
    // never races two workers on the same on-disk directory.
    std::vector<std::filesystem::path> parents;
    {
      std::unordered_set<std::string> seen;
      for (const auto &m : mods) {
        auto base = deploy_root_for(m);
        for (const auto &[rel, src] : m.files) {
          auto p = (base / rel).parent_path().lexically_normal();
          if (seen.insert(p.string()).second) {
            parents.push_back(p);
            const auto folded =
                resolver.normalize(p.lexically_relative(deploy_root).generic_string());
            ci_spellings[folded].insert(p);
          }
        }
      }
    }
    for (const auto &p : parents) {
      // resolve_dir leaves the last component unmatched; probe a sentinel
      // leaf so every real directory component is CI-matched, then drop
      // it. The resolved directory is the merged on-disk casing.
      auto rel_p    = p.lexically_relative(deploy_root);
      auto resolved = resolver.resolve_dir((rel_p / ".gmmprobe").string());
      if (!excluding.empty())
        continue;  // removal only updates existing target paths
      if (!safe_parent(deploy_root, resolved / ".gmmprobe"))
        return fail(resolved, "Cannot verify the deployment directory.");
      std::filesystem::create_directories(resolved, ec);
    }
    // CI-equal filenames (0_Master.hxk vs 0_master.hxk) must collapse to
    // exactly ONE staged file, not land side-by-side. Fold the whole
    // target to a case-insensitive map key (PathResolver::normalize, the
    // FULL variant: every component lowercased) so a collision keeps only
    // the mod with the highest persisted list priority.
    std::unordered_set<std::string> canonical;
    for (const auto &m : mods) {
      auto base     = deploy_root_for(m);
      auto base_rel = base.lexically_relative(deploy_root);
      for (const auto &[rel, source] : m.files) {
        auto rel_against_root = base_rel / rel;
        const auto target     = resolver.resolve_dir(rel_against_root.string()) /
                                std::filesystem::path(rel).filename();
        if (canonical.insert(resolver.normalize(target.string())).second)
          winners.emplace(target, source);
      }
    }
  }

  // Extra mappings replace whatever a mod put at the same path.
  std::vector<ExtraMapping> extra;
  {
    std::lock_guard<std::mutex> lock(g_extra_mutex);
    extra = g_extra_mappings;
  }
  if (!extra.empty()) {
    std::map<std::string, path> taken;  // normalized -> winning target
    const auto key = [&](const path &target) {
      return case_sensitive ? target.string() : resolver.normalize(target.string());
    };
    for (const auto &[target, source] : winners)
      taken.emplace(key(target), target);
    const auto add = [&](const path &rel, const path &source) {
      if (rel.empty() || rel.is_absolute() || *rel.begin() == "..")
        return;  // never outside the deploy root
      const path target =
          case_sensitive
              ? deploy_root / rel
              : resolver.resolve_dir(rel.parent_path().string()) / rel.filename();
      const auto [it, inserted] = taken.emplace(key(target), target);
      if (!inserted) {
        winners.erase(it->second);
        it->second = target;
      }
      winners[target] = source;
    };
    for (const auto &mapping : extra) {
      std::error_code ec;
      const auto rel = mapping.target.lexically_normal();
      if (!mapping.directory) {
        if (std::filesystem::is_regular_file(mapping.source, ec))
          add(rel, mapping.source);
        continue;
      }
      for (std::filesystem::recursive_directory_iterator it(mapping.source, ec), end;
           !ec && it != end; it.increment(ec))
        if (it->is_regular_file(ec))
          add((rel / it->path().lexically_relative(mapping.source)).lexically_normal(),
              it->path());
    }
  }

  // Removal is a restricted redeploy. Keep unrelated entries verbatim,
  // even when the current on-disk enabled set differs from the last launch.
  if (!excluding.empty()) {
    std::map<path, path> replacements;
    const auto key = [&](const path &target) {
      return case_sensitive ? target.string() : resolver.normalize(target.string());
    };
    std::map<std::string, path> by_name;
    for (const auto &[target, source] : winners)
      by_name.emplace(key(target), source);
    for (const auto &[target, entry] : old_full.entries) {
      if (!affected(entry))
        continue;
      auto it = by_name.find(key(target));
      if (it != by_name.end())
        replacements.emplace(target, it->second);
    }
    winners.swap(replacements);
  }

  // --- Phase C: diff winners against the persisted ledger (O(Δ) redeploy).
  // Entries whose winner and staged file still match the ledger are
  // skipped; entries that are new, re-pointed or missing are re-deployed;
  // entries that stopped being winners (disabled/removed mod) are unlinked
  // so a disabled mod's files can't linger in the overlay.
  struct WorkItem {
    std::filesystem::path target;
    std::filesystem::path source;
    bool remove;
    bool succeeded = false;
    LedgerEntry created{};
    std::string error{};
    bool retain_journal = false;
    path duplicate{};
  };
  std::vector<WorkItem> work;
  const auto old_ledger = old_full.sources();
  for (const auto &[target, source] : winners) {
    bool unchanged = false;
    if (auto it = old_ledger.find(target);
        it != old_ledger.end() && it->second == source) {
      unchanged = DeployLedger::state_of(target, old_full.entries.at(target)) ==
                  TargetState::Ours;
      if (unchanged && is_executable_binary(source)) {
        // A verified legacy link still needs conversion to a real launcher.
        const auto &entry = old_full.entries.at(target);
        std::error_code src_ec;
        unchanged = entry.kind == LedgerEntry::Kind::Copy &&
                    std::filesystem::file_size(source, src_ec) == entry.size && !src_ec &&
                    std::filesystem::last_write_time(source, src_ec)
                            .time_since_epoch().count() == entry.mtime && !src_ec;
      }
    }
    if (unchanged && old_full.entries.at(target).kind == LedgerEntry::Kind::Unknown)
      old_full.entries.at(target).kind = LedgerEntry::Kind::Link;
    if (!unchanged)
      work.push_back({target, source, false});
  }
  for (const auto &[target, src] : old_ledger) {
    (void)src;
    if (affected(old_full.entries.at(target)) && winners.find(target) == winners.end())
      work.push_back({target, {}, true});
  }

  // Stage before publishing. The same-volume rename preserves the exact
  // fingerprint in the write-ahead journal, including copy timestamps.
  if (!excluding.empty() && std::any_of(work.begin(), work.end(), [](const WorkItem &w) {
        return !w.remove && !is_executable_binary(w.source);
      }) && !probe())
    return false;

  DeployLedger pending;
  path batch;
  if (std::any_of(work.begin(), work.end(), [](const WorkItem &w) { return !w.remove; })) {
    static std::atomic<unsigned long> sequence{0};
    do {
      batch = deploy_root / (".gmm-pending-" + std::to_string(sequence++));
      if (fs::create_directory(batch, ec))
        break;
      if (ec && ec != std::errc::file_exists)
        return fail(batch, ec.message());
    } while (true);
    run_parallel(work.size(), num_threads, [&](size_t i) {
      auto &w = work[i];
      if (w.remove)
        return;
      if (!safe_parent(deploy_root, w.target) ||
          reserved_target(w.target, ledger_file, backup_root) ||
          w.target.lexically_normal() == batch.lexically_normal() ||
          is_within(w.target.lexically_normal(), batch.lexically_normal())) {
        w.error = "unsafe deployment target";
        return;
      }
      const auto staged = batch / std::to_string(i);
      if (!safe_parent(deploy_root, staged) || !strategy.deploy(w.source, staged)) {
        w.error = "could not stage the mod file";
        return;
      }
      auto &entry = w.created;
      entry = DeployLedger::describe(staged, w.source);
      if (entry.kind == LedgerEntry::Kind::Unknown ||
          DeployLedger::state_of(staged, entry) != TargetState::Ours) {
        w.error = "could not verify the staged mod file";
        return;
      }
      entry.root = deploy_root;
      entry.backup_root = backup_root;
      entry.staged = staged.lexically_relative(deploy_root);
      const auto rel = w.source.lexically_relative(mods_dir);
      if (!rel.empty())
        entry.owner = rel.begin()->string();
      if (auto old = old_full.entries.find(w.target); old != old_full.entries.end()) {
        entry.parked = old->second.parked;
        if (!backup_root.empty() && (old->second.owner.empty() || !entry.parked.empty())) {
          const auto previous = entry.parked.empty() ? w.target.lexically_relative(deploy_root)
                                                     : entry.parked;
          const auto original = backup_root / previous;
          std::error_code backup_ec;
          if (!safe_parent(backup_root, original)) {
            w.error = "cannot verify the backup directory";
          } else if (fs::is_regular_file(fs::symlink_status(original, backup_ec)) && !backup_ec) {
            entry.parked = previous;
          } else if (!entry.parked.empty() || !absent(original)) {
            w.error = "cannot verify the original at " + original.string() +
                      ". Inspect the backup and recover it manually.";
          }
        }
      } else if (!absent(w.target)) {
        std::error_code stat_ec;
        if (backup_root.empty() || !fs::is_regular_file(fs::symlink_status(w.target, stat_ec)) ||
            stat_ec) {
          w.error = "cannot verify the existing target";
        } else {
          entry.parked = plan_backup(backup_root, w.target.lexically_relative(deploy_root));
          if (entry.parked.empty())
            w.error = "could not choose an original backup location";
        }
      }
    });
    for (const auto &w : work)
      if (!w.remove && w.error.empty())
        pending.entries.emplace(w.target, w.created);
  }
  for (const auto &w : work)
    if (w.remove)
      journal_restore(pending, w.target, old_full.entries.at(w.target));
  if (!pending.entries.empty() && !pending.save(pending_path(ledger_file)))
    return fail(ledger_file, "Cannot record pending deployment changes.");

  // --- Phase D: parallel link/unlink over the work list.
  int work_failed = 0;
  std::mutex failures_mutex;
  std::vector<DeployFailure> failures;
  if (!work.empty()) {
    std::atomic<int> done{0};
    std::atomic<int> failed{0};
    const int total = static_cast<int>(work.size());
    run_parallel(work.size(), num_threads, [&](size_t i) {
      WorkItem &w = work[i];
      bool ok;
      if (w.remove) {
        // Unlink the deployed artifact and, in direct mode with a
        // backup store, restore the original it displaced (a disabled
        // mod's file returns the game to its pre-deploy state instead
        // of leaving a hole).
        const auto old_it = old_full.entries.find(w.target);
        ok = old_it != old_full.entries.end() &&
             remove_and_restore(w.target, deploy_root, backup_root, old_it->second, pending);
      } else {
        auto &why = w.error;
        const auto staged = deploy_root / w.created.staged;
        const auto old = old_full.entries.find(w.target);
        std::error_code err;
        const auto status = fs::symlink_status(w.target, err);
        const bool occupied = status.type() != fs::file_type::not_found;
        ok = why.empty() && safe_parent(deploy_root, w.target) &&
             fs::status_known(status) && status.type() != fs::file_type::unknown &&
             (!err || (!occupied && err == std::errc::no_such_file_or_directory)) &&
             (old != old_full.entries.end() || occupied == !w.created.parked.empty()) &&
             (!occupied || (!err && (old != old_full.entries.end()
                 ? DeployLedger::state_of(w.target, old->second) == TargetState::Ours
                 : !backup_root.empty() && fs::is_regular_file(status))));
        if (!ok && why.empty())
          why = "cannot verify the existing target";
        path parked;
        if (ok) {
          fs::create_directories(w.target.parent_path(), err);
          ok = !err && safe_parent(deploy_root, w.target) &&
               safe_parent(deploy_root, staged) &&
               DeployLedger::state_of(staged, w.created) == TargetState::Ours;
        }
        if (ok && occupied && old != old_full.entries.end()) {
          const auto previous = batch / ("old-" + std::to_string(i));
          err = rename_no_replace(w.target, previous);
          ok = !err;
          if (ok) {
            parked = previous;
            ok = DeployLedger::state_of(previous, old->second) == TargetState::Ours;
          }
        } else if (ok && occupied) {
          ok = !w.created.parked.empty() &&
               safe_parent(backup_root, backup_root / w.created.parked) &&
               backup_original(w.target, deploy_root, backup_root,
                               backup_root / w.created.parked, parked, why);
        }
        if (ok)
          ok = safe_parent(deploy_root, w.target) && safe_parent(deploy_root, staged) &&
               DeployLedger::state_of(staged, w.created) == TargetState::Ours;
        if (ok) {
          err = rename_no_replace(staged, w.target);
          ok = !err;
        }
        if (!ok) {
          if (why.empty())
            why = err ? err.message() : "artifact changed during placement";
          if (!parked.empty() &&
              (!safe_parent(deploy_root, w.target) ||
               !safe_parent(old == old_full.entries.end() ? backup_root : deploy_root, parked) ||
               rename_no_replace(parked, w.target))) {
            w.retain_journal = true;
            why += ". Inspect the retained file at " + parked.string();
          }
        } else {
          w.created.staged.clear();
          if (!parked.empty() && old != old_full.entries.end()) {
            if (!safe_parent(deploy_root, parked) ||
                DeployLedger::state_of(parked, old->second) != TargetState::Ours ||
                !fs::remove(parked, err))
              Logger::instance().warn("deploy: retained previous entry at " + parked.string());
          } else if (!parked.empty()) {
            const auto rel = w.target.lexically_relative(deploy_root);
            const auto original = backup_root / rel;
            if (parked != original && safe_parent(backup_root, original) &&
                safe_parent(backup_root, parked) && duplicate_original(parked, original)) {
              // Keep the exact rollback copy until the canonical path is committed.
              w.created.parked = rel;
              w.duplicate = parked;
            } else if (parked != original) {
              Logger::instance().warn("deploy: retained original at " + parked.string());
            }
          }
        }
        if (!ok) {
          std::lock_guard<std::mutex> lock(failures_mutex);
          failures.push_back({w.target, w.source, why});
        }
      }
      w.succeeded = ok;
      if (!ok && w.remove) {
        std::lock_guard<std::mutex> lock2(failures_mutex);
        failures.push_back({w.target, w.source, "could not remove the deployed file"});
      }
      if (!ok)
        failed.fetch_add(1, std::memory_order_relaxed);
      int d = done.fetch_add(1, std::memory_order_relaxed) + 1;
      if (progress)
        progress(d, total);
    });
    work_failed = failed.load(std::memory_order_relaxed);
  } else if (progress) {
    progress(0, 0);
  }

  // Commit only verified publications. An exception above leaves the
  // journal intact for both cleanup and the next deployment.
  for (const auto &w : work)
    if (w.retain_journal)
      return fail(w.target, w.error);
  auto new_ledger = old_full;
  for (const auto &w : work) {
    if (!w.succeeded)
      continue;
    if (w.remove)
      new_ledger.entries.erase(w.target);
    else
      new_ledger.entries[w.target] = w.created;
  }
  // A concurrent edit can invalidate a placement between publication and
  // commit. Keep its original fingerprint and surface the conflict.
  for (const auto &w : work) {
    if (w.succeeded && !w.remove &&
        DeployLedger::state_of(w.target, w.created) != TargetState::Ours) {
      failures.push_back({w.target, w.source, "published file changed during deployment"});
      ++work_failed;
    }
  }
  if (!new_ledger.save(ledger_file))
    return fail(ledger_file, "Could not commit the deployment ledger.");
  if (!pending.entries.empty() && !fs::remove(pending_path(ledger_file), ec))
    return fail(ledger_file, "Could not retire the pending deployment journal.");
  for (const auto &w : work) {
    if (!w.duplicate.empty()) {
      const auto original = backup_root / w.created.parked;
      if (!safe_parent(backup_root, original) || !safe_parent(backup_root, w.duplicate) ||
          !duplicate_original(w.duplicate, original) || !fs::remove(w.duplicate, ec))
        Logger::instance().warn("deploy: retained original at " + w.duplicate.string());
    }
    if (!w.created.staged.empty() && safe_parent(deploy_root, deploy_root / w.created.staged) &&
        DeployLedger::state_of(deploy_root / w.created.staged, w.created) == TargetState::Ours)
      fs::remove(deploy_root / w.created.staged, ec);
  }
  if (!batch.empty() && safe_parent(deploy_root, batch / ".gmmprobe") &&
      !fs::remove(batch, ec) && ec)
    Logger::instance().warn("deploy: inspect recovery folder " + batch.string());

  // --- Phase F: case-insensitive alias pass (overlay mode, Windows games
  // only). The overlay mount is case-sensitive, but the game resolves paths
  // case-insensitively; lowercase symlink aliases make the staged tree
  // reachable under the spellings the game actually queries (Modex's
  // "data/interface/modex/...", OAR's "data/meshes/...") and funnel runtime
  // writes into one canonical casing instead of dual-case dirs. Direct mode
  // needs no aliases: the game reads its own (already-cased) game_dir, and
  // Wine/Proton resolve case-insensitively on their own.
  if (add_ci_aliases && !resolver.is_native_ci()) {
    const std::size_t aliases = add_case_insensitive_aliases(deploy_root);
    if (aliases == 0)
      Logger::instance().debug("case-insensitive aliases: none needed");

    // A mod may reference a directory with a different casing than the one
    // the canonical merged directory ended up with (e.g. a shortcut using
    // Foo/Tool.exe when the first mod created foo/). Alias every distinct
    // spelling mods use to the canonical directory so any configured path
    // resolves on a case-sensitive overlay mount. Shallowest first so nested
    // aliases have their parents in place.
    struct SpellingAlias {
      std::filesystem::path canonical;
      std::filesystem::path variant;
    };
    std::vector<SpellingAlias> alias_plan;
    for (const auto &[folded, spellings] : ci_spellings) {
      (void)folded;
      const auto &representative = *spellings.begin();
      const auto canonical =
          resolver.resolve_dir((representative.lexically_relative(deploy_root) /
                                ".gmmprobe")
                                   .string());
      for (const auto &variant : spellings)
        if (variant != canonical)
          alias_plan.push_back({canonical, variant});
    }
    std::sort(alias_plan.begin(), alias_plan.end(), [](const auto &a, const auto &b) {
      return std::distance(a.variant.begin(), a.variant.end()) <
             std::distance(b.variant.begin(), b.variant.end());
    });
    std::size_t spelling_aliases = 0;
    for (const auto &item : alias_plan) {
      std::error_code ec;
      std::filesystem::create_directories(item.variant.parent_path(), ec);
      if (ec)
        continue;
      std::filesystem::create_directory_symlink(item.canonical, item.variant, ec);
      if (!ec)
        ++spelling_aliases;
    }
    if (spelling_aliases)
      Logger::instance().debug("case-insensitive spelling aliases created: " +
                               std::to_string(spelling_aliases));
  }

  size_t file_count = 0;
  for (const auto &m : mods)
    file_count += m.files.size();
  for (const auto &f : failures)
    Logger::instance().error("deploy: " + f.target.string() + ": " + f.reason);
  {
    std::lock_guard<std::mutex> lock(g_failures_mutex);
    g_failures = std::move(failures);
  }
  Logger::instance().debug("deploy_all_enabled_mods: " + std::to_string(mods.size()) +
                           " mods processed, " + std::to_string(file_count) +
                           " files staged, " + std::to_string(work.size()) +
                           " touched (" + std::to_string(work_failed) + " failed)");
  return work_failed == 0;
}

void set_extra_mappings(std::vector<ExtraMapping> mappings) {
  std::lock_guard<std::mutex> lock(g_extra_mutex);
  g_extra_mappings = std::move(mappings);
}

std::vector<DeployFailure> last_deploy_failures() {
  std::lock_guard<std::mutex> lock(g_failures_mutex);
  return g_failures;
}

bool deploy_all_enabled_mods_parallel(const path &mods_dir, const path &staging_dir,
                                      const std::string &deploy_prefix,
                                      bool deploy_include_mod_id,
                                      const std::string &disable_mechanism,
                                      bool case_sensitive, unsigned int num_threads,
                                      const DeployProgressFn &progress) {
  return deploy_all_enabled_mods_parallel(
      mods_dir, staging_dir, deploy_prefix, deploy_include_mod_id,
      disable_mechanism, case_sensitive, num_threads, progress, false);
}

bool deploy_all_enabled_mods_parallel(const path &mods_dir, const path &staging_dir,
                                      const std::string &deploy_prefix,
                                      bool deploy_include_mod_id,
                                      const std::string &disable_mechanism,
                                      bool case_sensitive, unsigned int num_threads,
                                      const DeployProgressFn &progress,
                                      bool conflict_reversed, const std::string &game_id) {
  OverlayFsDeploy strategy(staging_dir, case_sensitive);
  return deploy_impl(mods_dir, staging_dir, deploy_prefix, deploy_include_mod_id,
                     disable_mechanism, case_sensitive, strategy,
                     ledger_path(staging_dir),
                     /*add_ci_aliases=*/!case_sensitive,
                     /*backup_root=*/{}, num_threads, progress, conflict_reversed, game_id);
}

bool deploy_all_enabled_mods_direct(const path &mods_dir, const path &game_dir,
                                    const std::string &deploy_prefix,
                                    bool deploy_include_mod_id,
                                    const std::string &disable_mechanism,
                                    bool case_sensitive, const path &ledger_file,
                                    const path &backup_root, unsigned int num_threads,
                                    const DeployProgressFn &progress) {
  return deploy_all_enabled_mods_direct(
      mods_dir, game_dir, deploy_prefix, deploy_include_mod_id,
      disable_mechanism, case_sensitive, ledger_file, backup_root, num_threads, progress, false);
}

bool deploy_all_enabled_mods_direct(const path &mods_dir, const path &game_dir,
                                    const std::string &deploy_prefix,
                                    bool deploy_include_mod_id,
                                    const std::string &disable_mechanism,
                                    bool case_sensitive, const path &ledger_file,
                                    const path &backup_root, unsigned int num_threads,
                                    const DeployProgressFn &progress,
                                    bool conflict_reversed, const std::string &game_id) {
  Symlink strategy(case_sensitive);
  return deploy_impl(mods_dir, game_dir, deploy_prefix, deploy_include_mod_id,
                     disable_mechanism, case_sensitive, strategy, ledger_file,
                     /*add_ci_aliases=*/false, backup_root, num_threads, progress,
                     conflict_reversed, game_id);
}

bool reconcile_mod_removal(const DeployConfig &cfg, const std::string &folder) {
  if (folder.empty() || cfg.deploy_target().empty() || cfg.mods_dir.empty())
    return false;
  Symlink strategy(cfg.case_sensitive);
  return deploy_impl(cfg.mods_dir, cfg.deploy_target(), cfg.deploy_prefix,
                     cfg.deploy_include_mod_id, cfg.disable_mechanism,
                     cfg.case_sensitive, strategy, cfg.ledger_file, false,
                     cfg.backup_root, 0, {}, cfg.conflict_reversed, cfg.game_id, folder);
}

bool remove_deployed_files(const path &game_dir, const path &backup_root,
                           const path &ledger_file, unsigned int num_threads,
                           const DeployProgressFn &progress) {
  auto ledger = DeployLedger::load(ledger_file);
  if (!recover(ledger, ledger_file, game_dir, backup_root)) {
    Logger::instance().error("undeploy: cannot verify deployment ledger or journal " +
                             ledger_file.string());
    return false;
  }
  if (ledger.entries.empty()) {
    if (progress)
      progress(0, 0);
    return true;
  }

  std::vector<std::pair<path, const LedgerEntry *>> targets;
  DeployLedger journal;
  targets.reserve(ledger.entries.size());
  for (const auto &[target, entry] : ledger.entries) {
    targets.push_back({target, &entry});
    journal_restore(journal, target, entry);
  }
  if (!journal.entries.empty() && !journal.save(pending_path(ledger_file)))
    return false;

  std::atomic<int> done{0};
  std::vector<unsigned char> unresolved(targets.size());
  const int total = static_cast<int>(targets.size());
  run_parallel(targets.size(), num_threads, [&](size_t i) {
    if (!remove_and_restore(targets[i].first, game_dir, backup_root, *targets[i].second, journal))
      unresolved[i] = 1;
    int d = done.fetch_add(1, std::memory_order_relaxed) + 1;
    if (progress)
      progress(d, total);
  });

  DeployLedger pending;
  for (size_t i = 0; i < targets.size(); ++i) {
    if (unresolved[i])
      pending.entries.emplace(targets[i].first, *targets[i].second);
  }
  if (pending.entries.empty()) {
    // An unresolved backup may itself be an unexpected empty directory.
    if (!backup_root.empty())
      prune_empty_dirs(backup_root);

    // Everything restored/removed: drop the ledger so the next deploy
    // re-evaluates from scratch (and re-backs-up restored originals).
    std::error_code ec;
    std::filesystem::remove(ledger_file, ec);
    if (ec) {
      Logger::instance().error("deploy: failed to remove ledger " + ledger_file.string() +
                               ": " + ec.message());
      return false;
    }
  } else if (pending.entries.size() != ledger.entries.size() && !pending.save(ledger_file)) {
    Logger::instance().error("deploy: failed to save pending removals to " +
                             ledger_file.string());
    return false;
  }
  std::error_code ec;
  if (!journal.entries.empty() && !fs::remove(pending_path(ledger_file), ec))
    return false;
  return pending.entries.empty();
}

bool deploy_all_enabled_mods(const path &mods_dir, const path &staging_dir,
                             const std::string &deploy_prefix,
                             bool deploy_include_mod_id,
                             const std::string &disable_mechanism,
                             bool case_sensitive) {
  return deploy_all_enabled_mods(
      mods_dir, staging_dir, deploy_prefix, deploy_include_mod_id,
      disable_mechanism, case_sensitive, false);
}

bool deploy_all_enabled_mods(const path &mods_dir, const path &staging_dir,
                             const std::string &deploy_prefix,
                             bool deploy_include_mod_id,
                             const std::string &disable_mechanism,
                             bool case_sensitive, bool conflict_reversed) {
  return deploy_all_enabled_mods_parallel(mods_dir, staging_dir, deploy_prefix,
                                          deploy_include_mod_id, disable_mechanism,
                                          case_sensitive, 1, nullptr, conflict_reversed);
}

}  // namespace engine
