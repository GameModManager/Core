#include "engine/mod/meta/priority_store.h"

#include "engine/profile/safe_write_file.h"

#include <cstdlib>
#include <fstream>
#include <sstream>

namespace engine {

namespace {
constexpr const char *kHeader = "#gmm-priorities\t1";

std::string escape(const std::string &s) {
  std::string o;
  o.reserve(s.size());
  for (char c : s) {
    switch (c) {
      case '\\': o += "\\\\"; break;
      case '\t': o += "\\t"; break;
      case '\n': o += "\\n"; break;
      case '\r': o += "\\r"; break;
      default: o += c;
    }
  }
  return o;
}

std::string unescape(const std::string &s) {
  std::string o;
  o.reserve(s.size());
  for (size_t i = 0; i < s.size(); ++i) {
    if (s[i] == '\\' && i + 1 < s.size()) {
      switch (s[++i]) {
        case 't': o += '\t'; break;
        case 'n': o += '\n'; break;
        case 'r': o += '\r'; break;
        default: o += s[i];
      }
    } else {
      o += s[i];
    }
  }
  return o;
}
}  // namespace

std::filesystem::path PriorityStore::file_for(const std::filesystem::path &mods_dir) {
  return mods_dir / ".gmm_priorities";
}

PriorityStore PriorityStore::load(const std::filesystem::path &mods_dir) {
  PriorityStore store;
  if (mods_dir.empty())
    return store;
  std::ifstream in(file_for(mods_dir), std::ios::binary);
  if (!in)
    return store;
  std::string line;
  while (std::getline(in, line)) {
    if (!line.empty() && line.back() == '\r')
      line.pop_back();
    if (line.empty() || line[0] == '#')
      continue;
    const auto tab = line.rfind('\t');
    if (tab == std::string::npos || tab == 0)
      continue;
    char *end       = nullptr;
    const long prio = std::strtol(line.c_str() + tab + 1, &end, 10);
    if (end == line.c_str() + tab + 1)
      continue;
    store.map_[unescape(line.substr(0, tab))] = static_cast<int>(prio);
  }
  return store;
}

bool PriorityStore::save(const std::filesystem::path &mods_dir,
                         const std::vector<std::pair<std::string, int>> &entries) {
  if (mods_dir.empty())
    return false;
  std::string out;
  out.reserve(entries.size() * 40 + 32);
  out += kHeader;
  out += '\n';
  for (const auto &[id, prio] : entries) {
    out += escape(id);
    out += '\t';
    out += std::to_string(prio);
    out += '\n';
  }
  return profile::safe_write_file(file_for(mods_dir), out);
}

}  // namespace engine
