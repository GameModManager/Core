#pragma once

#include <functional>
#include <optional>
#include <string>
#include <string_view>

namespace engine {

struct IniEditResult {
  bool supported = false;  // false: nothing to edit (no such section), not an error
  std::string error;       // non-empty: the file is not safe to edit
};

// Set `key` in `[section]`, editing only that value in place so every other byte
// of the file (including the local-save redirect) is preserved. `next` receives
// the current value (empty when the key is missing) and returns the new value,
// or nullopt to reject the current one as an error. A missing key is inserted at
// the top of the section; a missing section is a no-op.
using IniValueFn = std::function<std::optional<std::string>(std::string_view current)>;
[[nodiscard]] IniEditResult edit_ini_value(std::string &bytes, std::string_view section,
                                           std::string_view key, const IniValueFn &next);

}  // namespace engine
