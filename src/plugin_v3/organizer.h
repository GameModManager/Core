// IOrganizer and the services hanging off it.
#pragma once

#include "plugin_v3/objects.h"

#include <QDir>
#include <QMainWindow>
#include <QTemporaryDir>

#include <uibase/idownloadmanager.h>
#include <uibase/iinstallationmanager.h>
#include <uibase/iinstance.h>
#include <uibase/iinstancemanager.h>
#include <uibase/imodrepositorybridge.h>
#include <uibase/imoinfo.h>

namespace plugin_v3 {

class Downloads : public MOBase::IDownloadManager {
public:
  explicit Downloads(Backend &backend) : backend_(backend) {}
  int startDownloadURLs(const QStringList &urls) override {
    return backend_.startDownload(urls);
  }
  int startDownloadNexusFile(int modID, int fileID) override {
    return backend_.startNexusDownload({}, modID, fileID);
  }
  int startDownloadNexusFileForGame(const QString &game, int modID,
                                    int fileID) override {
    return backend_.startNexusDownload(game, modID, fileID);
  }
  QString downloadPath(int id) override { return backend_.downloadPath(id); }
  bool onDownloadComplete(const std::function<void(int)> &fn) override {
    return completed.connect(fn);
  }
  bool onDownloadPaused(const std::function<void(int)> &fn) override {
    return paused.connect(fn);
  }
  bool onDownloadFailed(const std::function<void(int)> &fn) override {
    return failed.connect(fn);
  }
  bool onDownloadRemoved(const std::function<void(int)> &fn) override {
    return removed.connect(fn);
  }
  Signal<int> completed, paused, failed, removed;

private:
  Backend &backend_;
};

class Bridge : public MOBase::IModRepositoryBridge {
public:
  explicit Bridge(Backend &backend) : backend_(backend) {}
  void requestDescription(QString game, int mod, QVariant user) override {
    backend_.repositoryRequest(*this, "description", game, mod, 0, user, {});
  }
  void requestFiles(QString game, int mod, QVariant user) override {
    backend_.repositoryRequest(*this, "files", game, mod, 0, user, {});
  }
  void requestFileInfo(QString game, int mod, int file, QVariant user) override {
    backend_.repositoryRequest(*this, "fileInfo", game, mod, file, user, {});
  }
  void requestDownloadURL(QString game, int mod, int file, QVariant user) override {
    backend_.repositoryRequest(*this, "downloadURL", game, mod, file, user, {});
  }
  void requestToggleEndorsement(QString game, int mod, QString version, bool endorse,
                                QVariant user) override {
    backend_.repositoryRequest(*this, endorse ? "endorse" : "abstain", game, mod, 0,
                               user, version);
  }

private:
  Backend &backend_;
};

class Instance : public MOBase::IInstance {
public:
  explicit Instance(InstanceData data) : data_(std::move(data)) {}
  QString displayName() const override { return data_.name; }
  QString gameName() const override { return data_.gameName; }
  QString gameDirectory() const override { return data_.gameDirectory; }
  bool isPortable() const override { return data_.portable; }

private:
  InstanceData data_;
};

class Instances : public MOBase::IInstanceManager {
public:
  explicit Instances(const Backend &backend) : backend_(backend) {}
  std::shared_ptr<MOBase::IInstance> currentInstance() const override {
    return std::make_shared<Instance>(backend_.instance());
  }
  std::vector<QDir> globalInstancePaths() const override {
    std::vector<QDir> out;
    for (const auto &i : backend_.globalInstances())
      out.emplace_back(i.path);
    return out;
  }
  std::shared_ptr<const MOBase::IInstance>
  getGlobalInstance(const QString &name) const override {
    for (const auto &i : backend_.globalInstances())
      if (i.name.compare(name, Qt::CaseInsensitive) == 0)
        return std::make_shared<Instance>(i);
    return nullptr;
  }

private:
  const Backend &backend_;
};

// Given to installer plugins.
class Installation : public MOBase::IInstallationManager {
public:
  explicit Installation(Backend &backend) : backend_(backend) {}
  QStringList getSupportedExtensions() const override {
    return backend_.archiveExtensions();
  }
  QString extractFile(std::shared_ptr<const MOBase::FileTreeEntry> entry,
                      bool silent) override;
  QStringList extractFiles(
      const std::vector<std::shared_ptr<const MOBase::FileTreeEntry>> &entries,
      bool silent) override;
  QString createFile(std::shared_ptr<const MOBase::FileTreeEntry> entry) override;
  MOBase::IPluginInstaller::EInstallResult
  installArchive(MOBase::GuessedValue<QString> &name, const QString &archive,
                 int modID) override;
  // Files made by createFile(), by entry, so they follow one that is moved.
  const QHash<const MOBase::FileTreeEntry *, QString> &createdFiles() const {
    return created_;
  }
  void forgetCreatedFiles() {
    created_.clear();
    entries_.clear();
  }
  // A nested install takes over and then gives back the outer installer's files.
  struct CreatedFiles {
    QHash<const MOBase::FileTreeEntry *, QString> paths;
    std::vector<std::shared_ptr<const MOBase::FileTreeEntry>> entries;
  };
  CreatedFiles takeCreatedFiles() {
    return {std::exchange(created_, {}), std::exchange(entries_, {})};
  }
  void restoreCreatedFiles(CreatedFiles files) {
    created_ = std::move(files.paths);
    entries_ = std::move(files.entries);
  }

private:
  Backend &backend_;
  QHash<const MOBase::FileTreeEntry *, QString> created_;
  std::vector<std::shared_ptr<const MOBase::FileTreeEntry>> entries_;  // keys alive
  std::unique_ptr<QTemporaryDir> temp_;
  int createdCount_ = 0;  // never reused, so nested installs cannot collide
};

class Organizer : public MOBase::IOrganizer {
public:
  explicit Organizer(Backend &backend);

  Backend &backend;
  Store store;
  mutable Mods mods;
  mutable Plugins plugins;
  mutable Executables executables;
  mutable Instances instances;
  mutable Downloads downloads;
  mutable GameFeatures features;

  // Filled by the host.
  std::map<QString, MOBase::IPluginGame *> games;  // by gameName()
  std::map<QString, MOBase::IPlugin *> loaded;     // by name()
  QString currentGameName;

  bool enabled(const MOBase::IPlugin &plugin) const;
  void setEnabled(MOBase::IPlugin &plugin, bool enabled);

  // Raised by GMM. onAboutToRun handlers can veto with false.
  bool aboutToRun(const QString &binary, const QDir &cwd, const QString &args) const;
  void finishedRun(const QString &binary, unsigned int exitCode) const {
    finished_(binary, exitCode);
  }
  void userInterfaceInitialized(QMainWindow *window);
  void refreshed();
  void profileCreated(const QString &name);
  void profileRenamed(const QString &from, const QString &to);
  void profileRemoved(const QString &name) { profileRemoved_(name); }
  void profileChanged(const QString &from, const QString &to);

  MOBase::IModRepositoryBridge *createNexusBridge() const override;
  QString instanceName() const override { return backend.instance().name; }
  QString profileName() const override { return backend.currentProfile(); }
  QString profilePath() const override { return profile()->absolutePath(); }
  QString downloadsPath() const override { return backend.paths().downloads; }
  QString overwritePath() const override { return backend.paths().overwrite; }
  QString basePath() const override { return backend.paths().base; }
  QString modsPath() const override { return backend.paths().mods; }
  MOBase::VersionInfo appVersion() const override {
    return MOBase::VersionInfo(backend.appVersion());
  }
  MOBase::Version version() const override;
  MOBase::IModInterface *createMod(MOBase::GuessedValue<QString> &name) override;
  MOBase::IPluginGame *getGame(const QString &name) const override;
  void modDataChanged(MOBase::IModInterface *) override { refresh(true); }
  bool isPluginEnabled(MOBase::IPlugin *plugin) const override {
    return plugin && enabled(*plugin);
  }
  bool isPluginEnabled(const QString &name) const override;
  QVariant pluginSetting(const QString &plugin, const QString &key) const override;
  void setPluginSetting(const QString &plugin, const QString &key,
                        const QVariant &value) override;
  QVariant persistent(const QString &plugin, const QString &key,
                      const QVariant &fallback) const override {
    return store.value("persistent/" + plugin + "/" + key, fallback);
  }
  void setPersistent(const QString &plugin, const QString &key, const QVariant &value,
                     bool sync) override {
    store.set("persistent/" + plugin + "/" + key, value, sync);
  }
  QString pluginDataPath() const override { return backend.paths().pluginData; }
  MOBase::IModInterface *installMod(const QString &file,
                                    const QString &suggestion) override;

  // The game's Data folder as the game will see it.
  QString resolvePath(const QString &file) const override;
  QStringList listDirectories(const QString &directory) const override;
  QStringList
  findFiles(const QString &path,
            const std::function<bool(const QString &)> &filter) const override;
  QStringList findFiles(const QString &path,
                        const QStringList &filters) const override;
  QStringList getFileOrigins(const QString &file) const override;
  QList<FileInfo>
  findFileInfos(const QString &path,
                const std::function<bool(const FileInfo &)> &filter) const override;
  std::shared_ptr<const MOBase::IFileTree> virtualFileTree() const override;

  MOBase::IInstanceManager *instanceManager() const override { return &instances; }
  MOBase::IDownloadManager *downloadManager() const override { return &downloads; }
  MOBase::IPluginList *pluginList() const override { return &plugins; }
  MOBase::IModList *modList() const override { return &mods; }
  MOBase::IExecutablesList *executablesList() const override { return &executables; }
  std::shared_ptr<MOBase::IProfile> profile() const override;
  QStringList profileNames() const override;
  std::shared_ptr<const MOBase::IProfile>
  getProfile(const QString &name) const override;
  MOBase::IGameFeatures *gameFeatures() const override { return &features; }

  HANDLE startApplication(const QString &executable, const QStringList &args,
                          const QString &cwd, const QString &profile,
                          const QString &forcedCustomOverwrite,
                          bool ignoreCustomOverwrite) override;
  bool waitForApplication(HANDLE handle, bool refresh,
                          LPDWORD exitCode) const override;
  void refresh(bool saveChanges) override;
  const MOBase::IPluginGame *managedGame() const override {
    return getGame(currentGameName);
  }

  bool onAboutToRun(const std::function<bool(const QString &)> &fn) override;
  bool onAboutToRun(const std::function<bool(const QString &, const QDir &,
                                             const QString &)> &fn) override;
  bool onFinishedRun(
      const std::function<void(const QString &, unsigned int)> &fn) override {
    return finished_.connect(fn);
  }
  bool onUserInterfaceInitialized(
      const std::function<void(QMainWindow *)> &fn) override;
  bool onNextRefresh(const std::function<void()> &fn, bool immediate) override;
  bool onProfileCreated(
      const std::function<void(MOBase::IProfile *)> &fn) override {
    return profileCreated_.connect(fn);
  }
  bool onProfileRenamed(const std::function<void(MOBase::IProfile *, const QString &,
                                                 const QString &)> &fn) override {
    return profileRenamed_.connect(fn);
  }
  bool onProfileRemoved(const std::function<void(const QString &)> &fn) override {
    return profileRemoved_.connect(fn);
  }
  bool onProfileChanged(const std::function<void(MOBase::IProfile *,
                                                 MOBase::IProfile *)> &fn) override {
    return profileChanged_.connect(fn);
  }
  bool onPluginSettingChanged(
      const std::function<void(const QString &, const QString &, const QVariant &,
                               const QVariant &)> &fn) override {
    return settingChanged_.connect(fn);
  }
  bool onPluginEnabled(
      const std::function<void(const MOBase::IPlugin *)> &fn) override {
    return pluginEnabled_.connect(fn);
  }
  bool onPluginDisabled(
      const std::function<void(const MOBase::IPlugin *)> &fn) override {
    return pluginDisabled_.connect(fn);
  }
  bool onPluginEnabled(const QString &name,
                       const std::function<void()> &fn) override;
  bool onPluginDisabled(const QString &name,
                        const std::function<void()> &fn) override;

private:
  std::shared_ptr<Profile> makeProfile(const QString &name) const;
  // Folders that make up the game's Data folder, lowest priority first, with
  // the origin name of each.
  QList<QPair<QString, QString>> layers() const;

  QMainWindow *window_ = nullptr;
  std::vector<std::function<bool(const QString &, const QDir &, const QString &)>>
      aboutToRun_;
  Signal<const QString &, unsigned int> finished_;
  Signal<QMainWindow *> uiReady_;
  std::vector<std::function<void()>> nextRefresh_;
  Signal<MOBase::IProfile *> profileCreated_;
  Signal<MOBase::IProfile *, const QString &, const QString &> profileRenamed_;
  Signal<const QString &> profileRemoved_;
  Signal<MOBase::IProfile *, MOBase::IProfile *> profileChanged_;
  Signal<const QString &, const QString &, const QVariant &, const QVariant &>
      settingChanged_;
  Signal<const MOBase::IPlugin *> pluginEnabled_, pluginDisabled_;
};

}  // namespace plugin_v3
