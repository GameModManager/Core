#include "plugin_v3/repository.h"

#include <QDateTime>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QUrl>

#include <memory>
#include <vector>

#include <uibase/imodrepositorybridge.h>
#include <uibase/modrepositoryfileinfo.h>

namespace plugin_v3 {

QString repositoryUrl(const RepositoryCall &call, const QString &domain) {
  QString url = QStringLiteral("https://api.nexusmods.com/v1/games/%1/mods/%2")
                    .arg(QString::fromLatin1(QUrl::toPercentEncoding(domain)))
                    .arg(call.mod);
  if (call.request == u"files")
    url += QLatin1String("/files");
  else if (call.request == u"fileInfo")
    url += QStringLiteral("/files/%1").arg(call.file);
  else if (call.request == u"downloadURL")
    url += QStringLiteral("/files/%1/download_link").arg(call.file);
  else if (call.request == u"endorse" || call.request == u"abstain")
    url += QLatin1Char('/') + call.request;
  return url + QLatin1String(".json");
}

QByteArray repositoryBody(const RepositoryCall &call) {
  if (call.request != u"endorse" && call.request != u"abstain")
    return {};
  return QJsonDocument(QJsonObject{{"version", call.version}})
      .toJson(QJsonDocument::Compact);
}

void deliverRepositoryReply(MOBase::IModRepositoryBridge &bridge,
                            const RepositoryCall &call, int status,
                            const QByteArray &body, const QString &error) {
  const auto json = QJsonDocument::fromJson(body);
  if (status < 200 || status >= 300 || json.isNull()) {
    QString message =
        error.isEmpty() ? json.object().value("message").toString() : error;
    if (message.isEmpty())
      message = QStringLiteral("HTTP %1").arg(status);
    emit bridge.requestFailed(call.game, call.mod, call.file, call.user, status,
                              message);
    return;
  }
  const QVariant result = json.toVariant();

  if (call.request == u"description") {
    emit bridge.descriptionAvailable(call.game, call.mod, call.user, result);
  } else if (call.request == u"files") {
    std::vector<std::unique_ptr<MOBase::ModRepositoryFileInfo>> owned;
    QList<MOBase::ModRepositoryFileInfo *> files;
    for (const auto &value : json.object().value("files").toArray()) {
      const QJsonObject f = value.toObject();
      auto info           = std::make_unique<MOBase::ModRepositoryFileInfo>(
          call.game, call.mod, f.value("file_id").toInt());
      info->name         = f.value("name").toString();
      info->fileName     = f.value("file_name").toString();
      info->description  = f.value("description").toString();
      info->version      = MOBase::VersionInfo(f.value("version").toString());
      info->categoryID   = f.value("category_id").toInt();
      info->fileCategory = info->categoryID;
      info->fileSize     = static_cast<size_t>(f.contains("size_in_bytes")
                                                   ? f.value("size_in_bytes").toDouble()
                                                   : f.value("size_kb").toDouble() * 1024);
      info->fileTime     = QDateTime::fromSecsSinceEpoch(
          static_cast<qint64>(f.value("uploaded_timestamp").toDouble()));
      info->repository = QStringLiteral("Nexus");
      files << info.get();
      owned.push_back(std::move(info));
    }
    emit bridge.filesAvailable(call.game, call.mod, call.user, files);
  } else if (call.request == u"fileInfo") {
    emit bridge.fileInfoAvailable(call.game, call.mod, call.file, call.user, result);
  } else if (call.request == u"downloadURL") {
    emit bridge.downloadURLsAvailable(call.game, call.mod, call.file, call.user,
                                      result);
  } else {
    emit bridge.endorsementToggled(call.game, call.mod, call.user, result);
  }
}

}  // namespace plugin_v3
