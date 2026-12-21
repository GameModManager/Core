#pragma once

#include <filesystem>
#include <memory>
#include <optional>
#include <string>

class QLockFile;

namespace engine {

// Exclusive, cross-process lock on one instance: <instance_root>/.gmm.lock.
//
// Held for the duration of an operation that rewrites deploy state (deploy,
// undeploy, redeploy, launch preparation), never for the game's runtime. The
// app-wide single-instance guard does not cover this: headless launches and
// --multiple skip it, and two processes interleaving on one ledger can lose
// entries or park the wrong "original". A crashed holder never leaves the lock
// stuck (QLockFile detects a dead owner); a live holder is never stolen.
class InstanceLock {
public:
  // Waits up to timeout_ms for the lock (0 = try once). Returns nullopt when
  // another process or thread holds it; `busy_reason` then says who.
  [[nodiscard]] static std::optional<InstanceLock>
  acquire(const std::filesystem::path &instance_root, int timeout_ms,
          std::string *busy_reason = nullptr);

  InstanceLock(InstanceLock &&) noexcept;
  InstanceLock &operator=(InstanceLock &&) noexcept;
  ~InstanceLock();

  // The message shown when an operation cannot start because the lock is held.
  static std::string busy_message(const std::filesystem::path &instance_root);

private:
  explicit InstanceLock(std::unique_ptr<QLockFile> file);
  std::unique_ptr<QLockFile> file_;
};

}  // namespace engine
