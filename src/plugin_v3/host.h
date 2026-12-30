// Hosts v3 plugins: Qt plugins built against uibase (MO2's plugin interface).
// The app talks to plugins through this.
#pragma once

#include "engine/plugin_host/plugin_loader.h"
#include "plugin_v3/filetree.h"
#include "plugin_v3/organizer.h"

#include <uibase/filemapping.h>
#include <uibase/iplugininstaller.h>
#include <uibase/ipluginmodpage.h>
#include <uibase/ipluginpreview.h>
#include <uibase/iplugintool.h>

#include <QPluginLoader>

namespace plugin_v3 {

class Host {
public:
  explicit Host(Backend &backend);

  Organizer organizer;
  Installation installation;

  // For PluginLoader::set_foreign_loader(). nullopt = not a Qt plugin.
  std::optional<engine::PluginLoader::ForeignResult>
  load(engine::PluginLoader &loader, const std::string &path);
  // A plugin object already made: from load(), or by a proxy plugin.
  engine::PluginLoader::ForeignResult add(engine::PluginLoader &loader, QObject *plugin,
                                          const std::string &path);

  void userInterfaceInitialized(QMainWindow *window);
  void activateGame(const std::string &id, const std::filesystem::path &dir,
                    const std::filesystem::path &prefix);

  // Why a plugin's requirements are not met; empty when they are.
  QStringList problems(MOBase::IPlugin &plugin);
  // Enabled and requirements met.
  bool active(MOBase::IPlugin &plugin);

  // Every loaded plugin with interface T, on or off, with its object.
  template <class T> QList<std::pair<QObject *, T *>> interfaces() const {
    QList<std::pair<QObject *, T *>> out;
    for (QObject *object : objects_)
      if (auto *found = qobject_cast<T *>(object))
        out.push_back({object, found});
    return out;
  }
  // Engine game id and MO2 short name of each loaded game plugin.
  std::vector<std::pair<std::string, QString>> games() const;

  // The Nexus slug for a game named any way a plugin might name it.
  QString nexusDomain(const QString &game) const;

  bool hasInstallers() { return !activeOfKind<MOBase::IPluginInstaller>().isEmpty(); }
  // Only active plugins.
  QList<MOBase::IPlugin *> plugins();  // every loaded one, on or off
  QList<MOBase::IPluginTool *> tools();
  QList<MOBase::IPluginModPage *> modPages();
  QList<MOBase::IPluginPreview *> previewers(const QString &fileName);
  MappingType fileMappings();
  // Offers an archive to the installer plugins, highest priority first.
  // RESULT_NOTATTEMPTED: none took it, use GMM's own installer.
  MOBase::IPluginInstaller::EInstallResult
  install(MOBase::GuessedValue<QString> &name,
          std::shared_ptr<MOBase::IFileTree> &tree, const QString &archive,
          const QString &game, QString &version, int &nexusId, bool reinstallation);

private:
  template <class T> QList<T *> activeOfKind();
  void setUp(QObject *plugin);

  std::vector<std::unique_ptr<QPluginLoader>> loaders_;
  std::vector<QObject *> objects_;
  std::map<std::string, MOBase::IPluginGame *> gamesById_;
  QMainWindow *window_ = nullptr;
};

}  // namespace plugin_v3
