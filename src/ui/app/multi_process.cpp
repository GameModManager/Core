#include "ui/app/multi_process.h"
#include "engine/log/logger.h"
#include "platform/platform.h"

#include <QDeadlineTimer>
#include <QDir>
#include <QLocalServer>
#include <QLocalSocket>
#include <QLockFile>

#include <cstdlib>
#include <filesystem>
#include <system_error>

namespace {

const QByteArray kFocusRequest("focus\n");

std::string lock_dir() {
  std::string base = engine::safe_home_dir().string() + "/.local/share/GameModManager";
  std::error_code ec;
  std::filesystem::create_directories(base, ec);
  return base;
}

std::string lock_file_path() {
  return lock_dir() + "/gmm.lock";
}

std::string focus_socket_path() {
  return lock_dir() + "/gmm-focus.sock";
}

}  // namespace

namespace engine {

bool ipc_detail::send_request(QLocalSocket &socket, const QByteArray &request) {
  if (socket.write(request) != request.size())
    return false;
  QDeadlineTimer write_deadline(1000);
  while (socket.bytesToWrite() > 0) {
    if (write_deadline.hasExpired() ||
        !socket.waitForBytesWritten(static_cast<int>(write_deadline.remainingTime())))
      return false;
  }

  // A reply may already be buffered or arrive in pieces. Only a silent
  // peer close is compatible with legacy senders' delivery semantics.
  QDeadlineTimer deadline(3000);
  const QByteArray expected("ok\n");
  QByteArray reply;
  for (;;) {
    if (socket.bytesAvailable())
      reply += socket.read(expected.size() + 1 - reply.size());
    if (reply == expected)
      return true;
    if (!expected.startsWith(reply))
      return false;
    if (socket.state() == QLocalSocket::UnconnectedState)
      return reply.isEmpty() && socket.error() == QLocalSocket::PeerClosedError;
    if (deadline.hasExpired())
      return false;
    if (!socket.waitForReadyRead(static_cast<int>(deadline.remainingTime())) &&
        !socket.bytesAvailable() && socket.state() != QLocalSocket::UnconnectedState)
      return false;
  }
}

class MultiProcess::Impl {
public:
  QLockFile lock_file{QString::fromStdString(lock_file_path())};
  QLocalServer focus_server;
  bool locked = false;
};

MultiProcess::MultiProcess(QObject *parent)
    : QObject(parent), impl_(std::make_unique<Impl>()) {
  // Long-lived singleton lock: disable timestamp-based staleness so a
  // live holder is never stolen (per QLockFile docs, 0 disables the
  // mtime check; dead-PID detection still applies). Crashed instances
  // are reclaimed via the PID check instead of waiting out the
  // 30 s default.
  impl_->lock_file.setStaleLockTime(0);
  connect(&impl_->focus_server, &QLocalServer::newConnection, this, [this]() {
    auto *sock = impl_->focus_server.nextPendingConnection();
    if (!sock)
      return;
    connect(sock, &QLocalSocket::disconnected, sock, &QObject::deleteLater);
    connect(sock, &QLocalSocket::readyRead, this, [this, sock]() {
      // Leave partial requests in Qt's socket buffer until the line is complete.
      if (!sock->canReadLine() && sock->bytesAvailable() < kFocusRequest.size())
        return;
      if (sock->read(kFocusRequest.size() + 1) == kFocusRequest) {
        Logger::instance().debug("MultiProcess: focus request received");
        emit focusRequested();
        sock->write("ok\n");
      }
      sock->disconnectFromServer();
    });
  });
}

MultiProcess::~MultiProcess() {
  if (impl_->locked) {
    impl_->lock_file.unlock();
  }
  if (impl_->focus_server.isListening()) {
    auto path = impl_->focus_server.serverName();
    impl_->focus_server.close();
    QLocalServer::removeServer(path);
  }
}

bool MultiProcess::tryAcquire(int staleLockTimeoutMs) {
  if (impl_->locked)
    return true;

  // Non-blocking probe when the timeout is 0: QLockFile still performs
  // stale-lock detection (dead PID) on the single attempt and returns
  // immediately when a live holder exists. A nonzero timeout waits up to
  // that long for the lock - never use that on the startup path.
  if (!impl_->lock_file.tryLock(staleLockTimeoutMs)) {
    Logger::instance().debug("MultiProcess: another instance holds the lock");
    return false;
  }

  impl_->locked = true;

  // Remove any stale focus socket before starting the server
  auto path = QString::fromStdString(focus_socket_path());
  QLocalServer::removeServer(path);

  if (!impl_->focus_server.listen(path)) {
    Logger::instance().error("MultiProcess: failed to start focus server: " +
                             impl_->focus_server.errorString().toStdString());
    // Even if the server fails, we still hold the lock - proceed
    return true;
  }

  Logger::instance().debug("MultiProcess: lock acquired, focus server started");
  return true;
}

bool MultiProcess::requestFocus() {
  auto path = QString::fromStdString(focus_socket_path());

  QLocalSocket socket;
  socket.connectToServer(path);
  if (!socket.waitForConnected(1000)) {
    Logger::instance().warn("MultiProcess: running instance not reachable");
    return false;
  }

  if (!ipc_detail::send_request(socket, kFocusRequest)) {
    Logger::instance().warn("MultiProcess: focus request not acknowledged");
    return false;
  }

  socket.disconnectFromServer();
  Logger::instance().debug("MultiProcess: focus request sent");
  return true;
}

}  // namespace engine
