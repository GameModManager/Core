#include "engine/deploy/deploy_ledger.h"

#include "engine/profile/safe_write_file.h"

#include <chrono>
#include <fstream>
#include <sstream>
#include <vector>

namespace engine {
namespace fs = std::filesystem;

namespace {

  constexpr const char *kHeader = "#gmm-ledger";

  std::string escape(const std::string &s) {
    std::string out;
    out.reserve(s.size());
    for (char c : s) {
      switch (c) {
        case '\\': out += "\\\\"; break;
        case '\t': out += "\\t"; break;
        case '\n': out += "\\n"; break;
        default: out += c;
      }
    }
    return out;
  }

  std::string unescape(const std::string &s) {
    std::string out;
    out.reserve(s.size());
    for (size_t i = 0; i < s.size(); ++i) {
      if (s[i] == '\\' && i + 1 < s.size()) {
        const char n = s[++i];
        out += n == 't' ? '\t' : n == 'n' ? '\n' : n;
      } else {
        out += s[i];
      }
    }
    return out;
  }

  std::vector<std::string> split_tabs(const std::string &line) {
    std::vector<std::string> parts;
    size_t start = 0;
    for (;;) {
      const size_t tab = line.find('\t', start);
      if (tab == std::string::npos) {
        parts.push_back(line.substr(start));
        return parts;
      }
      parts.push_back(line.substr(start, tab - start));
      start = tab + 1;
    }
  }

  std::int64_t mtime_ticks(const fs::path &p, std::error_code &ec) {
    const auto t = fs::last_write_time(p, ec);
    return ec ? 0 : static_cast<std::int64_t>(t.time_since_epoch().count());
  }

}  // namespace

DeployLedger DeployLedger::load(const fs::path &file) {
  DeployLedger ledger;
  std::error_code ec;
  const auto status = fs::symlink_status(file, ec);
  if (status.type() == fs::file_type::not_found &&
      (!ec || ec == std::errc::no_such_file_or_directory))
    return ledger;

  // Reject ambiguous paths, including dangling links, before opening the file.
  ledger.read_failed_ = true;
  if (ec || !fs::is_regular_file(status))
    return ledger;
  const auto expected = fs::file_size(file, ec);
  if (ec)
    return ledger;
  std::ifstream in(file, std::ios::binary);
  if (!in)
    return ledger;
  std::uintmax_t bytes = 0;
  std::string line;
  bool v2 = false;
  bool first = true;
  while (std::getline(in, line)) {
    // Some file buffers report a short read as EOF. Count delimiters too,
    // allowing a final line without a newline.
    bytes += line.size() + (in.eof() ? 0 : 1);
    if (!in.eof() && !line.empty() && line.back() == '\r')
      line.pop_back();
    if (first) {
      first = false;
      if (line.rfind(kHeader, 0) == 0) {
        if (line != std::string(kHeader) + "\t2")
          return ledger;
        v2 = true;
        continue;
      }
    }
    if (line.empty())
      continue;
    const auto parts = split_tabs(line);
    if (parts.size() < 2 || parts[0].empty() || line.find('\0') != std::string::npos) {
      ledger.entries.clear();
      return ledger;
    }
    const fs::path target(v2 ? unescape(parts[0]) : parts[0]);
    LedgerEntry e;
    if (v2) {
      e.source = fs::path(unescape(parts[1]));
      if (parts.size() >= 5) {
        const char k = parts[2].empty() ? '?' : parts[2][0];
        e.kind = k == 'L' ? LedgerEntry::Kind::Link
                 : k == 'C' ? LedgerEntry::Kind::Copy
                            : LedgerEntry::Kind::Unknown;
        try {
          e.size  = static_cast<std::uintmax_t>(std::stoull(parts[3]));
          e.mtime = static_cast<std::int64_t>(std::stoll(parts[4]));
        } catch (...) {
          e.kind = LedgerEntry::Kind::Unknown;
        }
      }
    } else {
      // v1: "<target>\t<source>", unescaped (the source may contain tabs).
      e.source = fs::path(line.substr(line.find('\t') + 1));
    }
    if (e.source.empty() || !ledger.entries.emplace(target, std::move(e)).second) {
      ledger.entries.clear();
      return ledger;
    }
  }
  ledger.read_failed_ = in.bad() || !in.eof() || bytes != expected;
  if (ledger.read_failed_)
    ledger.entries.clear();
  return ledger;
}

bool DeployLedger::save(const fs::path &file) const {
  if (read_failed_)
    return false;
  std::ostringstream out;
  out << kHeader << '\t' << 2 << '\n';
  for (const auto &[target, e] : entries) {
    out << escape(target.string()) << '\t' << escape(e.source.string()) << '\t'
        << static_cast<char>(e.kind) << '\t' << e.size << '\t' << e.mtime << '\n';
  }
  // The one atomic-replace writer (temp + fsync + rename + dir fsync).
  return out && profile::safe_write_file(file, out.str());
}

LedgerEntry DeployLedger::describe(const fs::path &target, const fs::path &source) {
  LedgerEntry e;
  e.source = source;
  std::error_code ec;
  const auto st = fs::symlink_status(target, ec);
  if (ec)
    return e;
  if (fs::is_symlink(st)) {
    e.kind = LedgerEntry::Kind::Link;
  } else if (fs::is_regular_file(st)) {
    e.kind  = LedgerEntry::Kind::Copy;
    e.size  = fs::file_size(target, ec);
    if (!ec)
      e.mtime = mtime_ticks(target, ec);
    if (ec)
      e.kind = LedgerEntry::Kind::Unknown;
  }
  return e;
}

TargetState DeployLedger::state_of(const fs::path &target, const LedgerEntry &e) {
  std::error_code ec;
  const auto st = fs::symlink_status(target, ec);
  if (e.source.empty())
    return TargetState::Changed;
  if (ec && ec != std::errc::no_such_file_or_directory)
    return TargetState::Changed;  // Cannot verify ownership or absence.
  if (st.type() == fs::file_type::not_found)
    return TargetState::Missing;
  if (ec)
    return TargetState::Changed;

  if (fs::is_symlink(st)) {
    // A Copy entry whose target became a symlink is not what we made.
    if (e.kind == LedgerEntry::Kind::Copy)
      return TargetState::Changed;
    const auto actual = fs::read_symlink(target, ec);
    return !ec && actual.native() == e.source.native()
               ? TargetState::Ours
               : TargetState::Changed;
  }

  // Legacy real files have no recorded fingerprint to prove ownership.
  if (!fs::is_regular_file(st) || e.kind != LedgerEntry::Kind::Copy)
    return TargetState::Changed;
  const auto size = fs::file_size(target, ec);
  if (ec || size != e.size)
    return TargetState::Changed;
  const auto m = mtime_ticks(target, ec);
  return !ec && m == e.mtime ? TargetState::Ours : TargetState::Changed;
}

std::map<fs::path, fs::path> DeployLedger::sources() const {
  std::map<fs::path, fs::path> m;
  for (const auto &[target, e] : entries)
    m.emplace(target, e.source);
  return m;
}

}  // namespace engine
