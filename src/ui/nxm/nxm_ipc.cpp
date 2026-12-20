#include "ui/nxm/nxm_ipc.h"
#include "ui/app/multi_process.h"
#include "engine/log/logger.h"

#include <QLocalServer>
#include <QLocalSocket>
#include <QByteArray>

#include <memory>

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
        // Acknowledge receipt before a handler can enter a modal dialog.
        // Never log a link, including nested percent-encoded credentials.
        if (sock->state() == QLocalSocket::ConnectedState) {
          sock->write("ok\n");
          sock->flush();
        }
        QMetaObject::invokeMethod(this, [this, url]() {
          emit urlReceived(url);
          emit nxmUrlReceived(url);
        }, Qt::QueuedConnection);
      }
    };
    connect(sock, &QLocalSocket::readyRead, this, [sock, buffer, handle_line]() {
      buffer->append(sock->readAll());
      qsizetype nl;
      while ((nl = buffer->indexOf('\n')) >= 0) {
        const auto line = buffer->left(nl);
        buffer->remove(0, nl + 1);
        handle_line(line);
      }
    });
    // A sender that closes without a trailing newline (older GMM versions)
    // still delivers: whatever is left is the final line.
    connect(sock, &QLocalSocket::disconnected, this, [sock, buffer, handle_line]() {
      QByteArray tail;
      tail.swap(*buffer);
      if (!tail.isEmpty())
        handle_line(tail);
      sock->deleteLater();
    });
  });
}

NxmIpcServer::~NxmIpcServer() {
  stopListening();
  delete impl_;
}

bool NxmIpcServer::startListening() {
  if (!desktop_ipc::listen(impl_->server, desktop_ipc::url_socket_path())) {
    Logger::instance().warn("Failed to start IPC server (socket in use?): " +
                            impl_->server.errorString().toStdString());
    return false;
  }

  return true;
}

void NxmIpcServer::stopListening() {
  if (impl_->server.isListening()) {
    impl_->server.close();
    Logger::instance().debug("IPC server stopped");
  }
}

bool NxmIpcServer::isListening() const {
  return impl_->server.isListening();
}

// -- Client --

bool send_url_to_running_instance(const QString &url) {
  const auto path = desktop_ipc::url_socket_path();
  if (path.isEmpty() || url.contains('\n') || url.contains('\r'))
    return false;

  QLocalSocket socket;
  socket.connectToServer(path);
  if (!socket.waitForConnected(200)) {
    Logger::instance().warn("No running GMM instance found (IPC connect failed)");
    return false;
  }

  if (!ipc_detail::send_request(socket, url.toUtf8() + "\n")) {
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
