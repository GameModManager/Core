#pragma once

#include <cstdlib>
#include <filesystem>
#include <optional>
#include <stdexcept>
#include <string>

namespace gmm_test {

class TrashRedirect {
public:
#ifdef _WIN32
  // The Windows shell chooses the Recycle Bin independently of HOME and XDG.
  explicit TrashRedirect(const std::filesystem::path &) {}
#else
  explicit TrashRedirect(const std::filesystem::path &home) {
#ifdef __APPLE__
    files = home / ".Trash";
    // The macOS adapter only uses an existing, writable trash directory.
    std::filesystem::create_directories(files);
#else
    files = home / "Trash" / "files";
#endif
    if (const char *value = std::getenv(variable))
      previous = value;
    if (::setenv(variable, home.c_str(), 1) != 0)
      throw std::runtime_error("Failed to redirect test trash");
  }

  ~TrashRedirect() {
    if (previous)
      ::setenv(variable, previous->c_str(), 1);
    else
      ::unsetenv(variable);
  }

  std::filesystem::path files;
#endif

  TrashRedirect(const TrashRedirect &)            = delete;
  TrashRedirect &operator=(const TrashRedirect &) = delete;

private:
#ifndef _WIN32
#ifdef __APPLE__
  static constexpr const char *variable = "HOME";
#else
  static constexpr const char *variable = "XDG_DATA_HOME";
#endif
  std::optional<std::string> previous;
#endif
};

}  // namespace gmm_test
