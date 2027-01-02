#include "plugin_v3/extensions.h"
#include "plugin_v3/repository.h"
#include "engine/source/nexus/account.h"
#include "engine/source/nexus/auth.h"
#include "engine/source/nexus/http.h"
#include "ui/preview/animation_extensions.h"
#include "plugin_v3_backend.h"

#include "plugin_v3_dialog.h"
#include "plugin_v3/filetree.h"
#include <QPointer>
#include <QThread>
#include <uibase/game_features/bsainvalidation.h>
#include <uibase/iprofile.h>
#include <uibase/game_features/igamefeatures.h>
#include <uibase/game_features/moddatachecker.h>
#include <uibase/gmm/wineprefix.h>
#include <uibase/guessedvalue.h>
#include <uibase/iplugininstaller.h>

#include <QApplication>
#include <QDesktopServices>
#include <QMenu>
#include <QScreen>
#include <QDir>
#include <QEventLoop>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QPointer>
#include <algorithm>

#include "ui/controllers/downloads_controller.h"
#include "ui/controllers/launch_controller.h"
#include "ui/controllers/mod_actions.h"
#include "ui/controllers/mod_list_controller.h"
#include "ui/controllers/mod_store.h"
#include "engine/log/logger.h"
#include "engine/deploy/deploy_utils.h"
#include "engine/deploy/external_mappings.h"
#include "engine/events/event_bus.h"
#include "engine/instance/instance_utils.h"
#include "engine/mod/meta/mod_meta.h"
#include "engine/profile/profile.h"
#include "engine/uri/router.h"
#include "ui/main_window/main_window.h"
#include "ui/panels/downloads_tab.h"
#include "ui/preview/preview_registry.h"
#include "ui/widgets/menu_bar.h"
#include "ui/widgets/mod_list_model.h"
#include "ui/widgets/right_panel.h"
#include <uibase/ipluginmodpage.h>
#include <uibase/ipluginpreview.h>
#include <uibase/iplugintool.h>
#include "ui/workers/pipeline_worker.h"

namespace ui {

namespace fs = std::filesystem;
using namespace plugin_v3;

namespace {

QString qs(const std::string &s) {
  return QString::fromStdString(s);
}
QString qs(const fs::path &p) {
  return QString::fromStdString(p.string());
}

QString eventField(const std::string &payload, const char *key) {
  return QJsonDocument::fromJson(QByteArray::fromStdString(payload))
      .object()
      .value(QLatin1String(key))
      .toString();
}

// meta.ini key for each field, [General] as MO2 writes it.
const char *metaKey(ModField field) {
  switch (field) {
  case ModField::Version:
    return "version";
  case ModField::NewestVersion:
    return "newestVersion";
  case ModField::InstallationFile:
    return "installationFile";
  case ModField::Endorsed:
    return "endorsed";
  case ModField::NexusId:
    return "modid";
  case ModField::GameName:
    return "gameName";
  case ModField::Url:
    return "url";
  case ModField::Categories:
    return "category";
  }
  return "";
}

}  // namespace

PluginV3Backend::PluginV3Backend() {
  syncTimer_.setSingleShot(true);
  syncTimer_.setInterval(0);
  connect(&syncTimer_, &QTimer::timeout, this, &PluginV3Backend::sync);
}

PluginV3Backend::~PluginV3Backend() {
  if (host_)
    preview::Registry::instance().set_widget_source({});
  for (const auto token : subscriptions_)
    engine::EventBus::instance().unsubscribe(token);
}

void PluginV3Backend::attach(MainWindow *window, Host *host) {
  w_    = window;
  host_ = host;
  cache_.reset();
  window->commit_game_plugins_ = [this](const engine::PluginDb::LaunchOrder &order,
                                        std::string &error) {
    return host_ && plugin_v3::commit_game_plugins(*host_, order, error);
  };
  connect(window, &QObject::destroyed, this, [this]() {
    w_ = nullptr;
    syncTimer_.stop();
  });

  auto *model        = window->mod_model_;
  const auto changed = [this]() { scheduleSync(); };
  connect(model, &ModList::mod_list_changed, this, changed);
  connect(model, &QAbstractItemModel::dataChanged, this, changed);
  connect(model, &QAbstractItemModel::rowsInserted, this, changed);
  connect(model, &QAbstractItemModel::rowsRemoved, this, changed);
  connect(model, &QAbstractItemModel::rowsMoved, this, changed);
  connect(model, &QAbstractItemModel::modelReset, this, changed);
  connect(model, &QAbstractItemModel::layoutChanged, this, changed);

  auto &bus     = engine::EventBus::instance();
  const auto on = [this, &bus](const char *event, auto fn) {
    subscriptions_.push_back(bus.subscribe(
        event, [this, fn](const std::string &, const std::string &payload) {
          if (w_)
            fn(payload);
        }));
  };
  on(engine::events::kPluginListRefreshed,
     [this](const std::string &) { syncPlugins(true); });
  on(engine::events::kPluginStateChanged,
     [this](const std::string &) { syncPlugins(false); });
  on(engine::events::kPluginMoved,
     [this](const std::string &) { syncPlugins(false); });
  on(engine::events::kDownloadComplete, [this](const std::string &p) {
    host_->organizer.downloads.completed(downloadId(eventField(p, "id").toStdString()));
  });
  on(engine::events::kDownloadPaused, [this](const std::string &p) {
    host_->organizer.downloads.paused(downloadId(eventField(p, "id").toStdString()));
  });
  on(engine::events::kDownloadFailed, [this](const std::string &p) {
    host_->organizer.downloads.failed(downloadId(eventField(p, "id").toStdString()));
  });
  on(engine::events::kDownloadRemoved, [this](const std::string &p) {
    host_->organizer.downloads.removed(downloadId(eventField(p, "id").toStdString()));
  });
  on(engine::events::kGameFinished, [this](const std::string &p) {
    exitCode_ = eventField(p, "exit_code").toUInt();
    restoreExternalMappings();
    host_->organizer.finishedRun(lastLaunched_, *exitCode_);
  });

  window->launch_guard_ = [this](const QString &binary, const QString &cwd,
                                 const QString &args) {
    lastLaunched_ = binary;
    exitCode_.reset();
    if (!host_->organizer.aboutToRun(binary, QDir(cwd), args))
      return false;
    // MO2's prepareRun: the game's plugin readies the profile's INI for
    // archive invalidation.
    if (const auto invalidation =
            host_->organizer.gameFeatures()->gameFeature<MOBase::BSAInvalidation>())
      if (const auto profile = host_->organizer.profile())
        invalidation->prepareProfile(profile.get());
    applyExternalMappings();
    return true;
  };

  window->plugin_installers_ = [this](const fs::path &root, const fs::path &archive,
                                      const std::string &name) {
    return runInstallers(root, archive, name);
  };

  window->refresh_plugin_mappings_ = [this]() {
    const QDir game(qs(w_->current_game_dir_));
    std::vector<engine::ExtraMapping> out;
    for (const auto &m : host_->fileMappings()) {
      const QString relative = game.relativeFilePath(m.destination);
      // Outside the game folder: linked for the run instead (applyExternal).
      if (relative.startsWith(QLatin1String("..")) || QDir::isAbsolutePath(relative))
        continue;
      out.push_back({m.source.toStdString(), relative.toStdString(), m.isDirectory});
    }
    engine::set_extra_mappings(std::move(out));
  };

  addPluginUi();
  for (const auto &extension : plugin_v3::registerExtensions(*host_))
    if (!preview::animation_extensions().contains(extension))
      preview::animation_extensions() << extension;
  scheduleSync();
}

void PluginV3Backend::addPluginUi() {
  auto *menu = new QMenu(tr("Plugin Tools"), w_);
  w_->menu_bar_->add_plugin_menu(menu);
  menu->menuAction()->setVisible(false);
  // Rebuilt on every opening: plugins come, go and are switched off.
  connect(w_->menu_bar_->tools_menu(), &QMenu::aboutToShow, menu, [this, menu]() {
    menu->clear();
    QHash<QString, QMenu *> groups;
    const auto add = [&](const QString &name, const QIcon &icon, const QString &tip,
                         auto run) {
      // MO2's "Group/Name" makes a submenu.
      auto parts = name.split(u'/', Qt::SkipEmptyParts);
      auto *into = menu;
      if (parts.size() > 1) {
        const QString group = parts.takeFirst();
        if (!groups.contains(group))
          groups.insert(group, menu->addMenu(group));
        into = groups.value(group);
      }
      auto *action = into->addAction(icon, parts.join(u'/'), this, run);
      action->setStatusTip(tip);
      action->setToolTip(tip);
    };
    for (auto *tool : host_->tools())
      add(tool->displayName(), tool->icon(), tool->tooltip(), [this, tool]() {
        tool->setParentWidget(w_);
        tool->display();
      });
    for (auto *page : host_->modPages())
      add(tr("Mod Pages") + u'/' + page->displayName(), page->icon(), {},
          [page]() { QDesktopServices::openUrl(page->pageURL()); });
    if (!host_->plugins().isEmpty()) {
      menu->addSeparator();
      menu->addAction(tr("Manage Plugins..."), this,
                      [this]() { PluginV3Dialog(*host_, w_).exec(); });
    }
    menu->menuAction()->setVisible(!menu->isEmpty());
  });

  preview::Registry::instance().set_widget_source(
      {[this](const std::string &path) {
         return w_ && !host_->previewers(qs(path)).isEmpty();
       },
       [this](const std::string &path) -> void * {
         const auto plugins = host_->previewers(qs(path));
         if (!w_ || plugins.isEmpty())
           return nullptr;
         return plugins.first()->genFilePreview(qs(path), w_->screen()->size());
       }});
}

// -- instance

QString PluginV3Backend::appVersion() const {
  return QApplication::applicationVersion();
}

InstanceData PluginV3Backend::instance() const {
  InstanceData out;
  if (!w_ || w_->current_instance_root_.empty())
    return out;
  out.name          = qs(w_->current_instance_root_.filename());
  out.gameName      = qs(w_->current_game_name_);
  out.gameDirectory = qs(w_->current_game_dir_);
  out.path          = qs(w_->current_instance_root_);
  out.portable      = w_->current_instance_root_.parent_path() !=
                 engine::default_instances_dir();
  return out;
}

QList<InstanceData> PluginV3Backend::globalInstances() const {
  QList<InstanceData> out;
  std::error_code ec;
  for (const auto &entry :
       fs::directory_iterator(engine::default_instances_dir(), ec)) {
    if (!entry.is_directory(ec) || !fs::exists(entry.path() / "instance.toml", ec))
      continue;
    InstanceData data;
    data.name = qs(entry.path().filename());
    data.path = qs(entry.path());
    out.push_back(data);
  }
  return out;
}

Paths PluginV3Backend::paths() const {
  Paths out;
  if (!w_ || w_->current_instance_root_.empty())
    return out;
  const auto &root = w_->current_instance_root_;
  out.base         = qs(root);
  out.mods         = qs(w_->mods_dir_path());
  out.downloads    = qs(w_->downloads_dir_path());
  out.overwrite    = qs(w_->overwrite_dir_path());
  out.pluginData   = qs(root / "plugin_data");
  out.settingsFile = qs(root / "plugin_settings.ini");
  return out;
}

QString PluginV3Backend::currentProfile() const {
  return w_ ? qs(w_->current_profile_name_) : QString();
}

QList<ProfileData> PluginV3Backend::profiles() const {
  QList<ProfileData> out;
  if (!w_ || w_->current_instance_root_.empty())
    return out;
  std::error_code ec;
  for (const auto &entry : fs::directory_iterator(w_->profiles_dir_path(), ec)) {
    if (!entry.is_directory(ec))
      continue;
    engine::profile::ProfileManager profile(entry.path());
    ProfileData data;
    data.name                  = qs(entry.path().filename());
    data.path                  = qs(entry.path());
    data.localSaves            = profile.local_saves();
    data.localSettings         = profile.local_settings();
    data.invalidationSupported = profile.archive_invalidation_preference().has_value();
    data.invalidationActive    = profile.automatic_archive_invalidation();
    out.push_back(data);
  }
  return out;
}

// -- mods

QList<ModData> PluginV3Backend::mods(const QString &profile) const {
  if (!w_ || w_->current_instance_root_.empty())
    return {};
  const bool current = profile.isEmpty() || profile == currentProfile();
  if (current && cache_)
    return *cache_;

  const auto modsDir = w_->mods_dir_path();
  QList<ModData> out;
  QList<int> order;
  for (const auto &m : w_->mod_model_->mods()) {
    if (m.is_merged)
      continue;
    ModData d;
    d.row         = static_cast<int>(&m - w_->mod_model_->mods().constData());
    d.id          = m.id;
    d.displayName = m.name;
    d.enabled     = m.enabled;
    d.separator   = m.is_separator;
    d.overwrite   = m.is_overwrite;
    d.foreign     = m.is_game_native;
    d.essential   = m.is_game_native;
    d.backup      = m.id.contains(QLatin1String("_backup"));
    d.validated   = !m.invalid_data;
    d.color       = QColor(m.separator_color);
    d.version     = m.version;
    d.gameName    = qs(w_->current_game_name_);
    d.path        = !m.content_dir.isEmpty() ? m.content_dir
                    : m.is_overwrite         ? qs(w_->overwrite_dir_path())
                                             : qs(modsDir / m.id.toStdString());
    if (m.source_type == QLatin1String("nexus"))
      d.nexusId = m.source_id.toInt();
    d.url = m.source_page_url;

    if (!m.is_overwrite && !m.is_game_native) {
      const auto meta = engine::ModMeta::load(modsDir, m.id.toStdString());
      const auto get  = [&meta](const char *key) {
        return qs(meta.get("General", key));
      };
      d.newestVersion    = get("newestVersion");
      d.ignoredVersion   = get("ignoredVersion");
      d.installationFile = get("installationFile");
      d.comments         = get("comments");
      d.notes            = get("notes");
      d.repository       = get("repository");
      d.author           = get("author");
      d.uploader         = get("uploader");
      d.uploaderUrl      = get("uploaderUrl");
      if (!get("modid").isEmpty())
        d.nexusId = get("modid").toInt();
      if (!get("gameName").isEmpty())
        d.gameName = get("gameName");
      if (d.url.isEmpty())
        d.url = get("url");
      d.converted  = get("converted") == QLatin1String("true");
      d.categories = get("category").split(u',', Qt::SkipEmptyParts);
      d.categories.removeAll(QStringLiteral("-1"));
      if (!get("endorsed").isEmpty())
        d.endorsed = get("endorsed").toInt();
      if (!get("tracked").isEmpty())
        d.tracked = get("tracked").toInt();
    }
    out.push_back(d);
    order.push_back(m.priority);
  }

  // Lowest priority first; Overwrite always wins.
  QList<int> at(out.size());
  std::iota(at.begin(), at.end(), 0);
  std::stable_sort(at.begin(), at.end(), [&](int a, int b) {
    if (out[a].overwrite != out[b].overwrite)
      return out[b].overwrite;
    return order[a] < order[b];
  });
  QList<ModData> sorted;
  for (const int i : at)
    sorted.push_back(out[i]);

  if (current) {
    cache_ = sorted;
    return sorted;
  }

  // Another profile: same mods, its order and enabled state.
  const auto dir = w_->profiles_dir_path() / profile.toStdString();
  std::error_code ec;
  if (!fs::is_directory(dir, ec))
    return {};
  std::vector<std::string> known;
  for (const auto &d : sorted)
    if (!d.separator || !d.overwrite)
      known.push_back(d.id.toStdString());
  engine::profile::ProfileManager other(dir);
  other.load_for_launch(known);
  for (auto &d : sorted) {
    const auto id = d.id.toStdString();
    for (const auto &entry : other.mods())
      if (entry.mod_id == id)
        d.enabled = entry.enabled;
  }
  std::stable_sort(sorted.begin(), sorted.end(),
                   [&other](const ModData &a, const ModData &b) {
                     if (a.overwrite != b.overwrite)
                       return b.overwrite;
                     return other.priority_of(a.id.toStdString()) <
                            other.priority_of(b.id.toStdString());
                   });
  return sorted;
}

bool PluginV3Backend::setModActive(const QString &id, bool active) {
  if (!w_ || w_->mod_model_->row_of(id) < 0)
    return false;
  w_->mod_model_->set_mods_enabled(
      {id}, active, [this](const QStringList &ids, bool enabled) {
        w_->mod_list_->sync_mod_enable_batch(ids, enabled);
      });
  cache_.reset();
  sync();  // MO2 callbacks run before the call returns
  const int row = w_->mod_model_->row_of(id);
  return row >= 0 && w_->mod_model_->mods()[row].enabled == active;
}

bool PluginV3Backend::setModPriority(const QString &id, int priority) {
  if (!w_ || w_->mod_model_->row_of(id) < 0)
    return false;
  const auto list = mods({});
  if (list.isEmpty())
    return false;
  const auto &target = list[std::clamp<int>(priority, 0, list.size() - 1)];
  const int row      = w_->mod_model_->row_of(target.id);
  if (row < 0)
    return false;
  if (target.id != id)
    w_->mod_model_->move_mod(id, row);
  cache_.reset();
  sync();
  return true;
}

QString PluginV3Backend::createMod(const QString &name) {
  if (!w_)
    return {};
  QString error;
  const QString id = w_->mod_list_->mod_actions_->create_mod(name, &error);
  if (id.isEmpty())
    engine::Logger::instance().warn("Plugin could not create a mod: " +
                                    error.toStdString());
  cache_.reset();
  sync();
  return id;
}

bool PluginV3Backend::removeMod(const QString &id) {
  if (!w_ || w_->mod_model_->row_of(id) < 0)
    return false;
  ModStore(w_).remove({id});
  cache_.reset();
  sync();
  return w_->mod_model_->row_of(id) < 0;
}

bool PluginV3Backend::renameMod(const QString &id, const QString &name) {
  if (!w_)
    return false;
  const int row = w_->mod_model_->row_of(id);
  if (row < 0)
    return false;
  // MO2 names are folder names; apply_rename wants the label and adds the
  // separator suffix itself.
  QString label = name;
  if (w_->mod_model_->mods()[row].is_separator && w_->knowledge_) {
    const auto suffix = QString::fromStdString(w_->knowledge_->get(
        w_->current_game_id_, "separator_suffix", "_separator"));
    if (label.endsWith(suffix, Qt::CaseInsensitive))
      label.chop(suffix.size());
  }
  w_->mod_list_->apply_rename(row, label);
  cache_.reset();
  sync();
  return w_->mod_model_->row_of(id) < 0;
}

bool PluginV3Backend::setModField(const QString &id, ModField field,
                                  const QVariant &value) {
  if (!w_ || w_->mod_model_->row_of(id) < 0)
    return false;
  const QString text = field == ModField::Categories ? value.toStringList().join(u',')
                                                     : value.toString();
  const bool ok      = engine::ModMeta::update_existing(
      w_->mods_dir_path(), id.toStdString(), [&](engine::ModMeta &meta) {
        meta.set("General", metaKey(field), text.toStdString());
        return true;
      });
  if (ok && field == ModField::Version)
    w_->mod_model_->set_version(id, text);
  cache_.reset();
  return ok;
}

QString PluginV3Backend::installMod(const QString &archive,
                                    const QString &nameSuggestion) {
  if (!w_ || w_->current_instance_root_.empty())
    return {};
  // From inside an installer the worker is waiting for us, so it cannot take
  // this one.
  if (!installRoot_.isEmpty())
    return installNested(archive, nameSuggestion);
  if (w_->install_pending_)
    return {};
  auto *worker = w_->pipeline_worker();
  const QFileInfo file(archive);
  if (!worker || !file.isFile())
    return {};

  QString installed;
  QEventLoop loop;
  const auto done = connect(
      worker, &PipelineWorker::install_complete, &loop,
      [&](const std::string &, bool success, const std::string &, const std::string &folder,
          const std::string &) {
        if (success)
          installed = qs(folder);
        loop.quit();
      });
  const auto canceled =
      connect(worker, &PipelineWorker::install_canceled, &loop, [&]() { loop.quit(); });

  w_->install_pending_ = true;
  w_->lock_ui(LockReason::OutputRequired);
  const auto id   = file.completeBaseName().toStdString();
  const auto name = (nameSuggestion.isEmpty() ? file.completeBaseName() : nameSuggestion)
                        .toStdString();
  const auto path = file.absoluteFilePath().toStdString();
  QMetaObject::invokeMethod(
      worker,
      [worker, id, path, name]() { worker->install_mod(id, path, "local", "", 0, name, ""); },
      Qt::QueuedConnection);
  loop.exec();
  disconnect(done);
  disconnect(canceled);
  cache_.reset();
  return installed;
}

QString PluginV3Backend::installNested(const QString &archive,
                                       const QString &nameSuggestion) {
  constexpr int maxDepth = 4;  // an archive that installs itself stops here
  const QFileInfo file(archive);
  if (!file.isFile() || !w_->make_install_pipeline_)
    return {};
  if (nestedDepth_ >= maxDepth) {
    engine::Logger::instance().warn("Plugin installs are nested too deeply: " +
                                    archive.toStdString());
    return {};
  }

  auto pipeline = w_->make_install_pipeline_(nullptr);
  pipeline->set_flow_id("install_nested");

  engine::Mod mod;
  mod.id    = file.completeBaseName().toStdString();
  mod.name  = nameSuggestion.isEmpty() ? mod.id : nameSuggestion.toStdString();
  mod.state = engine::ModState::Downloaded;
  mod.download_source_type = "local";
  engine::ModFile zip;
  zip.relative_path = file.absoluteFilePath().toStdString();
  mod.files.push_back(zip);
  mod.archive_filename = file.fileName().toStdString();

  // The inner installer replaces these; the outer one is still using them.
  const QString outerRoot = std::exchange(installRoot_, QString());
  auto outerFiles         = host_->installation.takeCreatedFiles();
  ++nestedDepth_;

  // Its own thread, with the UI thread left free to answer the prompts.
  auto result = engine::PipelineResult::Failed;
  QEventLoop loop;
  std::unique_ptr<QThread> thread(QThread::create([&] {
    try {
      result = pipeline->run(mod);
    } catch (const std::exception &error) {
      engine::Logger::instance().error(std::string("Nested install: ") + error.what());
    }
  }));
  connect(thread.get(), &QThread::finished, &loop, &QEventLoop::quit);
  thread->start();
  loop.exec();
  thread->wait();

  --nestedDepth_;
  installRoot_ = outerRoot;
  host_->installation.restoreCreatedFiles(std::move(outerFiles));

  if (result != engine::PipelineResult::Success)
    return {};
  const QString installed = qs(pipeline->ctx().installed_mod_folder);
  // Listed before we return, so the installer can act on it.
  w_->mod_list_->load_mods_from_game();
  while (w_ && w_->loading_)
    QCoreApplication::processEvents(QEventLoop::WaitForMoreEvents, 50);
  cache_.reset();
  return installed;
}

// -- plugin list

QList<PluginData> PluginV3Backend::plugins() const {
  QList<PluginData> out;
  if (!w_)
    return out;
  int priority = 0, loadOrder = 0;
  for (const auto &p : w_->plugins_db_.plugins()) {
    PluginData d;
    d.name             = qs(p.name);
    d.origin           = p.owner_mod.empty() ? QStringLiteral("data") : qs(p.owner_mod);
    d.author           = qs(p.author);
    d.description      = qs(p.description);
    for (const auto &m : p.masters)
      d.masters << qs(m);
    d.active           = p.enabled;
    d.missing          = false;
    d.masterFlagged    = p.is_master_flagged;
    d.mediumFlagged    = p.is_medium_flagged;
    d.lightFlagged     = p.is_light_flagged;
    d.noRecords        = p.has_no_records;
    d.masterExtension  = p.has_master_ext;
    d.lightExtension   = p.has_light_ext;
    d.priority         = priority++;
    d.loadOrder        = p.enabled ? loadOrder++ : -1;
    d.formVersion      = static_cast<int>(p.form_version);
    d.headerVersion    = p.header_version;
    out.push_back(d);
  }
  return out;
}

bool PluginV3Backend::setPluginActive(const QString &name, bool active) {
  if (!w_)
    return false;
  std::string error;
  if (!w_->plugins_db_.set_enabled(name.toStdString(), active, &error))
    return false;
  w_->mod_list_->save_plugin_edit(false);
  engine::EventBus::instance().dispatch(engine::events::kPluginStateChanged, "{}");
  return true;
}

bool PluginV3Backend::setPluginPriority(const QString &name, int priority) {
  if (!w_)
    return false;
  const auto list = plugins();
  int from        = -1;
  for (int i = 0; i < list.size(); ++i)
    if (list[i].name.compare(name, Qt::CaseInsensitive) == 0)
      from = i;
  if (from < 0)
    return false;
  const int to = std::clamp<int>(priority, 0, list.size() - 1);
  std::string error;
  if (to != from && !w_->plugins_db_.move_plugin(from, to, &error))
    return false;
  w_->mod_list_->save_plugin_edit();
  engine::EventBus::instance().dispatch(engine::events::kPluginMoved, "{}");
  return true;
}

void PluginV3Backend::setLoadOrder(const QStringList &names) {
  if (!w_)
    return;
  std::vector<std::string> order;
  for (const auto &n : names)
    order.push_back(n.toStdString());
  std::string error;
  if (!w_->plugins_db_.apply_load_order(order, &error)) {
    engine::Logger::instance().warn("Plugin load order rejected: " + error);
    return;
  }
  w_->mod_list_->save_plugin_edit();
  engine::EventBus::instance().dispatch(engine::events::kPluginMoved, "{}");
}

// -- downloads

int PluginV3Backend::downloadId(const std::string &key) {
  const auto it = std::find(downloads_.begin(), downloads_.end(), key);
  if (it != downloads_.end())
    return static_cast<int>(it - downloads_.begin());
  downloads_.push_back(key);
  return static_cast<int>(downloads_.size()) - 1;
}

int PluginV3Backend::startDownload(const QStringList &urls) {
  if (!w_ || urls.isEmpty())
    return -1;
  // The first URL that names a source GMM downloads from.
  for (const auto &url : urls) {
    const auto row = w_->downloads_->start_url(url);
    if (!row.empty())
      return downloadId(row);
  }
  return -1;
}

int PluginV3Backend::startNexusDownload(const QString &game, int modId, int fileId) {
  return startDownload({QStringLiteral("nxm://%1/mods/%2/files/%3")
                            .arg(game.toLower())
                            .arg(modId)
                            .arg(fileId)});
}

QString PluginV3Backend::downloadPath(int id) const {
  if (!w_ || id < 0 || id >= static_cast<int>(downloads_.size()))
    return {};
  auto *tab = w_->right_panel_->downloads_tab();
  return tab ? qs(tab->file_path(downloads_[static_cast<size_t>(id)])) : QString();
}

// -- programs

QList<ExecutableData> PluginV3Backend::executables() const {
  QList<ExecutableData> out;
  if (!w_)
    return out;
  for (const auto &raw : w_->saved_executables_) {
    const auto o = QJsonDocument::fromJson(QByteArray::fromStdString(raw)).object();
    ExecutableData d;
    const QString path = o.value(QLatin1String("path")).toString();
    d.title            = o.value(QLatin1String("title")).toString();
    if (d.title.isEmpty())
      d.title = QFileInfo(path).completeBaseName();
    d.binary = QDir(qs(w_->current_game_dir_)).absoluteFilePath(path);
    d.arguments        = o.value(QLatin1String("args")).toString();
    d.workingDirectory = o.value(QLatin1String("cwd")).toString();
    d.steamAppId       = o.value(QLatin1String("steam")).toString();
    out.push_back(d);
  }
  return out;
}

qint64 PluginV3Backend::startApplication(const LaunchRequest &request) {
  if (!w_ || w_->running_process_pid_ > 0 || w_->launch_prep_pending_)
    return -1;
  if (!request.profile.isEmpty() && request.profile != currentProfile())
    w_->mod_list_->switch_profile(request.profile);
  w_->launch_->launch_with_executable(
      request.executable,
      request.forcedOverwrite.isEmpty()
          ? fs::path{}
          : w_->launch_->ensure_output_mod_dir(request.forcedOverwrite),
      request.arguments.join(u' '), request.workingDirectory);
  // Deploying runs on a worker; the process exists once it is done.
  while (w_ && w_->launch_prep_pending_)
    QApplication::processEvents(QEventLoop::WaitForMoreEvents);
  return w_ && w_->running_process_pid_ > 0 ? w_->running_process_pid_ : -1;
}

bool PluginV3Backend::waitForApplication(qint64 pid, bool refreshAfter,
                                         quint32 *exitCode) {
  while (w_ && w_->running_process_pid_ == pid)
    QApplication::processEvents(QEventLoop::WaitForMoreEvents);
  if (!w_ || !exitCode_)
    return false;
  if (exitCode)
    *exitCode = *exitCode_;
  if (refreshAfter)
    refresh(true);
  return true;
}

void PluginV3Backend::refresh(bool) {
  if (w_)
    w_->mod_list_->load_mods_from_game();
}

// -- Nexus

void PluginV3Backend::repositoryRequest(MOBase::IModRepositoryBridge &bridge,
                                        const QString &request, const QString &game,
                                        int mod, int file, const QVariant &user,
                                        const QVariant &extra) {
  const plugin_v3::RepositoryCall call{request, game, mod, file, user,
                                       extra.toString()};
  const std::string url =
      plugin_v3::repositoryUrl(call, host_->nexusDomain(game)).toStdString();
  const std::string body = plugin_v3::repositoryBody(call).toStdString();
  const std::string key  = engine::Source::Nexus::Auth::instance().get_api_key();
  QPointer<MOBase::IModRepositoryBridge> target(&bridge);

  auto *worker = QThread::create([target, call, url, body, key] {
    namespace Nexus = engine::Source::Nexus;
    std::string response, responseHeaders;
    long status = 0;
    QString error;
    if (key.empty()) {
      error = QStringLiteral("No Nexus API key is set");
    } else {
      curl_slist *headers = curl_slist_append(nullptr, ("apikey: " + key).c_str());
      headers             = curl_slist_append(headers, "Accept: application/json");
      if (!body.empty())
        headers = curl_slist_append(headers, "Content-Type: application/json");
      if (!Nexus::Http::nexus_http_request(url, body, response, status, headers,
                                           &responseHeaders))
        error = QStringLiteral("Could not reach Nexus Mods");
      curl_slist_free_all(headers);
      if (responseHeaders.size() > 20)
        Nexus::Account::parse_rate_limits(responseHeaders);
    }
    // Back on the UI thread, where the bridge lives.
    QMetaObject::invokeMethod(
        qApp,
        [target, call, status, error,
         reply = QByteArray::fromStdString(response)] {
          if (target)
            plugin_v3::deliverRepositoryReply(*target, call,
                                              static_cast<int>(status), reply, error);
        },
        Qt::QueuedConnection);
  });
  QObject::connect(worker, &QThread::finished, worker, &QObject::deleteLater);
  worker->start();
}

QStringList PluginV3Backend::archiveExtensions() const {
  return {"zip", "7z", "rar"};
}

QString PluginV3Backend::extractFromArchive(const QString &pathInArchive) {
  // The pipeline already extracted everything; hand out that file.
  if (installRoot_.isEmpty())
    return {};
  const QString path = QDir::cleanPath(installRoot_ + u'/' + pathInArchive);
  return path.startsWith(installRoot_ + u'/') && QFileInfo::exists(path) ? path
                                                                         : QString();
}

engine::InstallerOutcome PluginV3Backend::runInstallers(const fs::path &root,
                                                        const fs::path &archive,
                                                        const std::string &name) {
  using Result    = engine::InstallerOutcome::Result;
  using Installer = MOBase::IPluginInstaller;
  engine::InstallerOutcome out;
  if (!w_)
    return out;
  const bool reinstall = !w_->reinstall_archive_.isEmpty() &&
                         fs::path(w_->reinstall_archive_.toStdString()) == archive;
  w_->reinstall_archive_.clear();
  const auto checker =
      host_->organizer.gameFeatures()->gameFeature<MOBase::ModDataChecker>();
  if (!host_->hasInstallers() && !checker)
    return out;

  installRoot_ = QDir::cleanPath(qs(root));
  auto tree    = makeDiskTree({installRoot_});
  MOBase::GuessedValue<QString> chosen(qs(name));
  QString version;
  int nexusId = -1;
  host_->installation.forgetCreatedFiles();
  auto result = host_->install(chosen, tree, qs(archive), qs(w_->current_game_name_),
                               version, nexusId, reinstall);
  // No installer wanted it: the game's data checker may know where the data is.
  if (result == Installer::RESULT_NOTATTEMPTED && checker) {
    if (auto data = findDataRoot(makeDiskTree({installRoot_}), *checker)) {
      tree   = data;
      result = Installer::RESULT_SUCCESS;
    }
  }
  switch (result) {
  case Installer::RESULT_NOTATTEMPTED:
  case Installer::RESULT_MANUALREQUESTED:
    break;
  case Installer::RESULT_CANCELED:
    out.result = Result::Canceled;
    break;
  case Installer::RESULT_SUCCESS:
  case Installer::RESULT_SUCCESSCANCEL: {
    // Write the rearranged tree beside the extracted one, then swap contents.
    const QString staged = installRoot_ + QStringLiteral(".installed");
    QDir(staged).removeRecursively();
    out.result = Result::Failed;
    if (tree && writeTree(*tree, staged, host_->installation.createdFiles())) {
      std::error_code ec;
      for (const auto &entry : fs::directory_iterator(root, ec))
        fs::remove_all(entry.path(), ec);
      for (const auto &entry : fs::directory_iterator(staged.toStdString(), ec))
        fs::rename(entry.path(), root / entry.path().filename(), ec);
      if (!ec)
        out.result = Result::Installed;
    }
    QDir(staged).removeRecursively();
    out.name    = QString(chosen).toStdString();
    out.version = version.toStdString();
    break;
  }
  default:
    out.result = Result::Failed;
  }
  installRoot_.clear();
  return out;
}

// -- mappings outside the game folder

fs::path PluginV3Backend::externalLedger() const {
  return w_->current_instance_root_ / ".gmm_external_mappings";
}

void PluginV3Backend::applyExternalMappings() {
  if (!w_ || w_->current_instance_root_.empty())
    return;
  const QDir game(qs(w_->current_game_dir_));
  std::vector<engine::external_mappings::Mapping> out;
  for (const auto &m : host_->fileMappings()) {
    const QString relative = game.relativeFilePath(m.destination);
    if (!relative.startsWith(QLatin1String("..")) && !QDir::isAbsolutePath(relative))
      continue;
    out.push_back({m.source.toStdString(), m.destination.toStdString(), m.isDirectory,
                   m.createTarget});
  }
  // Documents and AppData live in the prefix; native games use the home folder.
  QString root = MOBase::gmm::winePrefix();
  if (root.isEmpty())
    root = QDir::homePath();
  for (const auto &problem : engine::external_mappings::apply(out, root.toStdString(),
                                                              externalLedger()))
    engine::Logger::instance().warn("Plugin mapping not applied: " + problem);
}

void PluginV3Backend::restoreExternalMappings() {
  if (w_ && !w_->current_instance_root_.empty() &&
      !engine::external_mappings::restore(externalLedger()))
    engine::Logger::instance().error("Some files mapped by plugins could not be restored; "
                                     "see " + externalLedger().string());
}

// -- change events

void PluginV3Backend::scheduleSync() {
  cache_.reset();
  if (!syncTimer_.isActive())
    syncTimer_.start();
}

QHash<QString, PluginV3Backend::ModState> PluginV3Backend::modStates() const {
  QHash<QString, ModState> out;
  const auto list = mods({});
  for (int i = 0; i < list.size(); ++i)
    out.insert(list[i].id, {i, list[i].enabled});
  return out;
}

QHash<QString, PluginV3Backend::PluginState> PluginV3Backend::pluginStates() const {
  QHash<QString, PluginState> out;
  for (const auto &p : plugins())
    out.insert(p.name, {p.priority, p.active});
  return out;
}

void PluginV3Backend::sync() {
  // A scan in progress is half a list; its end raises the signals again.
  if (!w_ || w_->loading_)
    return;
  auto &organizer     = host_->organizer;
  const auto instance = w_->current_instance_root_.string();
  const auto profile  = currentProfile();
  QStringList profileNames;
  for (const auto &p : profiles())
    profileNames << p.name;
  const auto now = modStates();

  // A scan or a different instance is a new list, not a batch of changes.
  if (instance != lastInstance_ || w_->mod_scan_generation_ != lastGeneration_) {
    lastInstance_   = instance;
    lastGeneration_ = w_->mod_scan_generation_;
    if (w_->running_process_pid_ <= 0 && !w_->launch_prep_pending_)
      restoreExternalMappings();  // left behind if GMM was closed mid-run
    lastMods_     = now;
    lastPlugins_  = pluginStates();
    lastProfiles_ = profileNames;
    lastProfile_  = profile;
    organizer.refreshed();
    return;
  }

  QStringList added, gone;
  for (const auto &p : profileNames)
    if (!lastProfiles_.contains(p))
      added << p;
  for (const auto &p : lastProfiles_)
    if (!profileNames.contains(p))
      gone << p;
  if (added.size() == 1 && gone.size() == 1) {
    organizer.profileRenamed(gone.first(), added.first());
  } else {
    for (const auto &p : added)
      organizer.profileCreated(p);
    for (const auto &p : gone)
      organizer.profileRemoved(p);
  }
  lastProfiles_ = profileNames;

  if (profile != lastProfile_) {
    const auto from = std::exchange(lastProfile_, profile);
    lastMods_       = now;
    organizer.profileChanged(from, profile);
    organizer.refreshed();
    return;
  }

  const auto before = std::exchange(lastMods_, now);
  std::map<QString, MOBase::IModList::ModStates> states;
  for (auto it = now.begin(); it != now.end(); ++it) {
    const auto old = before.find(it.key());
    if (old == before.end()) {
      if (auto *mod = organizer.mods.mod(it.key()))
        organizer.mods.installed(mod);
      continue;
    }
    if (old->priority != it->priority)
      organizer.mods.moved(it.key(), old->priority, it->priority);
    if (old->active != it->active)
      states[it.key()] = organizer.mods.state(it.key());
  }
  for (auto it = before.begin(); it != before.end(); ++it)
    if (!now.contains(it.key()))
      organizer.mods.removed(it.key());
  if (!states.empty())
    organizer.mods.stateChanged(states);
}

void PluginV3Backend::syncPlugins(bool refreshed) {
  if (!w_)
    return;
  const auto now    = pluginStates();
  const auto before = std::exchange(lastPlugins_, now);
  auto &list        = host_->organizer.plugins;
  if (refreshed) {
    host_->organizer.refreshed();
    return;
  }
  std::map<QString, MOBase::IPluginList::PluginStates> states;
  for (auto it = now.begin(); it != now.end(); ++it) {
    const auto old = before.find(it.key());
    if (old == before.end())
      continue;
    if (old->priority != it->priority)
      list.moved(it.key(), old->priority, it->priority);
    if (old->active != it->active)
      states[it.key()] = list.state(it.key());
  }
  if (!states.empty())
    list.stateChanged(states);
}

}  // namespace ui
