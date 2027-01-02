// What the v3 host needs from GMM. The app implements this; the MO2
// interfaces (IOrganizer, IModList, ...) are built on top of it, so they can be
// tested without the app. Main thread only.
#pragma once

#include <QColor>
#include <QList>
#include <QPair>
#include <QString>
#include <QStringList>
#include <QVariant>

namespace MOBase {
class IModRepositoryBridge;
}

namespace plugin_v3 {

struct ModData {
  QString id;  // folder name
  QString displayName;
  QString path;
  QString comments, notes, gameName, repository, url, author, uploader, uploaderUrl;
  QString installationFile, version, newestVersion, ignoredVersion;
  QStringList categories;
  QList<QPair<int, int>> installedFiles;  // Nexus mod id, file id
  QColor color;
  int row             = -1;  // in the mod list's model
  int primaryCategory = -1;
  int nexusId         = 0;
  int endorsed        = 2;  // MOBase::EndorsedState
  int tracked         = 2;  // MOBase::TrackedState
  bool enabled = false, essential = false, separator = false, backup = false,
       overwrite = false, foreign = false, converted = false, validated = false;
};

enum class ModField {
  Version,
  NewestVersion,
  InstallationFile,
  Endorsed,
  NexusId,
  GameName,
  Url,
  Categories
};

struct PluginData {
  QString name, origin, author, description;
  QStringList masters;
  bool active = false, missing = false;
  bool masterFlagged = false, mediumFlagged = false, lightFlagged = false,
       blueprintFlagged = false, noRecords = false, masterExtension = false,
       lightExtension = false;
  int priority = -1, loadOrder = -1, formVersion = 0;
  float headerVersion = 0;
};

struct ProfileData {
  QString name, path;
  bool localSaves = false, localSettings = false;
  bool invalidationSupported = false, invalidationActive = false;
};

struct ExecutableData {
  QString title, binary, arguments, steamAppId, workingDirectory;
  bool toolbar = false, ownIcon = false, minimizeToTray = false, hidden = false;
};

struct InstanceData {
  QString name, gameName, gameDirectory, dataDirectory, path;
  bool portable = false;
};

struct Paths {
  QString base, mods, downloads, overwrite;
  QString pluginData;    // folder for plugins' own files
  QString settingsFile;  // ini holding plugin settings and persistent values
};

struct LaunchRequest {
  QString executable;  // a path, or the title of a configured executable
  QStringList arguments;
  QString workingDirectory, profile, forcedOverwrite;
  bool ignoreOverwrite = false;
};

class Backend {
public:
  virtual ~Backend() = default;

  virtual QString appVersion() const                  = 0;
  virtual InstanceData instance() const               = 0;
  virtual QList<InstanceData> globalInstances() const = 0;
  virtual Paths paths() const                         = 0;

  virtual QString currentProfile() const       = 0;
  virtual QList<ProfileData> profiles() const  = 0;

  // In priority order, lowest first. Empty profile = the current one.
  virtual QList<ModData> mods(const QString &profile = {}) const = 0;
  virtual bool setModActive(const QString &id, bool active)      = 0;
  virtual bool setModPriority(const QString &id, int priority)   = 0;
  virtual QString createMod(const QString &name)                 = 0;  // id or empty
  virtual bool removeMod(const QString &id)                      = 0;
  virtual bool renameMod(const QString &id, const QString &name) = 0;
  virtual bool setModField(const QString &id, ModField field, const QVariant &value) = 0;
  // Runs the normal install flow; returns the new mod's id or empty.
  virtual QString installMod(const QString &archive, const QString &nameSuggestion) = 0;

  virtual QList<PluginData> plugins() const                           = 0;
  virtual bool setPluginActive(const QString &name, bool active)      = 0;
  virtual bool setPluginPriority(const QString &name, int priority)   = 0;
  virtual void setLoadOrder(const QStringList &names)                 = 0;

  virtual int startDownload(const QStringList &urls)                             = 0;
  virtual int startNexusDownload(const QString &game, int modId, int fileId)     = 0;
  virtual QString downloadPath(int id) const                                     = 0;

  virtual QList<ExecutableData> executables() const = 0;
  // Returns a process id, or -1.
  virtual qint64 startApplication(const LaunchRequest &request) = 0;
  virtual bool waitForApplication(qint64 pid, bool refresh, quint32 *exitCode) = 0;
  virtual void refresh(bool saveChanges) = 0;

  // Nexus requests; answer by emitting the bridge's signals.
  virtual void repositoryRequest(MOBase::IModRepositoryBridge &bridge,
                                 const QString &request, const QString &game, int modId,
                                 int fileId, const QVariant &userData,
                                 const QVariant &argument) = 0;

  // Files of the archive being installed (for installer plugins).
  virtual QStringList archiveExtensions() const                  = 0;
  virtual QString extractFromArchive(const QString &pathInArchive) = 0;  // host path
};

}  // namespace plugin_v3
