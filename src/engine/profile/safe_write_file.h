#pragma once

#include <filesystem>
#include "platform/platform.h"
#include <string>

namespace engine::profile {

enum class SafeWriteResult {
  NotReplaced,
  ReplacedSyncFailed,  // New contents are visible, directory sync or close failed.
  Replaced
};

// Create missing parents and atomically replace a regular file or create a new
// one. Reject final symlinks. Callers must serialize changes to the destination
// and use a trusted directory. POSIX preserves rwx bits only (new files 0600).
// Ownership, ACLs and other metadata are not copied. Temporary file cleanup is
// best effort. Sync covers the file and immediate directory on POSIX, and file
// flush plus a write-through move on Windows.
[[nodiscard]] SafeWriteResult safe_write_file_result(const std::filesystem::path &target,
                                                     const std::string &content);

[[nodiscard]] SafeWriteResult safe_write_stream(const std::filesystem::path &target,
                                                const FileProducer &produce);

// True only if replacement and all sync steps succeeded. False can mean that
// replacement already happened. Use safe_write_file_result before deciding to retry.
[[nodiscard]] bool safe_write_file(const std::filesystem::path &target,
                                   const std::string &content);

}  // namespace engine::profile
