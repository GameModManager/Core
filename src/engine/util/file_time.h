#pragma once

#include <chrono>

namespace engine {

// File clocks can have different epochs. MSVC converts via UTC, so let
// argument-dependent lookup find clock_cast only when to_sys is absent.
template <typename Clock, typename Duration>
std::chrono::seconds::rep file_epoch_seconds(std::chrono::time_point<Clock, Duration> time) {
  const auto system_time = [time] {
    if constexpr (requires { Clock::to_sys(time); })
      return Clock::to_sys(time);
    else
      return clock_cast<std::chrono::system_clock>(time);
  }();
  return std::chrono::duration_cast<std::chrono::seconds>(system_time.time_since_epoch()).count();
}

}  // namespace engine
