#pragma once

#include <QObject>
#include <memory>

class QLocalServer;
class QLocalSocket;

namespace engine {

namespace ipc_detail {
// Send one newline-terminated request. Legacy peers close without a reply.
bool send_request(QLocalSocket &socket, const QByteArray &request);
}  // namespace ipc_detail

namespace desktop_ipc {
QString url_socket_path();
}  // namespace desktop_ipc

// Ensures only one instance of the application runs at a time.
// Uses QLockFile for instance detection and QLocalServer/QLocalSocket for
// cross-process focus requests. Both listeners share the private directory.
class MultiProcess : public QObject {
  Q_OBJECT
public:
  explicit MultiProcess(QObject *parent = nullptr);
  ~MultiProcess() override;

  // Try to acquire the singleton lock.
  // Returns true when the lock is acquired, even if focus is unavailable.
  // On failure, hasLockError distinguishes access errors from contention.
  // Non-blocking by default (timeout 0): stale-lock detection (dead PID)
  // still runs, but we never wait on a live holder. A second instance
  // must probe and exit fast, not stall startup.
  bool tryAcquire(int staleLockTimeoutMs = 0);
  [[nodiscard]] bool hasLockError() const;

  // GUI thread only. The singleton owner closes this listener before unlocking.
  static bool listenForUrls(QLocalServer &server);

  // Request the running instance to bring its window to the front.
  // Only meaningful when tryAcquire() returned false.
  bool requestFocus();

signals:
  // Emitted when another instance requests that we come to the front.
  void focusRequested();

private:
  class Impl;
  std::unique_ptr<Impl> impl_;
};

}  // namespace engine
