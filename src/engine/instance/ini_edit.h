#pragma once

#include <string>
#include <string_view>

namespace engine {

struct IniEditResult {
  bool supported = false;  // false: nothing to edit (no such section), not an error
  std::string error;       // non-empty: the file is not safe to edit
};

// Set `key` in `[section]`, editing only that value in place so every other byte
// of the file (including the local-save redirect) is preserved. A missing key is
// inserted at the top of the section; a missing section is a no-op. `valid`
// vets an existing value before it is replaced.
[[nodiscard]] IniEditResult edit_ini_value(std::string &bytes, std::string_view section,
                                           std::string_view key, std::string_view value,
                                           bool (*valid)(std::string_view));

}  // namespace engine
