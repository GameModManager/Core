#pragma once

#include <QHash>
#include <QObject>
#include <QTimer>
#include <optional>
#include <string>
#include <vector>

#include "plugin_v3/backend.h"
#include "engine/pipeline/pipeline.h"
#include "plugin_v3/host.h"

namespace ui {

class MainWindow;

// The running app as plugin API v3 sees it. Exists before the window does
// (plugins load first); until attach() it reports an empty instance.
class PluginV3Backend : public QObject, public plugin_v3::Backend {
  Q_OBJECT

public:
  PluginV3Backend();
  ~PluginV3Backend() override;

  // Connects the window and starts raising the host's events.
  void attach(MainWindow *window, plugin_v3::Host *host);

  QString appVersion() const override;
  plugin_v3::InstanceData instance() const override;
  QList<plugin_v3::InstanceData> globalInstances() const override;
  plugin_v3::Paths paths() const override;
  QString currentProfile() const override;
  QList<plugin_v3::ProfileData> profiles() const override;

  QList<plugin_v3::ModData> mods(const QString &profile) const override;
  bool setModActive(const QString &id, bool active) override;
  bool setModPriority(const QString &id, int priority) override;
  QString createMod(const QString &name) override;
  bool removeMod(const QString &id) override;
  bool renameMod(const QString &id, const QString &name) override;
  bool setModField(const QString &id, plugin_v3::ModField field,
                   const QVariant &value) override;
  QString installMod(const QString &archive, const QString &nameSuggestion) override;

  QList<plugin_v3::PluginData> plugins() const override;
  bool setPluginActive(const QString &name, bool active) override;
  bool setPluginPriority(const QString &name, int priority) override;
  void setLoadOrder(const QStringList &names) override;

  int startDownload(const QStringList &urls) override;
  int startNexusDownload(const QString &game, int modId, int fileId) override;
  QString downloadPath(int id) const override;

  QList<plugin_v3::ExecutableData> executables() const override;
  qint64 startApplication(const plugin_v3::LaunchRequest &request) override;
  bool waitForApplication(qint64 pid, bool refresh, quint32 *exitCode) override;
  void refresh(bool saveChanges) override;

  void repositoryRequest(MOBase::IModRepositoryBridge &bridge, const QString &request,
                         const QString &game, int modId, int fileId,
                         const QVariant &userData, const QVariant &argument) override;

  QStringList archiveExtensions() const override;
  QString extractFromArchive(const QString &pathInArchive) override;

private:
  struct ModState {
    int priority = 0;
    bool active  = false;
  };
  struct PluginState {
    int priority = 0;
    bool active  = false;
  };

  engine::InstallerOutcome runInstallers(const std::filesystem::path &root,
                                         const std::filesystem::path &archive,
                                         const std::string &name);
  int nestedDepth_ = 0;
  QString installNested(const QString &archive, const QString &nameSuggestion);
  QString installRoot_;  // the extracted archive while installers run
  std::filesystem::path externalLedger() const;
  void applyExternalMappings();
  void restoreExternalMappings();
  void addPluginUi();  // Tools and Mod Pages menus, file previews
  int downloadId(const std::string &key);
  void scheduleSync();
  void sync();  // diff against the last snapshot and raise what changed
  void syncPlugins(bool refreshed);
  QHash<QString, ModState> modStates() const;
  QHash<QString, PluginState> pluginStates() const;

  MainWindow *w_         = nullptr;
  plugin_v3::Host *host_ = nullptr;
  mutable std::optional<QList<plugin_v3::ModData>> cache_;
  QTimer syncTimer_;
  QHash<QString, ModState> lastMods_;
  QHash<QString, PluginState> lastPlugins_;
  QStringList lastProfiles_;
  QString lastProfile_;
  std::string lastInstance_;
  quint64 lastGeneration_ = 0;
  std::vector<std::string> downloads_;  // id handed to plugins -> Downloads row
  std::vector<uint64_t> subscriptions_;
  std::optional<quint32> exitCode_;
  QString lastLaunched_;
};

}  // namespace ui
