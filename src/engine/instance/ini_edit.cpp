#include "engine/instance/ini_edit.h"

#include <algorithm>
#include <cctype>

namespace engine {
namespace {
std::string lower(std::string s) {
  std::transform(s.begin(), s.end(), s.begin(),
                 [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
  return s;
}
}  // namespace

// Set `key` in `[section]` of an INI, keeping offsets into the original bytes.
// Never serialize unrelated settings, including the local-save redirect,
// through a parsed INI representation. A missing key is inserted at the top of
// the section; a missing section is unsupported (no-op). `valid` vets the
// existing value before it is replaced.
IniEditResult edit_ini_value(std::string &bytes, std::string_view section,
                             std::string_view key, const IniValueFn &next) {
  using View = std::string_view;
  constexpr auto none = View::npos;
  if (bytes.find('\0') != none)
    return {};
  const auto trim = [](View v) {
    const auto first = v.find_first_not_of(" \t");
    return first == View::npos ? View{} :
        v.substr(first, v.find_last_not_of(" \t") - first + 1);
  };
  const auto wanted_section = lower(std::string(section));
  const auto wanted_key     = lower(std::string(key));
  bool inside = false;
  size_t insert = none, value_begin = none, value_end = none;
  std::optional<std::string> wanted_value;
  std::string newline;
  for (size_t pos = bytes.starts_with("\xef\xbb\xbf") ? 3 : 0; pos < bytes.size();) {
    auto end = bytes.find_first_of("\r\n", pos);
    if (end == none)
      end = bytes.size();
    View line(bytes.data() + pos, end - pos);
    pos = end;
    if (pos < bytes.size() && bytes[pos] == '\r')
      ++pos;
    if (pos < bytes.size() && bytes[pos] == '\n')
      ++pos;
    line = trim(line.substr(0, line.find_first_of(";#")));
    if (line.empty())
      continue;
    if (line.front() == '[') {
      if (line.back() != ']')
        return {false, "Malformed game INI section."};
      inside = lower(std::string(trim(line.substr(1, line.size() - 2)))) == wanted_section;
      if (inside) {
        if (insert != none)
          return {false, "Ambiguous [" + std::string(section) + "] sections in game INI."};
        insert = pos;
        newline = bytes.substr(end, pos - end);
      }
      continue;
    }
    const auto eq = line.find('=');
    if (!inside || lower(std::string(trim(line.substr(0, eq)))) != wanted_key)
      continue;
    if (eq == none || value_begin != none)
      return {false, "Invalid or duplicate " + std::string(key) + " in game INI."};
    const auto old_value = trim(line.substr(eq + 1));
    wanted_value = next(old_value);
    if (!wanted_value)
      return {false, "Unrecognized " + std::string(key) + " value in game INI."};
    const auto after_eq = static_cast<size_t>(line.data() - bytes.data()) + eq + 1;
    value_begin = after_eq + (line.substr(eq + 1).find_first_not_of(" \t") == none
                                  ? 0
                                  : line.substr(eq + 1).find_first_not_of(" \t"));
    value_end   = value_begin + old_value.size();
  }
  if (insert == none)
    return {};
  if (value_begin != none)
    bytes.replace(value_begin, value_end - value_begin, *wanted_value);
  else {
    const auto fresh = next({});
    if (!fresh)
      return {false, "Unrecognized " + std::string(key) + " value in game INI."};
    const std::string setting = std::string(key) + "=" + *fresh;
    if (newline.empty())
      bytes.append(bytes.find("\r\n") == none ? "\n" : "\r\n").append(setting);
    else
      bytes.insert(insert, setting + newline);
  }
  return {true, {}};
}

}  // namespace engine
