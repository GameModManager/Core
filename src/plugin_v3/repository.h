#pragma once

#include <QByteArray>
#include <QString>
#include <QVariant>

namespace MOBase {
class IModRepositoryBridge;
}

namespace plugin_v3 {

// One IModRepositoryBridge request against the Nexus v1 API. `request` is
// "description", "files", "fileInfo", "downloadURL", "endorse" or "abstain".
struct RepositoryCall {
  QString request;
  QString game;  // as the plugin named it, echoed back in the signals
  int mod  = 0;
  int file = 0;
  QVariant user;
  QString version;  // endorsements only
};

QString repositoryUrl(const RepositoryCall &call, const QString &domain);
QByteArray repositoryBody(const RepositoryCall &call);  // empty = GET

// Emits the bridge signal that answers `call`. `error` is for failures that
// never got an HTTP status.
void deliverRepositoryReply(MOBase::IModRepositoryBridge &bridge,
                            const RepositoryCall &call, int status,
                            const QByteArray &body, const QString &error = {});

}  // namespace plugin_v3
