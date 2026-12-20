#include "ui/nxm/nxm_ipc.h"
#include "engine/log/logger.h"
#include "engine/network/network_manager.h"
#include "platform/platform.h"

#include <QLocalServer>
#include <QLocalSocket>
#include <QDir>
#include <QCoreApplication>
#include <QStandardPaths>
#include <QByteArray>

#include <filesystem>
#include <memory>

namespace {

// AF_UNIX sun_path is 108 bytes including the NUL; stay clear of it.
constexpr int kMaxSocketPath = 100;

std::string socket_path() {
  // The per-user runtime directory ($XDG_RUNTIME_DIR: short, private to the
  // user, cleaned at logout so it cannot hold a stale socket across boots) is
  // the right home for a socket. Fall back to the data dir when there is none
  // or the path would not fit in sun_path (a long home directory made listen()
  // fail with a bare "socket in use").
  const QString runtime = QStandardPaths::writableLocation(QStandardPaths::RuntimeLocation);
  if (!runtime.isEmpty()) {
    const std::string candidate = runtime.toStdString() + "/gmm.sock";
    if (static_cast<int>(candidate.size()) < kMaxSocketPath)
      return candidate;
  }
  std::string base = engine::safe_home_dir().string() + "/.local/share/GameModManager";
  std::error_code ec;
  std::filesystem::create_directories(base, ec);
  return base + "/gmm.sock";
}

}  // namespace

namespace engine {

// -- Server --

class NxmIpcServer::Impl {
public:
  QLocalServer server;
};

NxmIpcServer::NxmIpcServer(QObject *parent) : QObject(parent), impl_(new Impl) {
  connect(&impl_->server, &QLocalServer::newConnection, this, [this]() {
    auto *sock = impl_->server.nextPendingConnection();
    if (!sock)
      return;
    // Stream sockets have no message boundaries: a long URL (Nexus collection
    // links) can arrive in several reads. Lines are the frame; each complete
    // line is one URL and is acknowledged so the sender knows it was taken.
    auto buffer = std::make_shared<QByteArray>();
    auto handle_line = [this, sock](const QByteArray &line) {
      auto url = QString::fromUtf8(line).trimmed();
      if (!url.isEmpty()) {
        // The nxm:// key= token is in this URL. Redact it before logging.
        //
        // argv exposure is inherent to the URL-handler pattern: the desktop
        // entry launches us as `Exec=... --handle-nxm %u`, so any local user
        // can read the token from /proc/<pid>/cmdline for the life of the
        // process. MO2 has the identical exposure and there is no fix short of
        // redesigning the protocol handler. What is ours to remove is the
        // persistent copy on disk - which is why every log of this URL is
        // redacted rather than written whole.
        Logger::instance().debug(
            "[NXM-IPC] Received URL: " +
            engine::network::redaction::redact_url(url.toStdString()));
        emit urlReceived(url);
        emit nxmUrlReceived(url);
        sock->write("ok\n");
      }
    };
    connect(sock, &QLocalSocket::readyRead, this, [sock, buffer, handle_line]() {
      buffer->append(sock->readAll());
      qsizetype nl;
      while ((nl = buffer->indexOf('\n')) >= 0) {
        handle_line(buffer->left(nl));
        buffer->remove(0, nl + 1);
      }
    });
    // A sender that closes without a trailing newline (older GMM versions)
    // still delivers: whatever is left is the final line.
    connect(sock, &QLocalSocket::disconnected, this, [sock, buffer, handle_line]() {
      if (!buffer->trimmed().isEmpty())
        handle_line(*buffer);
      buffer->clear();
      sock->deleteLater();
    });
  });
}

NxmIpcServer::~NxmIpcServer() {
  stopListening();
  delete impl_;
}

bool NxmIpcServer::startListening() {
  auto path = QString::fromStdString(socket_path());

  // Remove stale socket if no one is listening
  QLocalSocket probe;
  probe.connectToServer(path);
  if (probe.waitForConnected(500)) {
    // Another instance is already listening
    probe.disconnectFromServer();
    Logger::instance().warn(
        "Another GMM instance is already running (IPC socket in use)");
    return false;
  }

  // No live listener, but a crashed session may have left a stale socket
  // file behind. QLocalServer::listen() will NOT remove it on Unix, so we
  // must do so explicitly (Qt docs: a crashed server leaves listen() failing
  // with AddressInUseError until the file is removed). Safe because the
  // single-instance guard guarantees we hold the lock.
  QLocalServer::removeServer(path);

  if (!impl_->server.listen(path)) {
    Logger::instance().warn("Failed to start IPC server (socket in use?): " +
                            impl_->server.errorString().toStdString());
    return false;
  }

  return true;
}

void NxmIpcServer::stopListening() {
  if (impl_->server.isListening()) {
    auto path = impl_->server.serverName();
    impl_->server.close();
    QLocalServer::removeServer(path);
    Logger::instance().debug("IPC server stopped");
  }
}

bool NxmIpcServer::isListening() const {
  return impl_->server.isListening();
}

// -- Client --

bool send_url_to_running_instance(const QString &url) {
  auto path = QString::fromStdString(socket_path());

  QLocalSocket socket;
  socket.connectToServer(path);
  if (!socket.waitForConnected(200)) {
    Logger::instance().warn("No running GMM instance found (IPC connect failed)");
    return false;
  }

  socket.write(url.toUtf8() + "\n");
  if (!socket.waitForBytesWritten(1000))
    return false;
  // Wait for the server's "ok": exiting right after the write let a slow
  // instance see the connection drop before it had read the URL. An older
  // server never acks and just closes; that also counts as delivered.
  if (!socket.waitForReadyRead(3000) &&
      socket.state() == QLocalSocket::ConnectedState) {
    Logger::instance().warn("Running GMM instance did not acknowledge the URL");
    return false;
  }
  socket.disconnectFromServer();
  return true;
}

bool send_nxm_to_running_instance(const QString &url) {
  return send_url_to_running_instance(url);
}

}  // namespace engine
