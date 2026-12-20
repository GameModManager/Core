#include "engine/profile/safe_write_file.h"

#include "platform/platform.h"

#include <atomic>
#include <cstdint>
#include <system_error>

namespace engine::profile {

SafeWriteResult safe_write_file_result(const std::filesystem::path &target,
                                       const std::string &content) {
  return safe_write_stream(target, [&](const FileSink &sink) { return sink(content); });
}

SafeWriteResult safe_write_stream(const std::filesystem::path &target,
                                  const FileProducer &produce) {
  namespace fs = std::filesystem;
  // Native path APIs stop at NUL, which would discard the temporary suffix.
  if (target.filename().empty() ||
      target.native().find(fs::path::value_type{}) != fs::path::string_type::npos)
    return SafeWriteResult::NotReplaced;

  std::error_code ec;
  const auto parent = target.parent_path();
  if (!parent.empty()) {
    fs::create_directories(parent, ec);
    if (ec)
      return SafeWriteResult::NotReplaced;
  }

  const auto status = fs::symlink_status(target, ec);
  if ((ec && ec != std::errc::no_such_file_or_directory) ||
      (status.type() != fs::file_type::not_found && !fs::is_regular_file(status)) ||
      (fs::is_regular_file(status) && status.permissions() == fs::perms::unknown))
    return SafeWriteResult::NotReplaced;

  const auto access = fs::is_regular_file(status)
                          ? status.permissions() & fs::perms::all
                          : fs::perms::owner_read | fs::perms::owner_write;

  // Keep the backup service's suffix convention. Skip stale names without
  // touching them, even if a PID has been reused after a crash.
  static std::atomic<std::uint64_t> counter{0};
  for (int attempt = 0; attempt < 64; ++attempt) {
    auto temp = target;
    temp += ".tmp" + std::to_string(current_process_id()) + "_" +
            std::to_string(counter.fetch_add(1));
    const auto staged = write_exclusive_stream(temp, produce, access);
    if (staged == ExclusiveWriteResult::Exists)
      continue;
    if (staged == ExclusiveWriteResult::Failed)
      return SafeWriteResult::NotReplaced;

    const auto current = fs::symlink_status(target, ec);
    if ((ec && ec != std::errc::no_such_file_or_directory) ||
        current.type() != status.type() || current.permissions() != status.permissions() ||
        !atomic_replace(temp, target)) {
      fs::remove(temp, ec);
      return SafeWriteResult::NotReplaced;
    }
    return sync_replacement_directory(parent.empty() ? fs::path(".") : parent)
               ? SafeWriteResult::Replaced
               : SafeWriteResult::ReplacedSyncFailed;
  }
  return SafeWriteResult::NotReplaced;
}

bool safe_write_file(const std::filesystem::path &target, const std::string &content) {
  return safe_write_file_result(target, content) == SafeWriteResult::Replaced;
}

}  // namespace engine::profile
