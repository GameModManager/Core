// An in-memory Backend over a temp folder.
#pragma once

#include "plugin_v3/backend.h"

#include <QDir>
#include <QTemporaryDir>

#include <uibase/imodrepositorybridge.h>

class FakeBackend : public plugin_v3::Backend {
public:
  FakeBackend() {
    for (const char *d : {"mods", "downloads", "overwrite", "plugindata", "game/Data",
                          "profiles/Default", "profiles/Other"})
      QDir(dir.path()).mkpath(d);
  }
  QString at(const QString &rel) const { return dir.filePath(rel); }

  plugin_v3::ModData &addMod(const QString &id, bool enabled) {
    QDir().mkpath(at("mods/" + id));
    plugin_v3::ModData m;
    m.id      = id;
    m.path    = at("mods/" + id);
    m.enabled = enabled;
    list.append(m);
    return list.last();
  }
  int find(const QString &id) const {
    for (int i = 0; i < list.size(); ++i)
      if (list[i].id == id)
        return i;
    return -1;
  }

  QString appVersion() const override { return "1.2.3"; }
  plugin_v3::InstanceData instance() const override {
    return {"Test", "Fallout 4", at("game"), at("game/Data"), dir.path(), true};
  }
  QList<plugin_v3::InstanceData> globalInstances() const override {
    return {instance()};
  }
  plugin_v3::Paths paths() const override {
    return {dir.path(),          at("mods"),       at("downloads"),
            at("overwrite"),     at("plugindata"), at("settings.ini")};
  }
  QString currentProfile() const override { return profile; }
  QList<plugin_v3::ProfileData> profiles() const override {
    return {{"Default", at("profiles/Default"), false, true, true, true},
            {"Other", at("profiles/Other"), false, false, false, false}};
  }
  QList<plugin_v3::ModData> mods(const QString &) const override { return list; }
  bool setModActive(const QString &id, bool active) override {
    const int i = find(id);
    if (i < 0)
      return false;
    list[i].enabled = active;
    return true;
  }
  bool setModPriority(const QString &id, int priority) override {
    const int i = find(id);
    if (i < 0 || priority < 0 || priority >= list.size())
      return false;
    list.move(i, priority);
    return true;
  }
  QString createMod(const QString &name) override {
    if (find(name) >= 0)
      return {};
    addMod(name, false);
    return name;
  }
  bool removeMod(const QString &id) override {
    const int i = find(id);
    if (i >= 0)
      list.removeAt(i);
    return i >= 0;
  }
  bool renameMod(const QString &id, const QString &name) override {
    const int i = find(id);
    if (i < 0 || find(name) >= 0)
      return false;
    list[i].id = name;
    return true;
  }
  bool setModField(const QString &id, plugin_v3::ModField field,
                   const QVariant &value) override {
    const int i = find(id);
    if (i < 0)
      return false;
    if (field == plugin_v3::ModField::Version)
      list[i].version = value.toString();
    if (field == plugin_v3::ModField::Categories)
      list[i].categories = value.toStringList();
    if (field == plugin_v3::ModField::NexusId)
      list[i].nexusId = value.toInt();
    return true;
  }
  QString installMod(const QString &, const QString &suggestion) override {
    return createMod(suggestion);
  }
  QList<plugin_v3::PluginData> plugins() const override { return pluginList; }
  bool setPluginActive(const QString &name, bool active) override {
    for (auto &p : pluginList)
      if (p.name == name) {
        p.active = active;
        return true;
      }
    return false;
  }
  bool setPluginPriority(const QString &, int) override { return true; }
  void setLoadOrder(const QStringList &names) override { loadOrder = names; }
  int startDownload(const QStringList &) override { return 7; }
  int startNexusDownload(const QString &, int, int) override { return 8; }
  QString downloadPath(int id) const override {
    return at("downloads/" + QString::number(id));
  }
  QList<plugin_v3::ExecutableData> executables() const override {
    return {{"Game", at("game/Game.exe"), "-x", "1", at("game"), true}};
  }
  qint64 startApplication(const plugin_v3::LaunchRequest &r) override {
    launched = r.executable;
    return 4242;
  }
  bool waitForApplication(qint64 pid, bool, quint32 *code) override {
    *code = 3;
    return pid == 4242;
  }
  void refresh(bool) override { ++refreshes; }
  void repositoryRequest(MOBase::IModRepositoryBridge &bridge, const QString &request,
                         const QString &game, int mod, int, const QVariant &user,
                         const QVariant &) override {
    if (request == "description")
      emit bridge.descriptionAvailable(game, mod, user, "text");
  }
  QStringList archiveExtensions() const override { return {"zip"}; }
  QString extractFromArchive(const QString &path) override { return at("x/" + path); }

  QTemporaryDir dir;
  QList<plugin_v3::ModData> list;
  QList<plugin_v3::PluginData> pluginList;
  QString profile = "Default", launched;
  QStringList loadOrder;
  int refreshes = 0;
};
