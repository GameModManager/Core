#pragma once

#include <chrono>
#include <optional>
#include <string>

#include "engine/update/self_updater.h"

namespace engine::update {

// "Skip this version" silences the automatic prompt for exactly that release;
// a newer one prompts again, and a check the user starts by hand always shows
// the result.
inline bool should_offer_update(const UpdateInfo &info, const std::string &skipped_version,
                                bool user_initiated) {
  if (!info.available || !info.error_message.empty())
    return false;
  return user_initiated || info.version != skipped_version;
}

// The automatic check runs at most once per interval; never-checked is due.
inline bool update_check_due(std::optional<std::chrono::system_clock::time_point> last,
                             std::chrono::system_clock::time_point now,
                             std::chrono::hours interval = std::chrono::hours(24)) {
  return !last || now - *last >= interval || now < *last;
}

}  // namespace engine::update
