#include "engine/deploy/external_mappings.h"

#include <algorithm>
#include <cctype>
#include <fstream>
#include <sstream>

namespace engine::external_mappings {
namespace {

namespace fs = std::filesystem;
using std::error_code;

struct Entry {
  bool linked = false;  // false: planned, the link may not exist yet
  fs::path source, target, backup;
};

std::vector<Entry> load(const fs::path &ledger) {
  std::vector<Entry> out;
  std::ifstream in(ledger);
  for (std::string line; std::getline(in, line);) {
    std::istringstream fields(line);
    std::string state, source, target, backup;
    if (std::getline(fields, state, '\t') && std::getline(fields, source, '\t') &&
        std::getline(fields, target, '\t')) {
      std::getline(fields, backup, '\t');
      out.push_back({state == "L", source, target, backup});
    }
  }
  return out;
}

bool save(const fs::path &ledger, const std::vector<Entry> &entries) {
  error_code ec;
  if (entries.empty()) {
    fs::remove(ledger, ec);
    return !ec;
  }
  const fs::path temp = ledger.string() + ".tmp";
  {
    std::ofstream out(temp, std::ios::trunc);
    for (const auto &e : entries)
      out << (e.linked ? "L" : "P") << '\t' << e.source.string() << '\t'
          << e.target.string() << '\t' << e.backup.string() << '\n';
    if (!out.flush())
      return false;
  }
  fs::rename(temp, ledger, ec);
  return !ec;
}

bool present(const fs::path &p) {
  error_code ec;
  return fs::exists(fs::symlink_status(p, ec));
}

bool inside(const fs::path &target, const fs::path &root) {
  const auto rel = target.lexically_relative(root);
  return !rel.empty() && rel != "." && *rel.begin() != "..";
}

std::string lower(std::string s) {
  std::transform(s.begin(), s.end(), s.begin(),
                 [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
  return s;
}

// Windows programs do not care about case: reuse what is already on disk.
fs::path existing_case(const fs::path &root, const fs::path &target) {
  fs::path out = root;
  for (const auto &part : target.lexically_relative(root)) {
    error_code ec;
    fs::path next = out / part;
    if (!present(next))
      for (fs::directory_iterator it(out, ec), end; !ec && it != end; it.increment(ec))
        if (lower(it->path().filename().string()) == lower(part.string())) {
          next = it->path();
          break;
        }
    out = next;
  }
  return out;
}

bool restore_one(const Entry &e) {
  error_code ec;
  // The original was never moved: whatever is at the target is not ours.
  if (!e.backup.empty() && !present(e.backup))
    return true;
  if (present(e.target)) {
    if (fs::is_symlink(e.target, ec) && fs::read_symlink(e.target, ec) == e.source) {
      if (!fs::remove(e.target, ec))
        return false;
    } else if (e.linked && fs::is_regular_file(e.target, ec)) {
      // The game saved over the link: that is the newest content of the source.
      fs::copy_file(e.target, e.source, fs::copy_options::overwrite_existing, ec);
      if (ec || !fs::remove(e.target, ec))
        return false;
    } else if (!e.backup.empty() || e.linked) {
      return false;
    }
  }
  if (!e.backup.empty() && !present(e.target)) {
    fs::rename(e.backup, e.target, ec);
    return !ec;
  }
  return true;
}

}  // namespace

bool restore(const fs::path &ledger) {
  auto entries = load(ledger);
  std::vector<Entry> kept;
  for (auto it = entries.rbegin(); it != entries.rend(); ++it)
    if (!restore_one(*it))
      kept.insert(kept.begin(), *it);
  return save(ledger, kept) && kept.empty();
}

std::vector<std::string> apply(const std::vector<Mapping> &mappings,
                               const fs::path &allowed_root, const fs::path &ledger) {
  std::vector<std::string> problems;
  restore(ledger);
  auto entries    = load(ledger);
  const auto root = allowed_root.lexically_normal();

  const auto link = [&](const fs::path &source, const fs::path &wanted, bool directory) {
    const auto normal = wanted.lexically_normal();
    const auto fail   = [&](const std::string &why) {
      problems.push_back(normal.string() + ": " + why);
    };
    if (root.empty() || !inside(normal, root))
      return fail("outside " + root.string());
    if ((source.string() + normal.string()).find_first_of("\t\n") != std::string::npos)
      return fail("unsupported file name");
    Entry entry;
    entry.source = source;
    entry.target = existing_case(root, normal);
    error_code ec;
    fs::create_directories(entry.target.parent_path(), ec);
    if (ec)
      return fail(ec.message());
    if (present(entry.target)) {
      entry.backup = entry.target.string() + ".gmm-original";
      if (present(entry.backup))
        return fail("a backup from an earlier run is in the way");
    }
    // Recorded before anything moves, so a crash can be undone.
    entries.push_back(entry);
    if (!save(ledger, entries)) {
      entries.pop_back();
      return fail("cannot write " + ledger.string());
    }
    if (!entry.backup.empty())
      fs::rename(entry.target, entry.backup, ec);
    if (!ec) {
      if (directory)
        fs::create_directory_symlink(source, entry.target, ec);
      else
        fs::create_symlink(source, entry.target, ec);
    }
    if (ec) {
      fail(ec.message());
      if (restore_one(entries.back()))
        entries.pop_back();
    } else {
      entries.back().linked = true;
    }
    save(ledger, entries);
  };

  for (const auto &m : mappings) {
    error_code ec;
    if (!m.directory) {
      if (fs::is_regular_file(m.source, ec))
        link(m.source, m.target, false);
    } else if (m.create_target) {
      fs::create_directories(m.source, ec);
      link(m.source, m.target, true);
    } else {
      for (fs::recursive_directory_iterator it(m.source, ec), end; !ec && it != end;
           it.increment(ec))
        if (it->is_regular_file(ec))
          link(it->path(), m.target / it->path().lexically_relative(m.source), false);
    }
  }
  return problems;
}

}  // namespace engine::external_mappings
