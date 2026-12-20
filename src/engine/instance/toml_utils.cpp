#include "engine/instance/toml_utils.h"

#include "engine/profile/safe_write_file.h"

#include <algorithm>
#include <fstream>
#include <iterator>
#include <mutex>
#include <sstream>
#include <string_view>
#include <unordered_map>
#include <utility>

namespace engine {

namespace {

  constexpr size_t kMaxInstanceBytes = 16 * 1024 * 1024;

  std::optional<std::string> read_instance_bytes(const std::filesystem::path &path,
                                                 bool writable) {
    std::error_code ec;
    if (!std::filesystem::is_regular_file(path, ec))
      return std::nullopt;
    const auto size = std::filesystem::file_size(path, ec);
    if (ec || size > kMaxInstanceBytes)
      return std::nullopt;
    // Replacement only requires directory permissions on POSIX. For edits
    // require write access to the settings themselves, without truncation.
    auto mode = std::ios::in | std::ios::binary;
    if (writable)
      mode |= std::ios::out;
    std::fstream in(path, mode);
    std::string bytes(size, '\0');
    if (!in.read(bytes.data(), static_cast<std::streamsize>(size)) ||
        in.peek() != std::char_traits<char>::eof() || in.bad())
      return std::nullopt;
    return bytes;
  }

  // Skip one TOML string, including literal strings and the optional one
  // or two extra quotes at the end of a multiline string.
  size_t after_string(std::string_view text, size_t start) {
    const char quote = text[start];
    const bool multi = text.substr(start, 3) == "\"\"\"" ||
                       text.substr(start, 3) == "'''";
    size_t i = start + (multi ? 3 : 1);
    while (i < text.size()) {
      if (quote == '"' && text[i] == '\\') {
        i += 2;
      } else if (text[i] != quote) {
        ++i;
      } else if (!multi) {
        return i + 1;
      } else {
        const auto first = i;
        while (i < text.size() && text[i] == quote)
          ++i;
        if (i - first >= 3)
          return i;
      }
    }
    return text.size();
  }

  // Only the old root executables array contained JSON objects. Track
  // delimiters outside strings/comments and leave validation to toml++.
  bool repair_legacy_executables(std::string &text) {
    constexpr std::string_view fields[] = {
        "path", "title", "args", "cwd", "mod", "icon", "env", "elev", "steam"};
    const std::string_view view(text);
    int arrays = 0, tables = 0;
    bool repairing = false, changed = false;
    bool line_start = true;
    size_t i = view.starts_with("\xEF\xBB\xBF") ? 3 : 0;
    while (i < text.size()) {
      const auto c = text[i];
      if (c == '#') {
        i = view.find('\n', i);
        continue;
      }
      if (c == '\n')
        line_start = true;
      if (c == ' ' || c == '\t' || c == '\r' || c == '\n') {
        ++i;
        continue;
      }
      if (line_start && arrays == 0 && tables == 0) {
        if (c == '[')
          return false;  // A table header ends the root assignments.
        constexpr std::string_view key = "executables";
        if (view.substr(i).starts_with(key)) {
          auto pos = view.find_first_not_of(" \t", i + key.size());
          if (pos != view.npos && text[pos] == '=') {
            pos = view.find_first_not_of(" \t", pos + 1);
            if (pos != view.npos && text[pos] == '[') {
              repairing = true;
              i = pos + 1;
              arrays = 1;
              line_start = false;
              continue;
            }
          }
        }
      }
      line_start = false;
      if (c == '"' || c == '\'') {
        const auto end = after_string(view, i);
        if (repairing && arrays == 1 && tables == 1 && c == '"' && end > i + 1) {
          const auto prev = view.find_last_not_of(" \t", i - 1);
          const auto field = view.substr(i + 1, end - i - 2);
          const auto pos = view.find_first_not_of(" \t", end);
          if (prev != view.npos && (text[prev] == '{' || text[prev] == ',') &&
              pos != view.npos && text[pos] == ':' &&
              std::find(std::begin(fields), std::end(fields), field) !=
                  std::end(fields)) {
            text[pos] = '=';
            changed = true;
          }
        }
        i = end;
        continue;
      }
      if (c == '[')
        ++arrays;
      if (c == ']' && --arrays == 0 && repairing)
        return changed;
      if (c == '{')
        ++tables;
      if (c == '}')
        --tables;
      ++i;
    }
    return false;
  }

  struct TomlCacheEntry {
    std::string bytes;
    toml::table table;
  };

  std::mutex &toml_cache_mutex() {
    static std::mutex mutex;
    return mutex;
  }

  std::unordered_map<std::string, TomlCacheEntry> &toml_cache() {
    static std::unordered_map<std::string, TomlCacheEntry> cache;
    return cache;
  }

  std::string toml_cache_key(const std::filesystem::path &path) {
    std::error_code ec;
    auto abs = std::filesystem::absolute(path, ec);
    if (ec)
      return path.string();
    return abs.lexically_normal().string();
  }

}  // namespace

std::optional<toml::table> parse_instance_toml_content(const std::string &content) {
  if (content.size() > kMaxInstanceBytes)
    return std::nullopt;
  try {
    return toml::parse(content);
  } catch (const toml::parse_error &) {
    auto repaired = content;
    if (!repair_legacy_executables(repaired))
      return std::nullopt;
    try {
      auto table = toml::parse(repaired);
      const auto *entries = table["executables"].as_array();
      if (!entries)
        return std::nullopt;
      for (const auto &entry : *entries) {
        if (entry.is_string())
          continue;
        const auto *item = entry.as_table();
        if (!item || !(*item)["path"].is_string())
          return std::nullopt;
      }
      return table;
    } catch (const toml::parse_error &) {
      return std::nullopt;
    }
  }
}

std::optional<toml::table> parse_instance_toml(const std::filesystem::path &path) {
  auto bytes = read_instance_bytes(path, false);
  if (!bytes)
    return std::nullopt;
  const std::string key = toml_cache_key(path);
  {
    std::lock_guard<std::mutex> lock(toml_cache_mutex());
    const auto it = toml_cache().find(key);
    if (it != toml_cache().end() && it->second.bytes == *bytes)
      return it->second.table;
  }
  auto tbl = parse_instance_toml_content(*bytes);
  if (tbl) {
    std::lock_guard<std::mutex> lock(toml_cache_mutex());
    toml_cache()[key] = TomlCacheEntry{std::move(*bytes), *tbl};
  }
  return tbl;
}

bool mutate_instance_toml(const std::filesystem::path &path,
                          const std::function<void(toml::table &)> &edit,
                          MissingInstanceFile missing) {
  // Serialize the entire read-modify-write operation within this process.
  static std::mutex writer_mutex;
  std::lock_guard<std::mutex> writer_lock(writer_mutex);
  // A cached mtime and size cannot prove that the current bytes are readable
  // or unchanged. Never replace a symlink (including a dangling one).
  std::error_code ec;
  const auto status = std::filesystem::symlink_status(path, ec);
  toml::table table;
  std::optional<std::string> bytes;
  if (status.type() == std::filesystem::file_type::not_found) {
    if (missing == MissingInstanceFile::Reject ||
        (ec && ec != std::errc::no_such_file_or_directory))
      return false;
    // safe_write_file would otherwise create a missing instance directory.
    const auto parent = path.parent_path();
    if (!parent.empty() && !std::filesystem::is_directory(parent, ec))
      return false;
  } else {
    if (ec || !std::filesystem::is_regular_file(status))
      return false;
    bytes = read_instance_bytes(path, true);
    if (!bytes)
      return false;
    auto parsed = parse_instance_toml_content(*bytes);
    if (!parsed)
      return false;
    table = std::move(*parsed);
  }

  edit(table);
  const auto content = serialize_instance_toml(table);
  if (content.empty() || content.size() > kMaxInstanceBytes)
    return false;
  // Avoid replacing a document changed or removed while the edit was prepared.
  const auto current = std::filesystem::symlink_status(path, ec);
  if (bytes) {
    if (ec || !std::filesystem::is_regular_file(current) ||
        read_instance_bytes(path, true) != bytes)
      return false;
  } else if (current.type() != std::filesystem::file_type::not_found ||
             (ec && ec != std::errc::no_such_file_or_directory)) {
    return false;
  }
  const bool ok = profile::safe_write_file(path, content);
  // A directory sync can fail after the replacement has already happened.
  invalidate_instance_toml_cache(path);
  return ok;
}

void invalidate_instance_toml_cache(const std::filesystem::path &path) {
  std::lock_guard<std::mutex> lock(toml_cache_mutex());
  toml_cache().erase(toml_cache_key(path));
}

void clear_instance_toml_cache() {
  std::lock_guard<std::mutex> lock(toml_cache_mutex());
  toml_cache().clear();
}

std::string serialize_instance_toml(const toml::table &tbl) {
  std::ostringstream ss;
  ss << toml::toml_formatter(tbl);
  ss << '\n';
  return ss ? ss.str() : std::string{};
}

}  // namespace engine
