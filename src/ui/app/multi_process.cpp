#include "ui/app/multi_process.h"
#include "engine/log/logger.h"
#include "platform/platform.h"

#include <QCryptographicHash>
#include <QDeadlineTimer>
#include <QDir>
#include <QLocalServer>
#include <QLocalSocket>
#include <QLockFile>
#include <QPointer>
#include <QStandardPaths>

namespace engine {
namespace {

// Both GUI endpoints use the same profile directory and singleton lock.
MultiProcess *instance_owner = nullptr;
const QByteArray kFocusRequest("focus\n");

}  // namespace

namespace desktop_ipc {

static const IpcPaths &paths() {
  static const auto resolved = [] {
    const auto runtime = QStandardPaths::writableLocation(QStandardPaths::RuntimeLocation);
    const auto local = QStandardPaths::writableLocation(QStandardPaths::AppLocalDataLocation);
    const auto profile = runtime.isEmpty() ? local : runtime;
    const auto id = QCryptographicHash::hash(profile.toUtf8(), QCryptographicHash::Sha256);
    auto result = resolve_ipc_paths(
        runtime.toStdU16String(), QDir::homePath().toStdU16String(),
        local.toStdU16String(), id.toHex().toStdString());
    if (result.directory.empty())
      Logger::instance().error("Cannot resolve a private GMM IPC directory");
    return result;
  }();
  return resolved;
}

static QString directory() {
  return QString::fromStdU16String(paths().directory.u16string());
}

QString url_socket_path() {
  return QString::fromStdU16String(paths().url.u16string());
}

static QString focus_socket_path() {
  return QString::fromStdU16String(paths().focus.u16string());
}

static bool listen(QLocalServer &server, const QString &path, const QLockFile &lock) {
  if (!lock.isLocked() || path.isEmpty())
    return false;
  const auto action = ipc_listen_action(path.toStdU16String());
  if (action == IpcListenAction::Reject)
    return false;
  if (action != IpcListenAction::Listen) {
    QLocalSocket probe;
    probe.connectToServer(path);
    if (probe.waitForConnected(500))
      return false;
    // Only reclaim a stale socket owned by this user after a definite refusal.
    if (action == IpcListenAction::ProbeAndReclaim &&
        (probe.error() != QLocalSocket::ConnectionRefusedError ||
         !QLocalServer::removeServer(path)))
      return false;
    if (action == IpcListenAction::ProbeAndRestrict)
      server.setSocketOptions(QLocalServer::UserAccessOption);
  }
  return server.listen(path);
}

}  // namespace desktop_ipc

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
  QLockFile lock_file{desktop_ipc::directory() + "/gmm.lock"};
  QLocalServer focus_server;
  QPointer<QLocalServer> url_server;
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
  if (instance_owner == this) {
    instance_owner = nullptr;
    if (impl_->url_server)
      impl_->url_server->close();
  }
  impl_->focus_server.close();
  // QLockFile releases the lock after the listener has closed.
}

bool MultiProcess::tryAcquire(int staleLockTimeoutMs) {
  if (impl_->lock_file.isLocked())
    return true;

  if (desktop_ipc::directory().isEmpty())
    return false;

  // Non-blocking probe when the timeout is 0: QLockFile still performs
  // stale-lock detection (dead PID) on the single attempt and returns
  // immediately when a live holder exists. A nonzero timeout waits up to
  // that long for the lock - never use that on the startup path.
  if (!impl_->lock_file.tryLock(staleLockTimeoutMs)) {
    if (hasLockError())
      Logger::instance().error("MultiProcess: cannot access the instance lock");
    else
      Logger::instance().debug("MultiProcess: another instance holds the lock");
    return false;
  }

  instance_owner = this;

  if (!desktop_ipc::listen(impl_->focus_server, desktop_ipc::focus_socket_path(),
                           impl_->lock_file)) {
    Logger::instance().error("MultiProcess: failed to start focus server: " +
                             impl_->focus_server.errorString().toStdString());
    // Even if the server fails, we still hold the lock - proceed
    return true;
  }

  Logger::instance().debug("MultiProcess: lock acquired, focus server started");
  return true;
}

bool MultiProcess::listenForUrls(QLocalServer &server) {
  if (!instance_owner)
    return false;
  auto &owner = *instance_owner->impl_;
  if (owner.url_server && owner.url_server->isListening())
    return owner.url_server == &server && owner.lock_file.isLocked();
  if (!desktop_ipc::listen(server, desktop_ipc::url_socket_path(), owner.lock_file))
    return false;
  owner.url_server = &server;
  return true;
}

bool MultiProcess::hasLockError() const {
  const auto error = impl_->lock_file.error();
  return desktop_ipc::directory().isEmpty() ||
         (error != QLockFile::NoError && error != QLockFile::LockFailedError);
}

bool MultiProcess::requestFocus() {
  const auto path = desktop_ipc::focus_socket_path();
  if (path.isEmpty())
    return false;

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
