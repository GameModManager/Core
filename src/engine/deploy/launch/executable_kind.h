#pragma once

#include <algorithm>
#include <cctype>
#include <filesystem>
#include <string>

namespace engine {

// THE decision between "run through Proton/Wine" and "exec directly".
// Extension match is case-insensitive: Windows file names are, so a mod's
// "Tool.Exe" is a Windows program even though ".Exe" != ".exe". Every launch
// path (GUI, CLI, the launch-prep checks) calls this one function; two copies
// of the rule had already drifted apart.
//
// Not covered on purpose: .lnk and .msi need "wine start" / msiexec rather than
// being passed as the program, so classifying them here would make Proton fail
// differently rather than succeed.
[[nodiscard]] inline std::string launch_extension(const std::filesystem::path &file) {
  std::string ext = file.extension().string();
  if (ext.size() < 2 || ext[0] != '.')
    return {};
  ext.erase(0, 1);
  std::transform(ext.begin(), ext.end(), ext.begin(),
                 [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
  return ext;
}

[[nodiscard]] inline bool requires_windows_handler(const std::filesystem::path &file) {
  const auto ext = launch_extension(file);
  return ext == "msi" || ext == "lnk";
}

[[nodiscard]] inline bool is_windows_executable(const std::filesystem::path &file) {
  const auto ext = launch_extension(file);
  return ext == "exe" || ext == "com" || ext == "bat" || ext == "cmd";
}

}  // namespace engine
