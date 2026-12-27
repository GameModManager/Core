// MO2's interfaces, each over the Backend. One of each per host.
#pragma once

#include "plugin_v3/backend.h"
#include "plugin_v3/signal.h"

#include <QMap>
#include <QSettings>

#include <uibase/executableinfo.h>
#include <uibase/game_features/igamefeatures.h>
#include <uibase/iexecutable.h>
#include <uibase/iexecutableslist.h>
#include <uibase/imodinterface.h>
#include <uibase/imodlist.h>
#include <uibase/iplugin.h>
#include <uibase/iplugingame.h>
#include <uibase/ipluginlist.h>
#include <uibase/iprofile.h>
#include <uibase/versioninfo.h>

#include <map>
#include <memory>
#include <optional>

namespace plugin_v3 {

// Plugin settings, persistent values and per-mod plugin settings.
class Store {
public:
  explicit Store(const Backend &backend) : backend_(backend) {}
  QVariant value(const QString &key, const QVariant &fallback = {}) const;
  void set(const QString &key, const QVariant &value, bool sync = true);
  std::map<QString, QVariant> group(const QString &prefix) const;
  void remove(const QString &prefix);

private:
  QSettings &settings() const;
  const Backend &backend_;
  mutable std::unique_ptr<QSettings> settings_;
};

class Mods;

class Mod : public MOBase::IModInterface {
public:
  Mod(Mods &mods, QString id) : mods_(mods), id_(std::move(id)) {}
  const QString &id() const { return id_; }
  void rename(const QString &id) { id_ = id; }

  QString name() const override { return id_; }
  QString absolutePath() const override { return data().path; }
  QString comments() const override { return data().comments; }
  QString notes() const override { return data().notes; }
  QString gameName() const override { return data().gameName; }
  QString repository() const override { return data().repository; }
  int nexusId() const override { return data().nexusId; }
  MOBase::VersionInfo version() const override { return parse(data().version); }
  MOBase::VersionInfo newestVersion() const override {
    return parse(data().newestVersion);
  }
  MOBase::VersionInfo ignoredVersion() const override {
    return parse(data().ignoredVersion);
  }
  QString installationFile() const override { return data().installationFile; }
  std::set<std::pair<int, int>> installedFiles() const override;
  bool converted() const override { return data().converted; }
  bool validated() const override { return data().validated; }
  QColor color() const override { return data().color; }
  QString url() const override { return data().url; }
  int primaryCategory() const override { return data().primaryCategory; }
  QStringList categories() const override { return data().categories; }
  QString author() const override { return data().author; }
  QString uploader() const override { return data().uploader; }
  QString uploaderUrl() const override { return data().uploaderUrl; }
  MOBase::TrackedState trackedState() const override {
    return static_cast<MOBase::TrackedState>(data().tracked);
  }
  MOBase::EndorsedState endorsedState() const override {
    return static_cast<MOBase::EndorsedState>(data().endorsed);
  }
  std::shared_ptr<const MOBase::IFileTree> fileTree() const override;
  bool isOverwrite() const override { return data().overwrite; }
  bool isBackup() const override { return data().backup; }
  bool isSeparator() const override { return data().separator; }
  bool isForeign() const override { return data().foreign; }

  void setVersion(const MOBase::VersionInfo &v) override {
    set(ModField::Version, v.canonicalString());
  }
  void setInstallationFile(const QString &file) override {
    set(ModField::InstallationFile, file);
  }
  void setNewestVersion(const MOBase::VersionInfo &v) override {
    set(ModField::NewestVersion, v.canonicalString());
  }
  void setIsEndorsed(bool endorsed) override {
    set(ModField::Endorsed, endorsed ? 1 : 0);
  }
  void setNexusID(int id) override { set(ModField::NexusId, id); }
  void addNexusCategory(int category) override;
  void addCategory(const QString &category) override;
  bool removeCategory(const QString &category) override;
  void setGameName(const QString &game) override { set(ModField::GameName, game); }
  void setUrl(const QString &url) override { set(ModField::Url, url); }

  QVariant pluginSetting(const QString &plugin, const QString &key,
                         const QVariant &fallback) const override;
  std::map<QString, QVariant> pluginSettings(const QString &plugin) const override;
  bool setPluginSetting(const QString &plugin, const QString &key,
                        const QVariant &value) override;
  std::map<QString, QVariant> clearPluginSettings(const QString &plugin) override;

private:
  static MOBase::VersionInfo parse(const QString &v) {
    return v.isEmpty() ? MOBase::VersionInfo() : MOBase::VersionInfo(v);
  }
  ModData data() const;
  void set(ModField field, const QVariant &value);
  QString settingsKey(const QString &plugin) const {
    return "mods/" + id_ + "/" + plugin + "/";
  }

  Mods &mods_;
  QString id_;
};

class Mods : public MOBase::IModList {
public:
  Mods(Backend &backend, Store &store) : backend_(backend), store_(store) {}
  Backend &backend() const { return backend_; }
  Store &store() const { return store_; }
  std::optional<ModData> find(const QString &id) const;
  Mod *mod(const QString &id);  // nullptr if there is no such mod

  QString displayName(const QString &id) const override;
  QStringList allMods() const override;
  QStringList allModsByProfilePriority(MOBase::IProfile *profile) const override;
  MOBase::IModInterface *getMod(const QString &name) const override;
  bool removeMod(MOBase::IModInterface *mod) override;
  MOBase::IModInterface *renameMod(MOBase::IModInterface *mod,
                                   const QString &name) override;
  ModStates state(const QString &name) const override;
  bool setActive(const QString &name, bool active) override;
  int setActive(const QStringList &names, bool active) override;
  int priority(const QString &name) const override;
  bool setPriority(const QString &name, int priority) override;
  bool onModInstalled(
      const std::function<void(MOBase::IModInterface *)> &fn) override {
    return installed.connect(fn);
  }
  bool onModRemoved(const std::function<void(const QString &)> &fn) override {
    return removed.connect(fn);
  }
  bool onModStateChanged(
      const std::function<void(const std::map<QString, ModStates> &)> &fn) override {
    return stateChanged.connect(fn);
  }
  bool onModMoved(
      const std::function<void(const QString &, int, int)> &fn) override {
    return moved.connect(fn);
  }

  // Raised by GMM, whoever made the change.
  Signal<MOBase::IModInterface *> installed;
  Signal<const QString &> removed;
  Signal<const std::map<QString, ModStates> &> stateChanged;
  Signal<const QString &, int, int> moved;

private:
  Backend &backend_;
  Store &store_;
  std::map<QString, std::unique_ptr<Mod>> mods_;  // never erased: plugins hold them
};

class Plugins : public MOBase::IPluginList {
public:
  explicit Plugins(Backend &backend) : backend_(backend) {}
  QStringList pluginNames() const override;
  PluginStates state(const QString &name) const override;
  void setState(const QString &name, PluginStates state) override {
    backend_.setPluginActive(name, state == STATE_ACTIVE);
  }
  int priority(const QString &name) const override { return get(name).priority; }
  bool setPriority(const QString &name, int priority) override {
    return backend_.setPluginPriority(name, priority);
  }
  int loadOrder(const QString &name) const override { return get(name).loadOrder; }
  void setLoadOrder(const QStringList &names) override {
    backend_.setLoadOrder(names);
  }
  bool isMaster(const QString &name) const override {
    const auto p = get(name);
    return p.masterFlagged || p.masterExtension;
  }
  QStringList masters(const QString &name) const override { return get(name).masters; }
  QString origin(const QString &name) const override { return get(name).origin; }
  bool hasMasterExtension(const QString &n) const override {
    return get(n).masterExtension;
  }
  bool hasLightExtension(const QString &n) const override {
    return get(n).lightExtension;
  }
  bool isMasterFlagged(const QString &n) const override { return get(n).masterFlagged; }
  bool isMediumFlagged(const QString &n) const override { return get(n).mediumFlagged; }
  bool isLightFlagged(const QString &n) const override { return get(n).lightFlagged; }
  bool isBlueprintFlagged(const QString &n) const override {
    return get(n).blueprintFlagged;
  }
  bool hasNoRecords(const QString &n) const override { return get(n).noRecords; }
  int formVersion(const QString &n) const override { return get(n).formVersion; }
  float headerVersion(const QString &n) const override { return get(n).headerVersion; }
  QString author(const QString &n) const override { return get(n).author; }
  QString description(const QString &n) const override { return get(n).description; }
  bool onRefreshed(const std::function<void()> &fn) override {
    return refreshed.connect(fn);
  }
  bool onPluginMoved(
      const std::function<void(const QString &, int, int)> &fn) override {
    return moved.connect(fn);
  }
  bool onPluginStateChanged(
      const std::function<void(const std::map<QString, PluginStates> &)> &fn) override {
    return stateChanged.connect(fn);
  }

  Signal<> refreshed;
  Signal<const QString &, int, int> moved;
  Signal<const std::map<QString, PluginStates> &> stateChanged;

private:
  PluginData get(const QString &name) const;  // defaults if unknown
  Backend &backend_;
};

class Profile : public MOBase::IProfile {
public:
  Profile(const Backend &backend, QString name)
      : backend_(backend), name_(std::move(name)) {}
  QString name() const override { return name_; }
  QString absolutePath() const override { return data().path; }
  bool localSavesEnabled() const override { return data().localSaves; }
  bool localSettingsEnabled() const override { return data().localSettings; }
  bool invalidationActive(bool *supported) const override {
    const auto d = data();
    if (supported)
      *supported = d.invalidationSupported;
    return d.invalidationActive;
  }
  QString absoluteIniFilePath(QString ini) const override;

  // The game's documents folder, for profiles without local ini files.
  std::function<QString()> gameDocuments;

private:
  ProfileData data() const;
  const Backend &backend_;
  QString name_;
};

class Executable : public MOBase::IExecutable {
public:
  explicit Executable(const ExecutableData &d)
      : title_(d.title), arguments_(d.arguments), steam_(d.steamAppId),
        cwd_(d.workingDirectory), binary_(d.binary), data_(d) {}
  const QString &title() const override { return title_; }
  const QFileInfo &binaryInfo() const override { return binary_; }
  const QString &arguments() const override { return arguments_; }
  const QString &steamAppID() const override { return steam_; }
  const QString &workingDirectory() const override { return cwd_; }
  bool isShownOnToolbar() const override { return data_.toolbar; }
  bool usesOwnIcon() const override { return data_.ownIcon; }
  bool minimizeToSystemTray() const override { return data_.minimizeToTray; }
  bool hide() const override { return data_.hidden; }

private:
  QString title_, arguments_, steam_, cwd_;
  QFileInfo binary_;
  ExecutableData data_;
};

class Executables : public MOBase::IExecutablesList {
public:
  explicit Executables(const Backend &backend) : backend_(backend) {}
  std::generator<const MOBase::IExecutable &> executables() const override;
  const MOBase::IExecutable *getByTitle(const QString &title) const override;
  const MOBase::IExecutable *getByBinary(const QFileInfo &info) const override;
  bool contains(const QString &title) const override {
    return getByTitle(title) != nullptr;
  }

private:
  const Executable *keep(const ExecutableData &d) const;
  const Backend &backend_;
  // returned pointers stay valid
  mutable std::map<QString, std::unique_ptr<Executable>> cache_;
};

class GameFeatures : public MOBase::IGameFeatures {
public:
  std::function<QString()> managedGameName;

  bool registerFeature(const QStringList &games,
                       std::shared_ptr<MOBase::GameFeature> feature, int priority,
                       bool replace) override;
  bool registerFeature(MOBase::IPluginGame *game,
                       std::shared_ptr<MOBase::GameFeature> feature, int priority,
                       bool replace) override;
  bool registerFeature(std::shared_ptr<MOBase::GameFeature> feature, int priority,
                       bool replace) override;
  bool unregisterFeature(std::shared_ptr<MOBase::GameFeature> feature) override;

protected:
  std::shared_ptr<MOBase::GameFeature>
  gameFeatureImpl(const std::type_info &info) const override;
  int unregisterFeaturesImpl(const std::type_info &info) override;

private:
  struct Entry {
    QStringList games;  // empty = every game
    std::shared_ptr<MOBase::GameFeature> feature;
    int priority;
  };
  std::vector<Entry> entries_;
};

}  // namespace plugin_v3
