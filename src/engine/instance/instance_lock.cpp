#include "engine/instance/instance_lock.h"

#include <QLockFile>
#include <QString>

namespace engine {

namespace {
  QString lock_path(const std::filesystem::path &root) {
    return QString::fromStdString((root / ".gmm.lock").string());
  }
}  // namespace

InstanceLock::InstanceLock(std::unique_ptr<QLockFile> file) : file_(std::move(file)) {}
InstanceLock::InstanceLock(InstanceLock &&) noexcept            = default;
InstanceLock &InstanceLock::operator=(InstanceLock &&) noexcept = default;
InstanceLock::~InstanceLock()                                   = default;

std::string InstanceLock::busy_message(const std::filesystem::path &instance_root) {
  QLockFile probe(lock_path(instance_root));
  qint64 pid = 0;
  QString host, app;
  std::string who = "another GameModManager process";
  if (probe.getLockInfo(&pid, &host, &app) && pid > 0)
    who += " (PID " + std::to_string(pid) + ")";
  return "This instance is busy: " + who +
         " is deploying or changing it. Try again when it finishes.";
}

std::optional<InstanceLock> InstanceLock::acquire(const std::filesystem::path &instance_root,
                                                  int timeout_ms, std::string *busy_reason) {
  auto file = std::make_unique<QLockFile>(lock_path(instance_root));
  // 0 = never treat a live holder's lock as stale. A dead owner is still
  // detected and cleaned up by QLockFile itself.
  file->setStaleLockTime(0);
  if (!file->tryLock(timeout_ms)) {
    if (busy_reason)
      *busy_reason = busy_message(instance_root);
    return std::nullopt;
  }
  return InstanceLock(std::move(file));
}

}  // namespace engine
