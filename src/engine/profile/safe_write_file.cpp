#include "engine/profile/safe_write_file.h"

#include "platform/platform.h"

#include <atomic>
#include <cstdio>
#include <fstream>
#include <system_error>
#include <unistd.h>
#include <fcntl.h>

namespace engine::profile {

namespace {

  // Unique temp-file suffix: pid + monotonic counter. Two writers on the same
  // target never collide on the temp name, and a stale temp from a crashed
  // process is simply truncated by the next write.
  std::string unique_suffix() {
    static std::atomic<uint64_t> counter{0};
    return std::to_string(current_process_id()) + "_" +
           std::to_string(counter.fetch_add(1));
  }

}  // namespace

bool safe_write_file(const std::filesystem::path &target, const std::string &content) {
  std::error_code ec;
  const auto parent = target.parent_path();
  if (!parent.empty()) {
    std::filesystem::create_directories(parent, ec);
    if (ec) {
      return false;
    }
  }

  // Temp file lives in the same directory as the target so the final rename
  // stays on one filesystem (rename across devices fails with EXDEV).
  std::filesystem::path temp = target;
  temp += ".tmp" + unique_suffix();

  {
    std::ofstream out(temp, std::ios::binary | std::ios::trunc);
    if (!out) {
      return false;
    }
    out.write(content.data(), static_cast<std::streamsize>(content.size()));
    out.flush();
    if (!out) {
      out.close();
      std::filesystem::remove(temp, ec);
      return false;
    }
    out.close();
  }

#ifdef __linux__
  const int file_fd = ::open(temp.c_str(), O_RDONLY);
  if (file_fd >= 0) {
    if (::fsync(file_fd) != 0) {
      ::close(file_fd);
      std::filesystem::remove(temp, ec);
      return false;
    }
    ::close(file_fd);
  } else {
    std::filesystem::remove(temp, ec);
    return false;
  }
#endif

  if (!atomic_replace(temp, target)) {
    std::filesystem::remove(temp, ec);
    return false;
  }
#ifdef __linux__
  const int dir_fd =
      ::open(parent.empty() ? "." : parent.c_str(), O_RDONLY | O_DIRECTORY);
  if (dir_fd >= 0) {
    const bool synced = (::fsync(dir_fd) == 0);
    ::close(dir_fd);
    if (!synced)
      return false;
  }
#endif
  return true;
}

}  // namespace engine::profile