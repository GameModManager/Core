#include "ui/controllers/settings_controller.h"
#include "ui/controllers/downloads_controller.h"
#include "ui/controllers/launch_controller.h"
#include "ui/controllers/mod_list_controller.h"
#include "ui/controllers/tab_mode_controller.h"
#include "ui/settings/source_pages.h"
#include "ui/widgets/error_popup.h"

#include "engine/profile/profile.h"

#include <QApplication>
#include <QThread>
#include <QCheckBox>
#include <QDateTime>
#include <QFileDialog>
#include <QFileInfo>
#include <QHeaderView>
#include <QInputDialog>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QDesktopServices>
#include <QDialogButtonBox>
#include <QLabel>
#include <QLocalServer>
#include <QLocalSocket>
#include <QLocale>
#include <QMessageBox>
#include <QPushButton>
#include <QScrollArea>
#include <QUrl>
#include <QVBoxLayout>
#include <QProcess>
#include <QProcessEnvironment>
#include <QSplitter>
#include <QStatusBar>
#include <QTableWidget>
#include <QScopedValueRollback>
#include <QTimer>
#include <QToolBar>
#include <QTreeWidget>
#include <QUuid>
#include <QWhatsThis>
#include <algorithm>
#include <fstream>
#include <iterator>
#include <limits>
#include <vector>

#include "engine/events/event_bus.h"
#include "engine/instance/instance.h"
#include "engine/instance/instance_snapshot.h"
#include "platform/platform.h"
#include "engine/instance/instance_utils.h"
#include "engine/log/logger.h"
#include "engine/trace/trace_recorder.h"
#include "engine/uri/router.h"
#include "engine/util/fs_utils.h"
#include "engine/deploy/core.h"
#include "engine/deploy/interface.h"
#include "engine/deploy/overlay_fs_deploy.h"
#include "engine/deploy/symlink.h"
#include "engine/game/detect/game_detector.h"
#include "engine/game/registry/game_features/game_feature_registry.h"
#include "engine/game/registry/game_knowledge.h"
#include "engine/modpack/gmmpack/unpacker.h"
#include "engine/mod/meta/category_set_registry.h"
#include "engine/mod/overwrite/overwrite_utils.h"
#include "engine/pipeline/extract_stage.h"
#include "engine/pipeline/fomod_stage.h"
#include "engine/pipeline/install_stage.h"
#include "engine/pipeline/plugin_claim_stage.h"
#include "engine/plugin_host/category_factory.h"
#include "engine/plugin_host/plugin_loader.h"
#include "engine/pipeline/sync_stage.h"
#include "engine/sort/sorter/registry.h"
#include "engine/source/loverslab/provider.h"
#include "engine/source/nexus/provider.h"
#include "engine/source/managed_games.h"
#include "engine/source/steam/provider.h"
#include "ui/fomod/fomod_wizard_dialog.h"
#include "ui/game_selection/game_selection_widget.h"
#include "ui/instance_creation/instance_creation_wizard.h"
#include "ui/install/install_name_dialog.h"
#include "ui/install/layout_dialog.h"
#include "ui/install/password_prompt.h"
#include "ui/main_window/main_window.h"
#include "ui/modpack/export_wizard.h"
#include "ui/modpack/modpack_import_dialog.h"
#include "ui/modpack/modpack_install_wizard.h"
#include "ui/modpack/modpack_instance_dialog.h"
#include "ui/network/network_options_bridge.h"
#include "ui/nxm/collection_click.h"
#include "ui/nxm/nxm_ipc.h"
#include "ui/overwrite/query_overwrite_dialog.h"
#include "ui/panels/tab_panels.h"
#include "ui/widgets/web_link.h"
#include "ui/preview/preview_window.h"
#include "ui/settings/instance_settings.h"
#include "ui/settings/settings.h"
#include "ui/settings/settings_dialog.h"
#include "ui/theme/icon_manager.h"
#include "ui/theme/style_manager.h"
#include "ui/widgets/column_toggle_header.h"
#include "ui/widgets/console_panel.h"
#include "ui/widgets/debug_window.h"
#include "ui/widgets/exec_controls_bar.h"
#include "ui/widgets/file_dialog_memory.h"
#include "ui/widgets/game_path_banner.h"
#include "ui/widgets/instance_statistics_dialog.h"
#include "ui/widgets/instance_switcher_content_widget.h"
#include "ui/widgets/instance_switcher_dialog.h"
#include "ui/widgets/main_toolbar.h"
#include "ui/widgets/menu_bar.h"
#include "ui/widgets/mod_list_model.h"
#include "ui/widgets/mod_list_sort_proxy.h"
#include "ui/widgets/mod_table_view.h"
#include "ui/widgets/pipeline_window.h"
#include "ui/widgets/right_panel.h"
#include "ui/widgets/status_bar.h"
#include "ui/widgets/task_dialog.h"
#include "ui/workers/pipeline_worker.h"

#ifdef GMM_PLATFORM_LINUX
#include "engine/deploy/launch/overlay_launcher.h"
#endif
#include <QPointer>

namespace ui {

namespace {
  std::optional<engine::Instance::Paths> checked_paths(QWidget *parent,
                                                       const engine::Instance &inst) {
    auto paths = inst.resolved_paths();
    if (!paths)
      QMessageBox::warning(parent, QObject::tr("Invalid instance paths"),
                           QObject::tr("Cannot resolve the folder overrides in %1. "
                                       "Check the paths and environment variables.")
                               .arg(QString::fromStdString(inst.toml_path().string())));
    return paths;
  }

  bool load_paths(QWidget *parent, engine::Instance &inst,
                  engine::Instance::Paths &paths) {
    // A new instance can use defaults before its first configuration is written.
    std::error_code ec;
    if (!inst.read_toml() && (std::filesystem::exists(inst.toml_path(), ec) || ec)) {
      QMessageBox::warning(parent, QObject::tr("Error"),
                           QObject::tr("Failed to read %1")
                               .arg(QString::fromStdString(inst.toml_path().string())));
      return false;
    }
    auto resolved = checked_paths(parent, inst);
    if (!resolved)
      return false;
    paths = std::move(*resolved);
    return true;
  }

  // Key holding "the user changed a column's visibility from this tab's header
  // menu", beside that tab's saved header blob. Suffixing the tab text keeps it
  // out of the tab-name keys save_app_state() writes; the restore loop only ever
  // looks a tab's own name up, so the two cannot collide.
  QString columns_touched_key(const QString &tab_text) {
    return QStringLiteral("%1_columns_touched").arg(tab_text);
  }
}  // namespace

void show_plugin_discovery(QWidget *parent, engine::PluginLoader &loader) {
  using Kind = engine::DiscoveryResult::Kind;
  auto label = [](Kind kind) {
    switch (kind) {
    case Kind::Loaded: return QObject::tr("Loaded");
    case Kind::Disabled: return QObject::tr("Disabled");
    case Kind::Interrupted: return QObject::tr("Interrupted load");
    case Kind::Unavailable: return QObject::tr("Discovery unavailable");
    case Kind::Failed: return QObject::tr("Load failed");
    case Kind::AbiMismatch: return QObject::tr("Incompatible ABI");
    case Kind::DuplicateGame: return QObject::tr("Duplicate game support");
    case Kind::UnmetRequirement: return QObject::tr("Unmet requirement (still loaded)");
    }
    return QString();
  };
  if (parent) {
    if (auto *existing = parent->findChild<QDialog *>(QStringLiteral("__pluginDiscoveryDialog"))) {
      existing->show();
      existing->raise();
      existing->activateWindow();
      return;
    }
  }
  auto *dialog = new QDialog(parent);
  dialog->setObjectName(QStringLiteral("__pluginDiscoveryDialog"));
  dialog->setAttribute(Qt::WA_DeleteOnClose);
  dialog->setWindowTitle(QObject::tr("Plugin discovery"));
  dialog->resize(720, 480);
  auto *layout = new QVBoxLayout(dialog);
  auto *scroll = new QScrollArea(dialog);
  scroll->setWidgetResizable(true);
  auto *content = new QWidget(scroll);
  auto *rows = new QVBoxLayout(content);
  scroll->setWidget(content);
  layout->addWidget(scroll);
  const auto &results = loader.discovery();
  // Keep interrupted loads and failures visible above successful registrations.
  for (int group = 0; group < 3; ++group) {
    for (size_t i = 0; i < results.size(); ++i) {
      const auto &result = results[i];
      if ((result.kind == Kind::Interrupted ? 0 : result.kind == Kind::Loaded ? 2 : 1)
          != group)
        continue;
      auto *row = new QLabel(content);
      row->setTextFormat(Qt::PlainText);
      row->setWordWrap(true);
      row->setTextInteractionFlags(Qt::TextSelectableByMouse);
      const auto title = label(result.kind) + " — " + QString::fromStdString(result.path);
      row->setText(title + "\n" + QString::fromStdString(result.detail));
      rows->addWidget(row);
      if (result.retry) {
        auto *retry = new QPushButton(QObject::tr("Retry on next launch"), content);
        retry->setAutoDefault(false);
        rows->addWidget(retry, 0, Qt::AlignLeft);
        QObject::connect(retry, &QPushButton::clicked, dialog,
                         [retry, row, title, &loader, i] {
          if (!loader.retry_on_restart(i)) {
            QMessageBox::warning(retry, QObject::tr("Retry unavailable"),
                                 QObject::tr("Recovery state changed or is inaccessible."));
            return;
          }
          retry->setEnabled(false);
          row->setText(title + "\n" + QString::fromStdString(loader.discovery()[i].detail));
        });
      }
    }
  }
  rows->addStretch();
  auto *buttons = new QDialogButtonBox(QDialogButtonBox::Close, dialog);
  QObject::connect(buttons, &QDialogButtonBox::rejected, dialog, &QDialog::close);
  QObject::connect(dialog, &QDialog::finished, dialog, &QObject::deleteLater);
  layout->addWidget(buttons);
  dialog->show();
  dialog->raise();
  dialog->activateWindow();
}

void add_discovery_guidance(QWidget *parent, engine::PluginLoader *loader) {
  if (!loader || !parent->layout())
    return;
  auto *button = new QPushButton(QObject::tr("Missing a game? View plugin discovery"), parent);
  button->setAutoDefault(false);
  QObject::connect(button, &QPushButton::clicked, parent,
                   [parent, loader] { show_plugin_discovery(parent, *loader); });
  parent->layout()->setMenuBar(button);
}

void configure_instance_restart_dialog(TaskDialog &dlg, bool allow_continue) {
  dlg.title(QObject::tr("Restart GameModManager"))
      .main(QObject::tr("Restart GameModManager"))
      .content(
          QObject::tr("GameModManager must restart to finish configuration changes"))
      .icon(QMessageBox::Question)
      .add_button({QObject::tr("Restart"), "", QMessageBox::Yes});
  if (allow_continue) {
    // Only offered when the restart-on-switch setting is OFF: there a live
    // switch is the user's documented fallback. With the setting on, a live
    // switch is exactly what it exists to avoid, so the only alternative is
    // cancelling.
    dlg.add_button({QObject::tr("Continue"), QObject::tr("Some things might be weird."),
                    QMessageBox::No});
  } else {
    dlg.add_button({QObject::tr("Cancel"), "", QMessageBox::Cancel});
  }
}

SettingsController::SettingsController(MainWindow *w, QObject *parent)
    : QObject(parent), w_(w) {
  // Hand the Workarounds lists to the engine before anything can scan or
  // deploy, so the very first conflict scan and deploy already honour them.
  Settings::instance().apply_workarounds();
}

bool SettingsController::can_change_instance(bool allow_pause) const {
  return !switching_ && instance_available(allow_pause);
}

bool SettingsController::instance_available(bool allow_pause) const {
  if (w_->close_confirmed_ || w_->draining_pipeline_ || w_->downloads_->restart_pending())
    return false;
  if (w_->locked_pid_ >= 0) {
    QMessageBox::information(w_, tr("Game Running"),
                             tr("Stop the game before switching instances."));
    return false;
  }
  if (w_->install_pending_ || w_->install_instance_root_ ||
      w_->downloads_->handling_instance_work() ||
      (!allow_pause && (w_->downloads_->has_active_transfers() ||
                        w_->downloads_->has_pending_lookups()))) {
    QMessageBox::information(w_, tr("Instance in use"),
                             tr("Wait for installs and metadata lookups to finish and "
                                "pause active downloads before changing instances."));
    return false;
  }
  return true;
}

void SettingsController::set_game_info(const std::string &game_id,
                                       const std::string &game_display_name,
                                       const std::string &profile_name,
                                       const std::filesystem::path &game_dir,
                                       const std::filesystem::path &instance_root) {
  if (!can_change_instance(/*allow_pause=*/true))
    return;
  activate_live(game_id, game_display_name, profile_name, game_dir, instance_root);
}

bool SettingsController::activate_live(std::string game_id, std::string display_name,
                                       std::string profile, std::filesystem::path game_dir,
                                       std::filesystem::path root, std::string selected,
                                       std::optional<engine::Uri::NxmLink> pending) {
  if (!instance_available(/*allow_pause=*/true))
    return false;
  // A synchronous activation returns to the chooser, which queues the file.
  // If the chooser must unwind, its continuation owns the request instead.
  const bool deferred = w_->downloads_->has_active_transfers() ||
                        w_->downloads_->has_pending_lookups();

  // Keep the old tab and paths bound until its last callback has persisted.
  return w_->downloads_->pause_active_for_restart([=, this] {
    if (!instance_available(/*allow_pause=*/false))
      return false;
    QScopedValueRollback<bool> switching(switching_, true);
    if (pending && pending->expire && pending->expire <= QDateTime::currentSecsSinceEpoch()) {
      QMessageBox::information(w_, tr("NXM Download"), tr("This link has expired."));
      return false;
    }
    const auto previous_generation = instance_generation_;
    apply_game_info(game_id, display_name, profile, game_dir, root);
    if (instance_generation_ == previous_generation)
      return false;
    if (!selected.empty())
      engine::write_last_instance(selected);
    if (deferred && pending && w_->current_instance_root_ == root &&
        w_->current_game_id_ == game_id && w_->managed_games_ &&
        w_->managed_games_->is_managed(game_id))
      w_->downloads_->handle_nxm_download(*pending);
    return true;
  });
}

void SettingsController::apply_game_info(const std::string &game_id,
                                         const std::string &game_display_name,
                                         const std::string &profile_name,
                                         const std::filesystem::path &game_dir,
                                         const std::filesystem::path &instance_root) {
  auto instance = engine::Instance::from_root(instance_root);
  engine::Instance::Paths paths;
  if (!instance_root.empty() && !load_paths(w_, instance, paths))
    return;

  // Save while the outgoing root and its widgets are still paired.
  if (!w_->current_instance_root_.empty() && w_->current_instance_root_ != instance_root)
    save_app_state();

  ++w_->instance_generation_;
  // Invalidate credential reads suspended in a nested GUI event loop.
  ++instance_generation_;
  // Clear previous instance state before switching
  w_->console_->clear();
  w_->downloads_->hide_install_progress();
  w_->toolbar_->clear_exec_buttons();
  w_->toolbar_shortcut_paths_.clear();
  w_->right_panel_->exec_controls()->clear_executables();
  w_->nxm_links_.clear();
  w_->modl_links_.clear();
  w_->url_downloads_.clear();

  // The Data tab is the one right-panel tab that survives a switch (the
  // lazy tabs are deleted and rebuilt by set_game below): drop the previous
  // instance's rows here. Otherwise they stay visible until the new
  // instance's first conflict scan lands - and forever for a game-less
  // instance, whose recompute_conflicts() early-return never refreshes the
  // tab. clear_content() bumps the tab's build generation, so an in-flight
  // row build for the old instance is discarded when it lands. The conflict
  // registry belongs to the previous instance too: a refresh that runs
  // before the new scan lands would otherwise resolve the old game's paths
  // against the new instance's dirs.
  w_->last_conflict_registry_.clear();
  if (auto *data_tab = w_->right_panel_->data_tab())
    data_tab->clear_content();

  ++w_->launch_context_generation_;
  w_->current_game_id_       = game_id;
  w_->current_game_name_     = game_display_name;
  w_->current_profile_name_  = profile_name;
  w_->current_game_dir_      = game_dir;
  w_->current_instance_root_ = instance_root;
  w_->current_instance_      = std::move(instance);
  w_->instance_paths_        = std::move(paths);
  w_->conflict_cache_path_.clear();
  if (w_->tab_mode_)
    emit w_->tab_mode_->active_instance_changed();
  if (!instance_root.empty()) {
    // Per-instance category registry (categories.dat): user edits made in the
    // Categories dialog persist here.
    //
    // activate_game() is the whole of the per-game story: it drops whatever
    // the previous instance had and lays down THIS game's own - the
    // categories its plugin declared, plus its core category set (or
    // "Default"). The previous code cleared the factory and then picked a set
    // by hand, which is what let one game's instance show another game's
    // categories. A persisted categories.dat then replaces that wholesale,
    // because it is the user's own edited set for this instance; on first run
    // there is no file yet, so the activated set is written out.
    const std::string core_set =
        w_->knowledge_ ? w_->knowledge_->get(game_id, "core_category_set") : "";
    engine::Category::Factory::instance().activate_game(game_id, core_set);
    const auto dat_path = instance_root / "categories.dat";
    if (std::filesystem::exists(dat_path))
      engine::Category::Factory::instance().load(dat_path);
    else
      engine::Category::Factory::instance().save(dat_path);
    w_->conflict_cache_path_ = w_->cache_dir_path() / "conflict_cache.json";
  }

  // Interrupted output may be the only copy. Offer inspection, never replay
  // or delete it automatically. Include the cache used by older releases.
  if (!instance_root.empty()) {
    QTimer::singleShot(0, this, [this, instance_root]() {
      namespace fs = std::filesystem;
      if (instance_root != w_->current_instance_root_)
        return;
      const auto sessions = w_->current_instance_.output_sessions_dir(w_->current_game_dir_);
      const auto cache = w_->cache_dir_path();
      const auto legacy = cache.empty() ? fs::path{} : cache / "exec-output";
      for (const auto &dir : {sessions, legacy}) {
        std::error_code ec;
        if (!dir.is_absolute() || !fs::is_directory(fs::symlink_status(dir, ec)))
          continue;
        for (fs::directory_iterator it(dir, ec), end; !ec && it != end; it.increment(ec)) {
          const auto &path = it->path();
          if (path.filename().u16string().find(u"sess-") != 0 ||
              path == w_->output_session_scratch_ ||
              !fs::is_directory(it->symlink_status(ec)) || fs::is_empty(path, ec) || ec)
            continue;
          const auto folder = QString::fromStdU16String(dir.u16string());
          if (QMessageBox::question(
                  w_, tr("Recover launch output"),
                  tr("Launch output remains in %1. Open the folder to inspect and "
                     "copy any files you want to keep?").arg(folder)) == QMessageBox::Yes)
            QDesktopServices::openUrl(QUrl::fromLocalFile(folder));
          break;
        }
      }
    });
  }

  // The Overwrite folder may carry CI-duplicate directories (Meshes/ +
  // meshes/) left by an earlier session on the case-sensitive Linux fs: the
  // game's raw writes split one logical dir across casings. Fold them back
  // once per instance load (deferred so the switch is never blocked - it is
  // idempotent, a clean Overwrite costs one listing).
  if (!instance_root.empty() && w_->knowledge_ &&
      w_->knowledge_->get(w_->current_game_id_, "case_sensitive", "true") == "false") {
    auto ow = w_->overwrite_dir_path();
    QTimer::singleShot(0, this, [this, ow]() {
      if (engine::normalize_overwrite_casing(ow) > 0) {
        engine::Logger::instance().debug(
            "Overwrite: healed case-insensitive directory duplicates in " +
            ow.string());
      }
    });
  }

  // P5 (MO2 createOverwriteDirectories parity): pre-create the Overwrite
  // mapping root <overwrite>/<mods_subpath> so the game's first write finds
  // its target dir already present. Deferred + idempotent, never blocks load.
  if (!instance_root.empty() && w_->knowledge_) {
    auto ow_root    = w_->overwrite_dir_path();
    auto ow_subpath = w_->knowledge_->get(w_->current_game_id_, "mods_subpath", "");
    if (!ow_subpath.empty()) {
      auto mapping_root = ow_root / ow_subpath;
      QTimer::singleShot(0, this, [this, mapping_root]() {
        std::error_code ec;
        std::filesystem::create_directories(mapping_root, ec);
        if (ec) {
          engine::Logger::instance().warn(
              "Overwrite: failed to pre-create mapping root " + mapping_root.string() +
              ": " + ec.message());
        }
      });
    }
  }

  // Any in-flight conflict scan belongs to the previous instance: bump the
  // generation so its result is dropped when it lands, and discard queued
  // requests/invalidations for the old game. running_ stays true so the
  // worker thread never has more than one scan queued (they serialize on the
  // shared conflict cache file); the new game's first recompute queues behind
  // it and on_conflict_scan_finished() drains the queue on the stale result.
  w_->conflict_scan_generation_ = w_->conflict_scan_generation_ + 1;
  w_->conflict_scan_pending_    = false;
  w_->conflict_scan_pending_follow_ups_.clear();
  w_->conflict_scan_active_follow_ups_.clear();
  w_->conflict_invalidate_pending_.clear();
  // The same for any in-flight mod scan: it belongs to the previous
  // instance's mods dir, so its result must be dropped (load_mods_from_game
  // also bumps when it launches a fresh scan).
  w_->mod_scan_generation_ = w_->mod_scan_generation_ + 1;
  // Restore the persisted per-instance executable selection BEFORE the
  // combo is populated, so set_executables can land on it instead of
  // defaulting to the first real entry.
  restore_exec_selection();
  w_->update_title();

  // Game-path banner (Workspace-tnj): visible iff an instance is loaded but
  // has no game dir. Hidden again by any later load that carries a path.
  w_->game_path_banner_->set_instance_state(!instance_root.empty(), !game_dir.empty());

  // Populate the profile selector from the instance's profiles dir. Resolves
  // the startup profile: the passed-in name when it exists, else the saved
  // default profile, else the first profile (see
  // ModListController::refresh_profiles).
  w_->mod_list_->refresh_profiles();

  // (Loaded plugin list is logged once by PluginLoader::load_directory)

  // --- Always-run wiring (Workspace-tnj): everything below only needs the
  // instance root (read above) or the game id - never game_dir. It used to
  // sit behind the !game_dir.empty() guard, which silently disabled the whole
  // UI for game-less instances. ---
  w_->mod_list_->update_status_bar_for_game();

  // Rebuild right-panel tabs for this game. Tab existence is capability-
  // driven: an empty/unknown game id yields an empty panel (generic
  // capability registration is Workspace-efv); every wire_* call below
  // no-ops safely when its tab is absent.
  if (w_->plugin_loader_)
    w_->right_panel_->set_capabilities(&w_->plugin_loader_->capabilities());
  w_->right_panel_->set_game(w_->current_game_id_);

  // Restore the last selected right-panel tab for this instance (Issue
  // #21). current_instance_ was read from instance.toml above; empty or
  // unsupported values fall back to the first tab. A restored non-Data tab
  // is built here (it is the tab the user wants to see); all other tabs
  // stay "Loading..." placeholders until first selected (Workspace-j6ty).
  w_->right_panel_->restore_tab(w_->current_instance_.info().last_tab);

  // Lazy tabs (Workspace-j6ty): the Conflicts/Downloads/Saves/Plugins tabs
  // are built on first show and wired by the tab_materialized handler in
  // the MainWindow ctor - no eager wiring here. The Data tab is always
  // present, so it is wired directly.

  if (!game_dir.empty() && w_->knowledge_) {
    // Wire the freshly created Data tab: resolve real file paths and run
    // Open/Execute/Preview/Add-as-Executable/Mod Info/Hide from the
    // context menu, plus "Reveal in file manager" and refresh.
    w_->mod_list_->wire_data_tab();

    // Plugin-DB preload scans the game's plugin dirs and executable
    // detection needs the game dir - both stay gated on a real path.
    // (The Saves tab is wired when first shown; see tab_materialized.)
    w_->mod_list_->launch_plugin_db_preload();
    w_->launch_->load_executables();
    w_->launch_->populate_executables();
  }

  // Mod scan + install pipeline (Workspace-wk8): both work without a game
  // dir. ModScanWorker replaces the game-dir scan with the instance
  // mods-dir scan when game_dir is empty, and the install stages read the
  // archive and write into ctx.mods_dir (instance-owned) only. They need
  // an instance root + knowledge, never game_dir.
  if (w_->knowledge_ && !w_->current_instance_root_.empty()) {
    w_->mod_list_->load_mods_from_game();

    // Check if a sort provider is available for w_ game
    bool has_sort_provider =
        engine::Sorter::Registry::instance().get_provider(game_id) != nullptr;
    w_->menu_bar_->set_sort_available(has_sort_provider);

    // Configure pipeline for w_ game instance
    engine::PipelineContext ctx;
    ctx.game_dir = w_->current_game_dir_;
    ctx.mods_dir = w_->mods_dir_path();
    // Metadata format inside installed mod folders: MO2's meta.ini by
    // default, the game's XML file (Isaac's metadata.xml) if the game
    // registered the metadata_file hook.
    ctx.metadata_file =
        w_->knowledge_->get(w_->current_game_id_, "metadata_file", "meta.ini");
    // The file that means "this mod is disabled", resolved by the SAME
    // engine helper the scanner and the deploy filter use, so an overwriting
    // install can carry the sentinel out of the folder it is about to delete
    // instead of silently re-enabling a mod the user turned off.
    ctx.disable_mechanism =
        engine::disable_mechanism_for(*w_->knowledge_, w_->current_game_id_);
    // The game's declared data allow-lists (mod_valid_dirs / mod_valid_exts,
    // or a registered mod_data_checker feature) - the same resolution the mod
    // scanner uses, so the install layout decision reads one declaration and
    // the engine names no game's folders itself.
    ctx.data_checker = engine::data_checker_for(*w_->knowledge_, w_->current_game_id_);

    // When an install targets an existing mod folder, ask the user how to
    // proceed (Merge/Replace/Rename/Cancel) instead of silently replacing.
    // The pipeline runs on a worker thread; ask_overwrite marshals the
    // modal dialog onto the main thread. It also owns the "Keep Backup"
    // preference - the dialog opens on the remembered choice and stores the
    // answer - so nothing about backups is configured here.
    ctx.overwrite_query_cb = [this](const std::string &mod_name) {
      // The user dialog supersedes the progress popup (MO2 does the
      // same: the progress dialog is only visible while it can show
      // progress, not while a decision is pending).
      return w_->downloads_->run_install_prompt(
          [&] { return ui::ask_overwrite(QString::fromStdString(mod_name), w_); });
    };

    // A FOMOD archive opens the install wizard. It drives the
    // pipeline-owned FomodViewModel directly; ask_fomod marshals the modal
    // onto the main thread like ask_overwrite. Settings gate the
    // previous-choice restore and the image preview.
    ctx.fomod_query_cb =
        [this](const std::shared_ptr<engine::FomodViewModel> &view_model,
               const std::filesystem::path &content_root,
               const std::string &suggested_name, const std::string &previous_choices) {
          return w_->downloads_->run_install_prompt([&] {
            auto &s = Settings::instance();
            // FOMOD wizard behavior comes from the FomodInstaller plugin's
            // declared settings (register_settings_tab), which render inline
            // under Plugins > FOMOD Installer. Fall back to the legacy core
            // keys when the plugin isn't loaded.
            bool always_restore = s.always_restore_fomod_choices();
            bool show_images    = s.show_fomod_images();
            if (w_->plugin_loader_) {
              for (const auto &p : w_->plugin_loader_->plugins()) {
                if (p.settings_tab.title != "FOMOD")
                  continue;
                const QString basename = QString::fromStdString(
                    std::filesystem::path(p.path).filename().string());
                always_restore =
                    s.plugin_setting(basename, "Restore previous choices", "1") == "1";
                show_images = s.plugin_setting(basename, "Show FOMOD images", "1") == "1";
                break;
              }
            }
            return ui::ask_fomod(view_model, content_root, suggested_name,
                                 previous_choices, always_restore, show_images, w_);
          });
        };

    // Non-FOMOD installs confirm the mod name before copying (MO2's
    // SimpleInstallDialog). The suggested name is the Downloads-tab display
    // name (typically the Nexus name); the dialog's dropdown also offers a
    // cleaned archive-stem derivation and the full archive filename.
    // Canceling aborts the install.
    ctx.name_query_cb = [this](const std::string &suggested_name,
                               const std::string &archive_filename) {
      return w_->downloads_->run_install_prompt(
          [&] { return ui::ask_install_name(suggested_name, archive_filename, w_); });
    };

    // An encrypted archive asks for its password. ask_password marshals the
    // modal onto the main thread like ask_overwrite. Dismissing it returns
    // false, which cancels the install - no error is reported, and the
    // password is handed straight to the reader without being logged or
    // stored.
    ctx.passphrase_query_cb = [this](const std::string &archive_name,
                                     std::string &passphrase) {
      return w_->downloads_->run_install_prompt([&] {
        QString entered;
        if (!ui::ask_password(QString::fromStdString(archive_name), entered, w_))
          return false;
        passphrase = entered.toStdString();
        entered.clear();
        return true;
      });
    };

    // A wrong-layout archive asks which subtree maps onto the game's data
    // directory - MO2's InstallDialog, reached only after the silent peel and
    // the silent repair both found nothing. The checker is the one resolved
    // above, so the verdict on screen is the game's own answer rather than the
    // UI's guess; it is copied because the context outlives this function.
    // ask_layout marshals the modal onto the main thread like ask_overwrite and
    // returns cancel when the user backs out, which aborts the install with
    // nothing installed.
    auto layout_checker = ctx.data_checker;
    ctx.layout_query_cb = [this,
                           layout_checker](const std::filesystem::path &content_root,
                                           const std::string &data_prefix,
                                           const std::string &archive_name) {
      return w_->downloads_->run_install_prompt([&] {
        return ui::ask_layout(content_root, data_prefix, archive_name, layout_checker,
                              w_);
      });
    };

    // Set up deploy strategy. The effective strategy (per-instance
    // instance.toml override, else the game plugin's knowledge default) is
    // the single source of truth for the launch path and the Deploy
    // Management selector; report it here so the startup log matches the
    // configured strategy instead of the host's overlay capability.
    // Snapshot the game knowledge with a null guard (same pattern as the
    // launch path) so a missing knowledge registry degrades to defaults
    // instead of dereferencing null.
    engine::GameKnowledge knowledge =
        w_->knowledge_ ? *w_->knowledge_ : engine::GameKnowledge();
    const std::string deploy_strategy_name = engine::effective_deploy_strategy(
        w_->current_instance_root_, knowledge, w_->current_game_id_);
    ctx.deploy_prefix = knowledge.get(w_->current_game_id_, "deploy_prefix", "Data");
    auto inc_id = knowledge.get(w_->current_game_id_, "deploy_include_mod_id", "false");
    ctx.deploy_include_mod_id = (inc_id == "true");
    bool case_sensitive =
        knowledge.get(w_->current_game_id_, "case_sensitive", "true") != "false";
    ctx.case_sensitive = case_sensitive;
    ctx.profile_enabled = [this, root = w_->current_instance_root_](
                              const std::string &folder) {
      std::optional<bool> enabled;
      // The active profile can change while the overwrite dialog is open.
      // Resolve it on the GUI thread, including any pending modlist writes.
      auto lookup = [&] {
        if (w_->current_instance_root_ != root || !w_->active_profile_)
          return;
        for (const auto &entry : w_->active_profile_->mods()) {
          if (!entry.foreign && entry.mod_id == folder) {
            enabled = entry.enabled;
            return;
          }
        }
      };
      if (QThread::currentThread() == w_->thread())
        lookup();
      else
        QMetaObject::invokeMethod(w_, lookup, Qt::BlockingQueuedConnection);
      return enabled;
    };
    std::unique_ptr<Deploy::Interface> deploy_strategy;
    std::string deploy_strategy_label;
#ifdef GMM_PLATFORM_LINUX
    if (deploy_strategy_name == engine::kDeployStrategyOverlayFs &&
        Deploy::Core::overlay_supported(w_->overwrite_dir_path())) {
      // OverlayFS: deploy symlinks into staging dir (not game_dir)
      auto staging    = w_->current_instance_root_ / ".gmm_staging";
      ctx.staging_dir = staging;
      deploy_strategy =
          Deploy::Core::create(deploy_strategy_name, case_sensitive, staging);
      w_->staging_dir_ = staging;
    } else
#endif
    {
      deploy_strategy = Deploy::Core::create(deploy_strategy_name, case_sensitive);
    }
    deploy_strategy_label = Deploy::Core::label(deploy_strategy_name);
    engine::Logger::instance().info("Deploy strategy: " + deploy_strategy_label);
    ctx.deploy_strategy = deploy_strategy.get();

    // Build the install pipeline from the 3-stage template.  A plugin
    // stage claim (StageRegistry) wins over the core implementation for
    // the same stage name; stages with no implementation at all stay out
    // of the pipeline and render as "Not implemented" in the pipeline
    // window.  Installs are intentionally download-free: they unpack the
    // already-downloaded archive and copy it into the mods folder, with a
    // FOMOD-detection branch that aborts with a warning until FOMOD
    // installers are supported.
    auto claim_for =
        [this](const std::string &stage_name) -> std::optional<engine::StageClaim> {
      if (!w_->plugin_loader_)
        return std::nullopt;
      std::optional<engine::StageClaim> best;
      for (const auto &c : w_->plugin_loader_->stage_registry().claims()) {
        if (c.stage_name != stage_name)
          continue;
        // An empty game_id is a wildcard claim matching any game; at equal
        // priority a game-specific claim wins over a wildcard.
        const bool wildcard = c.game_id.empty();
        if (!wildcard && c.game_id != w_->current_game_id_)
          continue;
        if (!best) {
          best = c;
        } else if (c.priority > best->priority ||
                   (c.priority == best->priority && best->game_id.empty() &&
                    !wildcard)) {
          best = c;
        }
      }
      return best;
    };

    std::vector<
        std::pair<const char *, std::function<std::unique_ptr<engine::Stage>()>>>
        core_makers = {
            {"Extract",
             [] {
               return std::make_unique<engine::ExtractStage>();
             }},
            {"Fomod",
             [] {
               return std::make_unique<engine::FomodStage>();
             }},
            {"Install",
             [] {
               return std::make_unique<engine::InstallStage>();
             }},
        };
    static const char *kInstallStages[] = {
        "Extract",
        "Fomod",
        "Install",
    };

    auto pipeline = std::make_unique<engine::Pipeline>();
    pipeline->set_context(ctx);
    pipeline->set_flow_id("install");

    std::vector<engine::TraceStage> flow_stages;
    flow_stages.reserve(3);
    for (const char *stage_name : kInstallStages) {
      auto claim = claim_for(stage_name);
      std::unique_ptr<engine::Stage> impl;
      std::string origin = "core";

      if (claim) {
        impl = std::make_unique<engine::PluginClaimStage>(stage_name, claim->plugin_id,
                                                          claim->handler);
        origin = claim->plugin_id;
      } else {
        for (const auto &[name, maker] : core_makers) {
          if (std::strcmp(name, stage_name) == 0) {
            impl = maker();
            break;
          }
        }
      }

      engine::TraceStage ts;
      ts.name        = stage_name;
      ts.origin      = origin;
      ts.implemented = (impl != nullptr);
      if (impl)
        ts.description = impl->description();
      flow_stages.push_back(std::move(ts));
      if (impl)
        pipeline->add_stage(std::move(impl));
    }
    engine::TraceRecorder::instance().declare_flow("install", "Mod install pipeline",
                                                   std::move(flow_stages));

    if (auto *worker = w_->pipeline_worker()) {
      worker->set_pipeline(std::move(pipeline));
      worker->set_context(ctx);
    }

    // Keep strategy alive for the lifetime of w_ session
    w_->deploy_strategy_ = std::move(deploy_strategy);
  } else {
    // No knowledge registry or no instance loaded. Any in-flight mod
    // scan's result was just dropped by the generation bump above, so
    // clear the loading flag it would otherwise leave stuck.
    w_->loading_ = false;
  }

  // The download flow is fetch-only (downloads are decoupled from
  // installs); PipelineWorker::download_mod runs it.
  engine::TraceRecorder::instance().declare_flow(
      "download", "Mod download",
      {
          {"Fetch", "core",
           "Downloads the archive into the instance downloads dir "
           "(pause/resume supported)"},
      });

  // Declare the sort + launch flows eagerly too - the pipeline window
  // must show the full stage list (and who provides what) before either
  // flow has ever run.  sort_mods()/launch_with_executable() only
  // begin_flow() at run time.
  engine::TraceRecorder::instance().declare_flow(
      "sort", "Auto-sort",
      {
          {"Gather mod info", "core",
           "Collects folder names, display names and workshop IDs from the "
           "mod list"},
          {"Run sort provider", "core", "Invokes the game's registered sort provider"},
          {"Apply order", "core", "Reorders the mod list per the provider's result"},
          {"Save order", "core", "Writes the new load order to disk"},
      });
  engine::TraceRecorder::instance().declare_flow(
      "launch", "Game launch",
      {
          {"Sync disk order", "core",
           "Writes the UI's load order to disk before launch"},
          {"Prepare launch environment", "core",
           "Sets up the overlay / Proton environment and deploys enabled "
           "mods"},
          {"Launch executable", "core",
           "Starts the game through the launch tier chain"},
          {"Monitor process", "core",
           "Watches the running game and captures writes on exit"},
      });

  // Populate Tools menu with game-specific tools (game_id-keyed registry
  // lookup - works without a game dir).
  if (w_->plugin_loader_) {
    w_->menu_bar_->update_tools_for_game(
        w_->current_game_id_,
        w_->plugin_loader_->tool_registry().tools_for_game(w_->current_game_id_));
  }

  // Prompt to register this game for nxm:// handling if not already managed
  // (self-guards on an empty game id).
  prompt_nxm_registration();

  // Restore saved app state now that w_->current_instance_root_ is known
  restore_app_state();

  // Sync process tree checkbox/tree with restored state (overlay was created
  // before restore)
  if (w_->process_tree_checkbox_)
    w_->process_tree_checkbox_->setChecked(w_->show_process_tree_);
  if (w_->process_tree_)
    w_->process_tree_->setVisible(w_->show_process_tree_);

  // The Downloads tab is wired (manifest, downloads dir + watchdog, signal
  // connections) by wire_downloads_tab() when the tab is first built
  // (tab_materialized), not here.

  // Show debug window if debugging.enabled flag exists
  if (!w_->current_instance_root_.empty()) {
    auto flag = w_->current_instance_root_ / "debugging.enabled";
    if (std::filesystem::exists(flag)) {
      if (!w_->debug_window_) {
        w_->debug_window_ = create_debug_window();
      }
      // Rebind the cached instance root / game id / display name every
      // time set_game_info runs, regardless of whether the window is
      // currently shown. switch_to_instance() can replace the active
      // instance while the debug window is hidden; the next showEvent
      // then renders the correct Paths/Info. rebind_for_instance() also
      // calls refresh_populated() so an already-visible window reflects
      // the new instance immediately.
      w_->debug_window_->rebind_for_instance(
          w_->current_instance_root_, w_->current_game_id_, w_->current_game_name_);
      // active_profile_ may have changed since the last populate (the
      // profile combo refreshes late in this method, and an instance
      // switch replaces it outright). Re-bind unconditionally: guarding
      // on non-null would leave the panel holding the previous
      // instance's freed ProfileManager.
      w_->debug_window_->set_active_profile(w_->active_profile_.get());
      // Re-bind the late current Instance so any per-instance overrides
      // apply. The pointer inside DebugWindow already tracks
      // w_->current_instance_ (see create_debug_window), so this is a
      // no-op for that field but it triggers a populate_paths() refresh.
      w_->debug_window_->set_current_instance(&w_->current_instance_);
      w_->debug_window_->show();
      w_->debug_window_->raise();
    } else if (w_->debug_window_) {
      w_->debug_window_->hide();
    }
  }

  refresh_recent_instances();

  // Self-heal the OS-level nxm:// handler once per session, after the window
  // is shown (deferred so the modal doesn't appear mid-construction).
  QTimer::singleShot(0, this, &SettingsController::ensure_nxm_handler_default);
}

void SettingsController::setup_menu_bar() {
  w_->menu_bar_ = new AppMenuBar(w_);
  w_->menu_bar_->setContextMenuPolicy(Qt::PreventContextMenu);
  w_->setMenuWidget(w_->menu_bar_);
}

void SettingsController::connect_menu_actions() {
  // --- File ---
  connect(w_->menu_bar_, &AppMenuBar::new_instance_requested, this, [this]() {
    w_->tab_mode_->route_instance_switcher();
  });
  connect(w_->menu_bar_, &AppMenuBar::open_instance_requested, this, [this]() {
    w_->tab_mode_->route_instance_switcher();
  });
  connect(w_->menu_bar_, &AppMenuBar::recent_instance_selected, this,
          [this](const QString &name) {
            switch_to_instance(name);
          });
  connect(w_->menu_bar_, &AppMenuBar::import_mods_requested, this, [this]() {
    if (w_->current_instance_root_.empty())
      return;
    const QStringList paths = QFileDialog::getOpenFileNames(
        w_, tr("Import Mod Archives"),
        FileDialogMemory::start_dir("import-mod-archives", QString()),
        tr("Archives (*.zip *.7z *.rar *.tar *.gz);;All files (*)"));
    // getOpenFileNames has no single-file wrapper; record the chosen folder so
    // the next import opens there.
    if (!paths.isEmpty())
      FileDialogMemory::remember("import-mod-archives",
                                 QFileInfo(paths.first()).absolutePath());
    if (paths.isEmpty())
      return;
    w_->mod_list_->import_archives(paths);
  });
  connect(w_->menu_bar_, &AppMenuBar::export_mods_requested, this, [this]() {
    w_->mod_list_->export_modlist();
  });
  connect(w_->menu_bar_, &AppMenuBar::import_modpack_requested, this, [this]() {
    import_modpack();
  });
  connect(w_->menu_bar_, &AppMenuBar::export_modpack_requested, this, [this]() {
    export_modpack();
  });
  // Ctrl+N: open the selected mod's page on whichever site it came from. The
  // controller holds the selection and the per-source URL rules; no-op when
  // nothing resolvable is selected.
  connect(w_->menu_bar_, &AppMenuBar::mod_source_page_requested, this, [this]() {
    w_->mod_list_->visit_selected_mod_source();
  });
  connect(w_->menu_bar_, &AppMenuBar::settings_requested, w_->tab_mode_.get(),
          &TabModeController::route_settings);
  // Exit runs the real close path (tray Quit does the same) so the download
  // manifest, app state and mod order are saved and active downloads are
  // confirmed first. quitting_ short-circuits the hide-to-tray decision.
  connect(w_->menu_bar_, &AppMenuBar::exit_requested, this, [this]() {
    w_->quitting_ = true;
    w_->close();
  });

  // --- Edit ---
  connect(w_->menu_bar_, &AppMenuBar::select_all_requested, this, [this]() {
    w_->mod_view_->selectAll();
  });
  connect(w_->menu_bar_, &AppMenuBar::deselect_all_requested, this, [this]() {
    w_->mod_view_->clearSelection();
  });
  connect(w_->menu_bar_, &AppMenuBar::enable_selected_requested, this, [this]() {
    w_->mod_list_->toggle_selected_mods(true);
  });
  connect(w_->menu_bar_, &AppMenuBar::disable_selected_requested, this, [this]() {
    w_->mod_list_->toggle_selected_mods(false);
  });
  connect(w_->menu_bar_, &AppMenuBar::priority_up_requested, this, [this]() {
    w_->mod_list_->priority_move_selected(-1);
  });
  connect(w_->menu_bar_, &AppMenuBar::priority_down_requested, this, [this]() {
    w_->mod_list_->priority_move_selected(+1);
  });

  // --- View ---
  connect(w_->menu_bar_, &AppMenuBar::toggle_toolbar, this, [this](bool visible) {
    w_->toolbar_area_->setVisible(visible);
  });
  connect(w_->menu_bar_, &AppMenuBar::toggle_status_bar, this, [this](bool visible) {
    w_->statusBar()->setVisible(visible);
  });
  connect(w_->menu_bar_, &AppMenuBar::toggle_console, this, [this](bool visible) {
    if (visible) {
      w_->console_splitter_->setSizes({700, 200});
    } else {
      w_->console_splitter_->setSizes({700, 0});
    }
  });
  // MO2 actionMainMenuToggle. This hides the bar and nothing else: an Alt key
  // release brings it back (MainWindow::keyReleaseEvent, MO2
  // mainwindow.cpp:4054) and re-checks the View entry there.
  connect(w_->menu_bar_, &AppMenuBar::toggle_menu_bar, this, [this](bool visible) {
    w_->menu_bar_->setVisible(visible);
  });
  connect(w_->menu_bar_, &AppMenuBar::pipeline_requested, w_->tab_mode_.get(),
          &TabModeController::route_pipeline);
  connect(w_->status_bar_, &StatusBar::pipeline_clicked, w_->tab_mode_.get(),
          &TabModeController::route_pipeline);
  connect(w_->menu_bar_, &AppMenuBar::refresh_requested, this, [this]() {
    if (w_->current_game_id_.empty())
      return;
    w_->mod_list_->load_mods_from_game();
  });

  connect(w_->menu_bar_, &AppMenuBar::icon_size_requested, this, [this](int size) {
    w_->icon_size_ = size;
    w_->toolbar_area_->setIconSize(QSize(size, size));
    w_->toolbar_->set_icon_size(size);
  });

  // Apply the display mode only to the buttons owned by the main toolbar.
  // Other tool buttons (profile, status, dialogs, etc.) have their own layout
  // and should keep their explicit presentation.
  connect(w_->menu_bar_, &AppMenuBar::tool_button_style_requested, this,
          [this](int style) {
            w_->toolbar_->set_tool_button_style(
                static_cast<Qt::ToolButtonStyle>(style));
          });

  // Transparency checkerboard for image previews: persist the choice and
  // apply it to the open preview window (ImageViewer instances pick it up
  // from Settings on their next open()).
  w_->menu_bar_->set_checkerboard_style(Settings::instance().checkerboard_style());
  connect(w_->menu_bar_, &AppMenuBar::checkerboard_style_requested, this,
          [this](int style) {
            Settings::instance().set_checkerboard_style(style);
            if (w_->preview_window_)
              w_->preview_window_->set_checkerboard_style(style);
          });

  // --- Tools ---
  // Tools > Tool Plugins: MO2 opens its plugin list from Ctrl+I, here the list
  // is the right panel's Plugins tab.
  connect(w_->menu_bar_, &AppMenuBar::tool_plugins_requested, this, [this]() {
    w_->right_panel_->show_plugins_tab();
  });
  // MO2's Ctrl+P Profiles opens the profile manager, Ctrl+E Modify Executables
  // the executable editor. Both route through the controller that owns them.
  connect(w_->menu_bar_, &AppMenuBar::profiles_requested, this, [this]() {
    w_->mod_list_->open_profile_manager();
  });
  connect(w_->menu_bar_, &AppMenuBar::executables_requested, w_->tab_mode_.get(),
          &TabModeController::route_exec_entry);
  // --- Run ---
  // MO2's Run menu (mainwindow.cpp:755-795) mirrors the pinned executable
  // shortcuts. The toolbar already holds each one's resolved path, title and
  // icon, so the menu bar reads them straight off it when it opens.
  w_->menu_bar_->set_run_menu_provider([w = w_]() {
    QList<RunMenuEntry> entries;
    const auto pinned = w->toolbar_->exec_shortcuts();
    entries.reserve(pinned.size());
    for (const auto &s : pinned)
      entries.append(RunMenuEntry{s.path, s.title, s.icon});
    return entries;
  });
  connect(w_->menu_bar_, &AppMenuBar::run_requested, this,
          [this](const QString &rel_path) {
            w_->launch_->launch_toolbar_shortcut(rel_path);
          });
  connect(
      w_->menu_bar_, &AppMenuBar::tool_requested, this,
      [this](const QString &tool_id, const QString &game_id) {
        if (!w_->plugin_loader_)
          return;
        auto *tool = w_->plugin_loader_->tool_registry().get_tool(
            game_id.toStdString(), tool_id.toStdString());
        if (!tool) {
          engine::Logger::instance().warn("Tool not found: " + tool_id.toStdString() +
                                          " for game: " + game_id.toStdString());
          return;
        }
        engine::Logger::instance().debug("Running tool: " + tool_id.toStdString() +
                                         " for game: " + game_id.toStdString());
        // MO2 routes a throwing tool to a report instead of letting it
        // unwind through the Qt slot (registerPluginTool's queued lambda,
        // mainwindow.cpp:1510-1522): an exception that escapes into Qt
        // terminates the process, so one buggy plugin tool would take the
        // whole manager down over a single click.
        try {
          if (tool_id == QStringLiteral("loot")) {
            // LOOT is an advisory tool the engine drives itself: build a
            // Sorter::Loot::Request from the current plugin DB and run
            // gmm_lootcli off the UI thread (PLAN.md §7.1).
            w_->mod_list_->run_loot_sort();
            return;
          }
          if (tool->invoke_fn) {
            tool->invoke_fn(tool->invoke_user_data);
          } else {
            // Fallback: try launching the executable
            for (const auto &path : tool->search_paths) {
              auto exe_path = std::filesystem::path(path) / tool->executable_name;
              std::error_code ec;
              if (std::filesystem::exists(exe_path, ec)) {
                QProcess::startDetached(QString::fromStdString(exe_path.string()),
                                        QStringList());
                return;
              }
            }
            engine::Logger::instance().warn("Tool executable not found: " +
                                            tool->executable_name);
          }
        } catch (const std::exception &e) {
          report_error(
              tr("Plugin \"%1\" failed: %2").arg(tool_id, QString::fromUtf8(e.what())),
              w_);
        } catch (...) {
          report_error(tr("Plugin \"%1\" failed").arg(tool_id), w_);
        }
      });

  // --- Help ---
  // "Help on UI" and the link entries are pure Qt: What This mode and a
  // browser hand-off, no app state involved.
  connect(w_->menu_bar_, &AppMenuBar::help_on_ui_requested, this, []() {
    QWhatsThis::enterWhatsThisMode();
  });
  connect(w_->menu_bar_, &AppMenuBar::open_url_requested, this, [](const QString &url) {
    WebLink::open(url);
  });
  connect(w_->menu_bar_, &AppMenuBar::about_requested, this, [this]() {
    QMessageBox::about(w_, tr("About GameModManager"),
                       "<h3>GameModManager</h3>"
                       "<p>Version " VERSION "</p>"
                       "<p>" +
                           tr("Cross-platform game mod manager with multi-repo "
                              "plugin support.") +
                           "</p>"
                       "<p><b>" +
                           tr("Third-party components") +
                           "</b><br>"
                           "7-Zip 26.03 - Copyright &copy; 1999-2026 Igor "
                           "Pavlov. Licensed under the GNU Lesser General Public "
                           "License, version 2.1 or later, except for the "
                           "RAR-related sources (CPP/7zip/Compress/Rar*), which "
                           "additionally carry the unRAR license restriction: the "
                           "RAR decompression code may not be used to develop a "
                           "RAR (WinRAR) compatible archiver. The full license "
                           "text ships in the <tt>LICENSE</tt> file of the "
                           "source distribution and at "
                           "<a href=\"https://www.7-zip.org\">7-zip.org</a>.</p>");
  });
  connect(w_->menu_bar_, &AppMenuBar::about_qt_requested, this, [this]() {
    QMessageBox::aboutQt(w_, tr("About Qt"));
  });
  connect(w_->menu_bar_, &AppMenuBar::instance_statistics_requested,
          w_->tab_mode_.get(), &TabModeController::route_stats);
  // Help > Debug Panel toggles the dock-widget debug panel. There is no
  // other menu entry for it (the Settings > Diagnostics button and the
  // Konami code call show_debug_window() directly).
  connect(w_->menu_bar_, &AppMenuBar::debug_panel_requested, this, [this]() {
    if (!w_->debug_window_) {
      w_->debug_window_ = create_debug_window();
    }
    w_->debug_window_->toggle_visible();
  });
}

void SettingsController::save_app_state() {
  auto path = w_->app_state_path();
  if (path.empty())
    return;

  std::ofstream out(path, std::ios::binary);
  if (!out)
    return;

  // Write window geometry + state
  auto geo       = w_->saveGeometry().toBase64();
  auto win_state = w_->saveState().toBase64();
  auto main_split =
      w_->main_splitter_ ? w_->main_splitter_->saveState().toBase64() : QByteArray();
  auto console_split = w_->console_splitter_
                           ? w_->console_splitter_->saveState().toBase64()
                           : QByteArray();
  auto header_state  = w_->mod_view_ && w_->mod_view_->header()
                           ? w_->mod_view_->header()->saveState().toBase64()
                           : QByteArray();

  auto write_ba = [&](const QByteArray &ba) {
    uint32_t len = static_cast<uint32_t>(ba.size());
    out.write(reinterpret_cast<const char *>(&len), sizeof(len));
    if (len > 0)
      out.write(ba.constData(), len);
  };

  write_ba(geo);
  write_ba(win_state);
  write_ba(main_split);
  write_ba(console_split);
  write_ba(header_state);

  // Save right panel table header states (column widths, order, visibility)
  QJsonObject header_states;
  if (w_->right_panel_) {
    auto *tw = w_->right_panel_->tab_widget();
    for (int i = 0; i < tw->count(); ++i) {
      auto *tab   = tw->widget(i);
      auto *table = tab->findChild<QTableWidget *>();
      if (table && table->horizontalHeader()) {
        auto state = table->horizontalHeader()->saveState().toBase64();
        if (!state.isEmpty()) {
          header_states[tw->tabText(i)] = QString::fromUtf8(state);
        }
        // A saved blob says which columns are visible, not whether the user
        // asked for that, so a header whose menu they used is flagged
        // separately. restore_app_state re-applies the default-hidden set to
        // an unflagged header, which is what lets a changed default reach a
        // user who already has a saved blob without overwriting a choice they
        // made deliberately.
        if (auto *toggle_header =
                qobject_cast<ui::ColumnToggleHeaderView *>(table->horizontalHeader()))
          header_states[columns_touched_key(tw->tabText(i))] =
              toggle_header->has_user_visibility_choice();
      }
    }
  }
  header_states["_process_tree_visible"] = w_->show_process_tree_;
  header_states["icon_size"]             = w_->icon_size_;
  if (w_->right_panel_ && w_->right_panel_->exec_controls()) {
    auto cur_exec = w_->right_panel_->exec_controls()->current_executable();
    if (!cur_exec.isEmpty())
      header_states["selected_exec"] = cur_exec;
  }
  // Match read_ba() below: every block in w_ file is stored base64.
  // (Historical note: w_ used to be written raw while read_ba() decoded
  // fromBase64, which silently corrupted the whole extra block - selected
  // executable, icon size, and right-panel header states never restored.)
  QByteArray extra =
      QJsonDocument(header_states).toJson(QJsonDocument::Compact).toBase64();
  write_ba(extra);
}

void SettingsController::restore_app_state() {
  auto path = w_->app_state_path();
  if (!std::filesystem::exists(path))
    return;

  std::ifstream in(path, std::ios::binary);
  if (!in)
    return;

  auto read_ba = [&]() -> QByteArray {
    uint32_t len = 0;
    if (!in.read(reinterpret_cast<char *>(&len), sizeof(len)) || len == 0)
      return {};
    std::vector<char> buf(len);
    if (!in.read(buf.data(), len))
      return {};
    return QByteArray::fromBase64(QByteArray(buf.data(), len));
  };

  auto geo           = read_ba();
  auto win_state     = read_ba();
  auto main_split    = read_ba();
  auto console_split = read_ba();
  auto header_state  = read_ba();
  (void)header_state;  // mod-list header layout is NOT restored from disk:
                       // a state saved with a different column count shifts
                       // the old layout (Stretch/Interactive) onto the wrong
                       // columns. The header always uses the setup in
                       // setup_mod_view() instead.

  if (!geo.isEmpty())
    w_->pending_geometry_ = geo;
  if (!win_state.isEmpty())
    w_->restoreState(win_state);
  if (w_->main_splitter_ && !main_split.isEmpty())
    w_->main_splitter_->restoreState(main_split);
  if (w_->console_splitter_ && !console_split.isEmpty())
    w_->console_splitter_->restoreState(console_split);

  // Restore right panel table header states (column widths, order, visibility)
  auto obj = read_app_state_extra();
  if (!obj.isEmpty() && w_->right_panel_) {
    // Restore process tree visibility (prefixed with _ to avoid tab-name
    // collision)
    if (obj.contains("_process_tree_visible"))
      w_->show_process_tree_ = obj["_process_tree_visible"].toBool();
    // Restore toolbar icon size (Small/Medium/Large)
    if (obj.contains("icon_size")) {
      w_->icon_size_ = obj["icon_size"].toInt(24);
      w_->menu_bar_->set_icon_size(w_->icon_size_);
      if (w_->toolbar_area_)
        w_->toolbar_area_->setIconSize(QSize(w_->icon_size_, w_->icon_size_));
      if (w_->toolbar_)
        w_->toolbar_->set_icon_size(w_->icon_size_);
    }
    auto *tw = w_->right_panel_->tab_widget();
    for (int i = 0; i < tw->count(); ++i) {
      auto key = tw->tabText(i);
      if (!obj.contains(key))
        continue;
      auto *tab   = tw->widget(i);
      auto *table = tab->findChild<QTableWidget *>();
      if (table && table->horizontalHeader()) {
        auto state = QByteArray::fromBase64(obj[key].toString().toUtf8());
        if (!state.isEmpty())
          table->horizontalHeader()->restoreState(state);
        // A header the user has toggled is left exactly as saved. One they
        // never touched is a record of a shipped default, so a changed
        // default still applies to it - and is re-seeded on the header so the
        // flag survives this session's own save.
        const bool columns_touched =
            obj.value(columns_touched_key(key)).toBool();
        if (auto *toggle_header =
                qobject_cast<ui::ColumnToggleHeaderView *>(table->horizontalHeader()))
          if (columns_touched)
            toggle_header->note_user_visibility_choice();
        // Re-apply desired stretch modes so restoreState
        // doesn't permanently override them from old sessions
        if (key == "Data") {
          auto *h = table->horizontalHeader();
          h->setStretchLastSection(false);
          h->setSectionResizeMode(0, QHeaderView::Stretch);
          h->setSectionResizeMode(1, QHeaderView::Interactive);
          h->setSectionResizeMode(2, QHeaderView::Interactive);
        } else if (key == "Downloads") {
          // One entry per DownloadsTab::Column - restoreState does not carry
          // resize modes, so a column added without a line here comes back
          // with the stale mode from the section it inherits.
          auto *h = table->horizontalHeader();
          h->setStretchLastSection(false);
          h->setSectionResizeMode(0, QHeaderView::Stretch);
          for (int c = 1; c < ui::DownloadsTab::ColumnCount; ++c)
            h->setSectionResizeMode(c, QHeaderView::Interactive);
          // Two reasons to re-apply the default-hidden set after the restore.
          // A state saved before a column existed carries no opinion on it,
          // and Qt leaves such a section visible. And a state saved under the
          // previous default records that default's visibility, which is not
          // a choice the user made - unless they have used the menu, in which
          // case the saved flags are theirs and stay.
          if (!columns_touched)
            ui::DownloadsTab::apply_default_hidden_columns(table);
        }
      }
    }
  }
}

QJsonObject SettingsController::read_app_state_extra() const {
  QJsonObject empty;
  auto path = w_->app_state_path();
  if (!std::filesystem::exists(path))
    return empty;
  std::ifstream in(path, std::ios::binary);
  if (!in)
    return empty;

  auto read_ba = [&]() -> QByteArray {
    uint32_t len = 0;
    if (!in.read(reinterpret_cast<char *>(&len), sizeof(len)) || len == 0)
      return {};
    std::vector<char> buf(len);
    if (!in.read(buf.data(), len))
      return {};
    return QByteArray::fromBase64(QByteArray(buf.data(), len));
  };

  // Skip the five fixed blocks (geometry, window state, splitters, header)
  for (int i = 0; i < 5; ++i)
    read_ba();

  uint32_t extra_len = 0;
  if (!in.read(reinterpret_cast<char *>(&extra_len), sizeof(extra_len)) ||
      extra_len == 0)
    return empty;
  std::vector<char> buf(extra_len);
  if (!in.read(buf.data(), extra_len))
    return empty;
  QByteArray raw(buf.data(), extra_len);
  auto doc = QJsonDocument::fromJson(QByteArray::fromBase64(raw));
  if (!doc.isObject())
    doc = QJsonDocument::fromJson(raw);  // legacy: extra written raw
  return doc.object();
}

void SettingsController::restore_exec_selection() {
  auto obj = read_app_state_extra();
  if (obj.contains("selected_exec"))
    w_->pending_exec_selection_ = obj["selected_exec"].toString();
}

void SettingsController::prompt_nxm_registration() {
  if (!w_->managed_games_ || !w_->plugin_loader_ || w_->current_game_id_.empty())
    return;

  // Already registered? Skip.
  if (w_->managed_games_->is_managed(w_->current_game_id_))
    return;

  // Find the nexus_domain for w_ game from the loaded plugin identity
  const QString nexus_domain = w_->mod_list_->current_nexus_domain();

  // No nexus_domain means w_ game doesn't support Nexus Mods at all
  if (nexus_domain.isEmpty())
    return;

  QMessageBox msg(w_);
  msg.setWindowTitle(tr("Nexus Mods Downloads"));
  msg.setText(tr("Do you want to enable Nexus Mods downloads for <b>%1</b>?")
                  .arg(QString::fromStdString(w_->current_game_name_)));
  msg.setTextFormat(Qt::RichText);
  msg.setIcon(QMessageBox::Question);
  msg.setStandardButtons(QMessageBox::Yes | QMessageBox::No);
  msg.setDefaultButton(QMessageBox::Yes);
  auto reply = msg.exec();

  if (reply == QMessageBox::Yes) {
    if (!w_->managed_games_->add_source(
            w_->current_game_id_,
            engine::GameSource{"nexus", "nexusmods.com", nexus_domain.toStdString()})) {
      QMessageBox::warning(w_, tr("Nexus Mods Downloads"),
                           tr("Could not save the managed game settings. "
                              "Nexus Mods downloads were not enabled."));
      return;
    }

    engine::Logger::instance().debug("Registered " + w_->current_game_id_ +
                                     " for Nexus Mods downloads (nexusmods.com)");
  }
}

void SettingsController::ensure_nxm_handler_default() {
  if (w_->nxm_handler_check_done_)
    return;
  w_->nxm_handler_check_done_ = true;

  // Legacy "dont_ask" also meant an explicit refusal. Never infer consent.
  const auto preference = Settings::instance().nxm_handler_check();
  if (preference == "dont_ask")
    return;

  const auto policy = engine::download_handler_policy();
  QPointer<SettingsController> self(this);
  run_download_handler_task([self, preference, policy]() -> HandlerCompletion {
    if (policy.refresh_owned && (preference == "registered" || preference == "registered_ask"))
      policy.refresh_owned();
    if (preference == "registered" ||
        engine::is_protocol_handler_registered(engine::ProtocolHandler::Nxm))
      return {};
    const auto handler = engine::current_protocol_handler(engine::ProtocolHandler::Nxm);
    return [self, preference, handler] {
      if (self && Settings::instance().nxm_handler_check() == preference)
        self->offer_nxm_registration(handler);
    };
  });
}

void SettingsController::offer_nxm_registration(const std::string &runtime_default) {
  QString current_handler = QString::fromStdString(runtime_default);
  if (current_handler.isEmpty())
    current_handler = tr("unknown");

  engine::Logger::instance().info(
      "nxm:// handler check: GameModManager is NOT the default (runtime: " +
      runtime_default + ") - prompting");
  QMessageBox msg(w_);
  msg.setWindowTitle(tr("NXM Protocol Handler"));
  msg.setText(tr("GameModManager is no longer the default app for Nexus Mods download links."
                 "<p><b>Protocol:</b> <code>nxm://</code><br>"
                 "<b>Current handler:</b><br><code>%1</code></p>"
                 "<p>Make GameModManager the default again?</p>")
                  .arg(current_handler.toHtmlEscaped()));
  msg.setTextFormat(Qt::RichText);
  msg.setIcon(QMessageBox::Question);
  auto *yes       = msg.addButton(tr("Yes"), QMessageBox::YesRole);
  auto *dont_show = msg.addButton(tr("Don't show"), QMessageBox::ActionRole);
  auto *no        = msg.addButton(tr("No"), QMessageBox::NoRole);
  msg.setDefaultButton(yes);
  msg.exec();

  if (msg.clickedButton() == yes) {
    QPointer<SettingsController> self(this);
    register_download_handlers(true, [self](const QString &warnings) {
      if (!self)
        return;
      if (warnings.isEmpty())
        engine::Logger::instance().info("nxm:// handler registered: GameModManager");
      else
        QMessageBox::warning(self->w_, tr("Download Link Registration"), warnings);
    });
  } else if (msg.clickedButton() == dont_show) {
    Settings::instance().set_nxm_handler_check("dont_ask");
    engine::Logger::instance().debug(
        "nxm:// handler check suppressed (don't show again)");
  } else {
    engine::Logger::instance().debug(
        "nxm:// handler check declined; will ask next launch");
  }
}

void SettingsController::show_settings_dialog() {
  if (auto *existing =
          w_->findChild<SettingsDialog *>(QStringLiteral("__settingsDialog"))) {
    existing->show();
    existing->raise();
    existing->activateWindow();
    return;
  }
  // Modeless singleton so opening DebugWindow from the Diagnostics tab is not
  // input-blocked by an ApplicationModal exec() loop.
  auto *dlg = new SettingsDialog(w_->style_manager_, w_->native_style_name_,
                                 w_->current_instance_root_, w_->plugin_loader_, this, w_);
  dlg->setObjectName(QStringLiteral("__settingsDialog"));
  dlg->setAttribute(Qt::WA_DeleteOnClose);
  QPointer<SettingsController> self(this);
  connect(dlg, &QDialog::finished, this, [self, dlg](int) {
    if (self)
      self->apply_settings_changes();
    dlg->deleteLater();
  });
  dlg->show();
  dlg->raise();
  dlg->activateWindow();
}

void SettingsController::apply_settings_changes() {
  if (auto *data = w_->right_panel_->data_tab())
    data->refresh_archive_indicators();

  // Per-folder path overrides may have changed in the dialog.
  if (!w_->current_instance_root_.empty()) {
    ++w_->launch_context_generation_;
    auto instance = engine::Instance::from_root(w_->current_instance_root_);
    if (!load_paths(w_, instance, w_->instance_paths_))
      return;
    w_->current_instance_ = std::move(instance);
    w_->conflict_cache_path_ = w_->cache_dir_path() / "conflict_cache.json";
    // Re-bind the live Instance on any open debug window so the Paths tab
    // reflects the new overrides without waiting for the next instance
    // switch.
    if (w_->debug_window_)
      w_->debug_window_->set_current_instance(&w_->current_instance_);
  }
  // The icon-pack (and theme) settings may have changed in the dialog:
  // re-sync IconManager and re-apply the persistent window/toolbar icons.
  // Context menus build their icons on demand, so they pick it up already.
  {
    auto &icon_mgr = engine::IconManager::instance();
    icon_mgr.set_current_theme(Settings::instance().theme().toStdString());
    icon_mgr.set_mode(Settings::instance().icon_pack().toStdString());
    w_->toolbar_->reapply_icons();
    qApp->setWindowIcon(icon_mgr.resolve_icon("gmm-logo"));
  }
  // The separator-scrollbar setting may have changed in the dialog.
  if (w_->mod_view_)
    w_->mod_view_->apply_scrollbar_policy();
  // The per-instance nesting setting may have changed in the dialog.
  apply_nesting_setting();
  // The compact-downloads setting may have changed in the dialog.
  if (auto *dt = w_->right_panel_->downloads_tab())
    dt->apply_compact_style();
  // The Nexus queue-downloads setting may have changed in the dialog: push
  // the new value into the fetch pool.
  if (auto *worker = w_->pipeline_worker())
    worker->set_nexus_queue_downloads(Settings::instance().nexus_queue_downloads());
  // Network-affecting settings (offline_mode, use_proxy, proxy_host/port)
  // flow through here too - push them into the Network:: gateway so the
  // next request / download sees the new values.
  engine::network::push_settings_to_network();
}

void SettingsController::apply_nesting_setting() {
  if (w_->current_instance_root_.empty())
    return;
  const auto key =
      QString::fromStdString(w_->current_instance_root_.filename().string());
  w_->mod_model_->set_nesting_enabled(Settings::instance().modlist_nested(key));
}

void SettingsController::show_instance_statistics() {
  if (w_->current_instance_root_.empty()) {
    QMessageBox::information(w_, tr("Instance Statistics"),
                             tr("No instance is currently loaded."));
    return;
  }

  auto cache_dir = w_->cache_dir_path();
  int total_mods = 0;
  for (const auto &m : w_->mod_model_->mods()) {
    if (!m.is_separator && !m.is_overwrite)
      ++total_mods;
  }

  if (auto *existing = w_->findChild<ui::Instances::StatisticsDialog *>(
          QStringLiteral("__instanceStatisticsDialog"))) {
    existing->show();
    existing->raise();
    existing->activateWindow();
    return;
  }
  auto *dlg = new ui::Instances::StatisticsDialog(w_->current_instance_root_, cache_dir,
                                           total_mods, w_);
  dlg->setObjectName(QStringLiteral("__instanceStatisticsDialog"));
  dlg->setAttribute(Qt::WA_DeleteOnClose);
  connect(dlg, &QDialog::finished, dlg, &QObject::deleteLater);
  dlg->show();
  dlg->raise();
  dlg->activateWindow();
}

void SettingsController::show_pipeline_window() {
  if (!w_->pipeline_window_) {
    w_->pipeline_window_ = new PipelineWindow(w_);
  }
  // Restore the top-level window flag in case the window was previously
  // embedded as a tab page (Full UI tab mode).
  w_->pipeline_window_->setWindowFlag(Qt::Window, true);
  w_->pipeline_window_->refresh();
  w_->pipeline_window_->show();
  w_->pipeline_window_->raise();
  w_->pipeline_window_->activateWindow();
}

DebugWindow *SettingsController::create_debug_window() {
  auto *dw = new DebugWindow(
      w_->current_instance_root_, w_->current_game_id_, w_->current_game_name_,
      w_->plugin_loader_,
      [this]() {
        if (w_->style_manager_)
          w_->style_manager_->reload_current();
      },
      w_);
  // Wire the late-bound pointers so the Info tab can populate every hidden
  // metadata row (registry, knowledge keys, active profile, ...).
  dw->set_game_knowledge(w_->knowledge_);
  dw->set_active_profile(w_->active_profile_.get());
  // The Paths tab can show effective overrides only when it has the
  // current Instance object. Setting it also triggers a populate_paths()
  // refresh inside the DebugWindow.
  dw->set_current_instance(&w_->current_instance_);
  // InstanceRegistry is not yet wired into MainWindow; the DebugWindow
  // lazily creates a temporary one from the on-disk file. Leave the slot
  // set to nullptr so the lazy path runs.
  return dw;
}

void SettingsController::show_debug_window() {
  if (w_->current_instance_root_.empty()) {
    QMessageBox::information(
        w_, tr("Debug Panel"),
        tr("No instance is currently loaded. The debug panel is only "
           "available while a game instance is active."));
    return;
  }

  if (!w_->debug_window_) {
    w_->debug_window_ = create_debug_window();
  }
  w_->debug_window_->show();
  w_->debug_window_->raise();
  w_->debug_window_->activateWindow();
}

void SettingsController::show_instance_switcher() {
  auto instances_dir = engine::default_instances_dir();

  ui::Instances::SwitcherDialog dlg(w_->plugin_loader_, w_);
  dlg.load_instances(instances_dir.string());
  if (auto *content = dlg.findChild<ui::Instances::SwitcherContentWidget *>())
    w_->tab_mode_->bind_instance_switcher(content);
  else
    dlg.set_active_instance(w_->current_instance_root_);

  if (dlg.exec() != QDialog::Accepted) {
    refresh_recent_instances();
    return;
  }

  if (dlg.create_requested()) {
    create_new_instance();
    return;
  }

  auto selected = dlg.selected_instance().toStdString();
  if (selected.empty())
    return;

  switch_to_instance(QString::fromStdString(selected));
}

bool SettingsController::create_new_instance() {
  if (!can_change_instance())
    return false;
  if (Settings::instance().instance_creation_wizard())
    return create_instance_wizard(nullptr);
  QScopedValueRollback<bool> switching(switching_, true);
  auto instances_dir = engine::default_instances_dir();

  std::vector<engine::DetectedGame> installed_games;
  if (w_->plugin_loader_) {
    std::vector<std::pair<uint32_t, std::pair<std::string, std::string>>> game_specs;
    for (const auto &p : w_->plugin_loader_->game_plugins()) {
      if (p.steam_appid > 0)
        game_specs.push_back({p.steam_appid, {p.game_id, p.game_display_name}});
    }
    installed_games = engine::GameDetector::detect_steam_games_multi(game_specs);
  }

  std::vector<ui::GameEntry> installed_entries, available_entries;
  for (const auto &g : installed_games) {
    ui::GameEntry e;
    e.game_id      = g.game_id;
    e.display_name = g.name;
    e.steam_appid  = g.steam_appid;
    e.installed    = true;
    e.install_path = g.install_path;
    installed_entries.push_back(e);
  }
  if (w_->plugin_loader_) {
    for (const auto &p : w_->plugin_loader_->game_plugins()) {
      bool found = false;
      for (const auto &ie : installed_entries) {
        if (ie.game_id == p.game_id) {
          found = true;
          break;
        }
      }
      if (!found) {
        ui::GameEntry e;
        e.game_id      = p.game_id;
        e.display_name = p.game_display_name;
        e.steam_appid  = p.steam_appid;
        e.installed    = false;
        available_entries.push_back(e);
      }
    }
  }

  QDialog sel_dlg(w_);
  sel_dlg.setWindowTitle(tr("Create New Instance"));
  sel_dlg.setMinimumSize(600, 400);
  auto *layout    = new QVBoxLayout(&sel_dlg);
  auto *selection = new ui::GameSelectionWidget(&sel_dlg);
  selection->set_games(installed_entries, available_entries);
  layout->addWidget(selection);
  add_discovery_guidance(selection, w_->plugin_loader_);

  ui::GameEntry chosen;
  bool chosen_ok = false;
  QObject::connect(selection, &ui::GameSelectionWidget::game_selected,
                   [&](const ui::GameEntry &entry) {
                     chosen    = entry;
                     chosen_ok = true;
                     sel_dlg.accept();
                   });

  if (sel_dlg.exec() != QDialog::Accepted || !chosen_ok)
    return false;

  // Workspace-4fu: user-chosen instance name (default = game name), unique
  // among existing instances; empty = cancelled.
  const std::string inst_name =
      ui::prompt_instance_name(w_, QString::fromStdString(chosen.display_name));
  if (inst_name.empty())
    return false;

  engine::DetectedGame dg;
  dg.game_id      = chosen.game_id;
  dg.name         = chosen.display_name;
  dg.steam_appid  = chosen.steam_appid;
  dg.install_path = chosen.install_path;

  if (!w_->tab_mode_->close_instance_options_for_switch())
    return false;
  if (!instance_available(/*allow_pause=*/false))
    return false;
  auto inst = engine::create_instance_for_game(dg, instances_dir, inst_name);
  if (inst.info().game_id.empty()) {
    QMessageBox::warning(w_, tr("Error"),
                         tr("Failed to create instance for %1")
                             .arg(QString::fromStdString(chosen.display_name)));
    return false;
  }

  const auto selected = inst.info().root.filename().string();
  Settings::instance().ensure_modlist_column_defaults(QString::fromStdString(selected));
  return activate_live(chosen.game_id, chosen.display_name, "Default",
                       chosen.install_path, inst.info().root, selected);
}

bool SettingsController::create_instance_wizard(const GameEntry *preselected) {
  if (!can_change_instance())
    return false;
  QScopedValueRollback<bool> switching(switching_, true);
  if (!w_->tab_mode_->close_instance_options_for_switch())
    return false;
  ui::Instances::CreationWizard dlg(w_->plugin_loader_, w_, preselected);
  add_discovery_guidance(&dlg, w_->plugin_loader_);
  if (dlg.exec() != QDialog::Accepted)
    return false;

  const QString created = dlg.created_instance_name();
  if (created.isEmpty())
    return false;

  // Switch to the new instance (live, matching quick create).
  auto inst =
      engine::Instance::from_root(engine::resolve_instance_path(created.toStdString()));
  if (inst.info().root.empty() || !inst.read_toml() || !checked_paths(w_, inst))
    return false;

  if (!instance_available(/*allow_pause=*/false))
    return false;
  Settings::instance().ensure_modlist_column_defaults(created);
  return activate_live(inst.info().game_id, inst.info().display_name, "Default",
                       inst.info().game_dir, inst.info().root,
                       inst.info().root.filename().string());
}

namespace {

  // Every instance on disk that is for `game_id`, in scan order. An instance
  // belongs to exactly one game, so this is also the complete set of places a
  // pack or a collection for that game may legitimately be installed into - and
  // therefore the whole of what an instance chooser is allowed to offer.
  std::vector<ModpackInstanceChoice> instances_for_game(const std::string &game_id) {
    std::vector<ModpackInstanceChoice> choices;
    for (const auto &name : engine::scan_instances()) {
      auto root = engine::resolve_instance_path(name);
      if (root.empty())
        continue;
      auto inst = engine::Instance::from_root(root);
      if (!inst.read_toml() || inst.info().game_id != game_id)
        continue;
      const std::string display =
          inst.info().display_name.empty() ? name : inst.info().display_name;
      choices.push_back({name, display, inst.info().game_id});
    }
    return choices;
  }

}  // namespace

bool SettingsController::choose_download_instance(const std::string &game_id,
                                                   const engine::Uri::NxmLink &link) {
  if (!can_change_instance(/*allow_pause=*/true))
    return false;
  const auto choices = instances_for_game(game_id);
  QStringList labels;
  for (const auto &choice : choices)
    labels << tr("Instance — %1").arg(QString::fromStdString(choice.folder_name));
  labels << tr("Create a new instance…");
  bool accepted = false;
  const auto selected = QInputDialog::getItem(
      w_, tr("NXM Download"),
      tr("Choose an instance for %1 to switch to and download this file.")
          .arg(QString::fromStdString(game_id)),
      labels, 0, false, &accepted);
  const auto index = labels.indexOf(selected);
  if (!accepted || index < 0)
    return false;
  if (w_->locked_pid_ >= 0) {
    QMessageBox::information(w_, tr("Game Running"),
                             tr("Stop the game before switching instances."));
    return false;
  }
  if (link.expire && link.expire <= QDateTime::currentSecsSinceEpoch()) {
    QMessageBox::information(w_, tr("NXM Download"), tr("This link has expired."));
    return false;
  }
  if (index == labels.size() - 1) {
    if (!create_new_instance())
      return false;
    if (w_->current_game_id_ == game_id)
      return true;
    QMessageBox::information(w_, tr("NXM Download"),
                             tr("The new instance is for another game. Nothing was queued."));
    return false;
  }

  const auto &folder = choices.at(static_cast<size_t>(index)).folder_name;
  const auto root = engine::resolve_instance_path(folder);
  if (root.empty())
    return false;
  auto target = engine::Instance::from_root(root);
  if (!target.read_toml() || target.info().game_id != game_id)
    return false;
  if (w_->current_instance_root_ == root) {
    if (!can_change_instance(/*allow_pause=*/true))
      return false;
    QScopedValueRollback<bool> switching(switching_, true);
    prompt_nxm_registration();
    return w_->current_instance_root_ == root;
  }
  return switch_instance(QString::fromStdString(folder), &link) &&
         w_->current_instance_root_ == root;
}

// The URL may contain a bearer key. Pass only a random rendezvous and a
// one-use proof to the child, never the URL in argv, settings or a file.
// The child connects before acquiring the parent's single-instance lock.
bool SettingsController::restart_for_download(const QString &instance,
                                               const std::string &url) {
  QLocalServer server;
  server.setSocketOptions(QLocalServer::UserAccessOption);
  const auto name = QStringLiteral("gmm-") + QUuid::createUuid().toString(QUuid::Id128);
  const auto proof = QUuid::createUuid().toString(QUuid::Id128);
  if (!server.listen(name))
    return false;
  auto env = QProcessEnvironment::systemEnvironment();
  env.insert("GMM_DOWNLOAD_SOCKET", name);
  env.insert("GMM_DOWNLOAD_PROOF", proof);
  QProcess child;
  child.setProgram(QCoreApplication::applicationFilePath());
  QStringList args{"--instance", instance};
  if (QCoreApplication::arguments().contains("--multiple"))
    args << "--multiple";
  child.setArguments(args);
  child.setProcessEnvironment(env);
  if (!child.startDetached() || !server.waitForNewConnection(10000))
    return false;
  auto *peer = server.nextPendingConnection();
  if (!peer)
    return false;
  while (!peer->canReadLine()) {
    if (peer->bytesAvailable() > proof.size() || !peer->waitForReadyRead(3000))
      return false;
  }
  if (peer->readLine() != proof.toLatin1() + '\n')
    return false;
  const auto frame = QByteArray::fromStdString(url).toBase64() + '\n';
  if (peer->write(frame) != frame.size())
    return false;
  while (peer->bytesToWrite() > 0) {
    if (!peer->waitForBytesWritten(3000))
      return false;
  }
  return (peer->bytesAvailable() || peer->waitForReadyRead(3000)) &&
         peer->read(1) == "1";
}

std::string SettingsController::take_restart_download() {
  const auto name = qgetenv("GMM_DOWNLOAD_SOCKET");
  const auto proof = qgetenv("GMM_DOWNLOAD_PROOF");
  qunsetenv("GMM_DOWNLOAD_SOCKET");
  qunsetenv("GMM_DOWNLOAD_PROOF");
  if (!name.startsWith("gmm-") || proof.isEmpty())
    return {};
  QLocalSocket peer;
  peer.connectToServer(QString::fromLatin1(name));
  if (!peer.waitForConnected(3000))
    return {};
  peer.write(proof + '\n');
  peer.flush();
  while (!peer.canReadLine()) {
    if (!peer.waitForReadyRead(3000))
      return {};
  }
  const auto url = QByteArray::fromBase64(peer.readLine());
  if (url.isEmpty())
    return {};
  peer.write("1");
  if (peer.bytesToWrite())
    peer.waitForBytesWritten(3000);
  return url.toStdString();
}

void SettingsController::import_modpack(const QString &preset_file) {
  if (!can_change_instance())
    return;
  ModpackImportDialog import_dialog(w_);
  if (!preset_file.isEmpty())
    import_dialog.set_picked_file(preset_file);
  if (import_dialog.exec() != QDialog::Accepted || !import_dialog.has_pack())
    return;
  engine::gmmpack::Gmmpack pack = import_dialog.pack();
  if (!ModpackInstallWizard::preflight_downloads(pack, w_))
    return;
  const std::string game_id = pack.manifest.info.gmm_game_id;

  // Instances matching the pack's game.
  std::vector<ModpackInstanceChoice> choices = instances_for_game(game_id);
  std::string active_folder;
  if (!w_->current_instance_root_.empty())
    active_folder = w_->current_instance_root_.filename().string();

  QString game_display = QString::fromStdString(game_id);
  if (w_->plugin_loader_) {
    const std::string resolved = w_->plugin_loader_->display_name_for(game_id);
    if (!resolved.empty())
      game_display = QString::fromStdString(resolved);
  }

  ModpackInstanceDialog select_dialog(game_id, game_display, std::move(choices),
                                      active_folder, w_);
  select_dialog.setWindowTitle(tr("Modpack Preview"));
  if (select_dialog.exec() != QDialog::Accepted ||
      select_dialog.mode() == ModpackInstanceDialog::Mode::Cancelled)
    return;
  if (!can_change_instance())
    return;
  if (select_dialog.mode() == ModpackInstanceDialog::Mode::Append) {
    const auto folder = select_dialog.selected_folder();
    if (folder.empty())
      return;
    const auto root = engine::resolve_instance_path(folder);
    if (root.empty() || !root.is_absolute()) {
      QMessageBox::warning(w_, tr("Install Modpack"),
                           tr("Select an available instance to append to."));
      return;
    }
    auto target = engine::Instance::from_root(root);
    if (!target.read_toml() || target.info().game_id != game_id) {
      QMessageBox::warning(w_, tr("Install Modpack"),
                           tr("The selected instance is unavailable or belongs to another game."));
      return;
    }
    install_pack_into(std::move(pack), target, /*create_new=*/false);
    return;
  }
  ModpackInstallWizard wizard(std::move(pack), ModpackInstallWizard::Mode::CreateNew, w_);
  wizard.exec();
}

void SettingsController::handle_collection_link(const engine::Uri::NxmLink &link,
                                                const std::string &game_id) {
  if (!can_change_instance())
    return;
  // What the active instance is FOR, read from its own instance.toml rather
  // than from the game currently selected in the UI, because that is what an
  // append would actually write into.
  std::string active_folder;
  std::string active_game;
  if (!w_->current_instance_root_.empty()) {
    active_folder = w_->current_instance_root_.filename().string();
    auto active   = engine::Instance::from_root(w_->current_instance_root_);
    if (active.read_toml())
      active_game = active.info().game_id;
  }

  QString game_display = QString::fromStdString(game_id);
  if (w_->plugin_loader_) {
    const std::string resolved = w_->plugin_loader_->display_name_for(game_id);
    if (!resolved.empty())
      game_display = QString::fromStdString(resolved);
  }

  // The three options, asked BEFORE anything is fetched. A cancel that had
  // already downloaded the collection would not be a cancel, and the choice of
  // instance cannot be made from a mod list that does not exist yet anyway.
  ModpackInstanceDialog select_dialog(game_id, game_display,
                                      instances_for_game(game_id), active_folder, w_);
  select_dialog.setWindowTitle(tr("Modpack Preview"));
  if (select_dialog.exec() != QDialog::Accepted)
    return;

  ui::nxm::CollectionChoice choice = ui::nxm::CollectionChoice::Cancel;
  switch (select_dialog.mode()) {
  case ModpackInstanceDialog::Mode::Append:
    choice = ui::nxm::CollectionChoice::Append;
    break;
  case ModpackInstanceDialog::Mode::CreateNew:
    choice = ui::nxm::CollectionChoice::NewInstance;
    break;
  case ModpackInstanceDialog::Mode::Cancelled:
    break;
  }

  const ui::nxm::CollectionClickAction action =
      ui::nxm::decide_collection_click({choice, game_id, active_game});

  if (action == ui::nxm::CollectionClickAction::DoNothing)
    return;

  if (!can_change_instance())
    return;
  if (link.expire && link.expire <= QDateTime::currentSecsSinceEpoch()) {
    QMessageBox::information(w_, tr("Nexus Collection"), tr("This link has expired."));
    return;
  }
  // Fetched here and not earlier: nothing has left the machine until the user
  // has said where the collection goes.
  auto pack = fetch_collection_pack(link.full_url);
  if (!pack.has_value() || !ModpackInstallWizard::preflight_downloads(*pack, w_))
    return;

  // Ask before creating an instance or starting the install wizard. Sizes
  // are optional, so never present a known subtotal as the complete batch.
  qint64 bytes = 0;
  qsizetype unknown = 0;
  for (const auto &mod : pack->mods) {
    const auto *source = std::get_if<engine::gmmpack::ModSourceNexus>(&mod.source);
    const auto size = source ? source->file_size.value_or(0) : 0;
    if (size <= 0 || size > std::numeric_limits<qint64>::max() - bytes)
      ++unknown;
    else
      bytes += size;
  }
  QString summary = tr("Mods in collection: %1").arg(pack->mods.size());
  if (bytes)
    summary += tr("\nKnown download size: %1").arg(QLocale().formattedDataSize(bytes));
  if (unknown)
    summary += tr("\nMods with unknown download size: %1").arg(unknown);
  summary += action == ui::nxm::CollectionClickAction::CreateInstance
                 ? tr("\n\nCreate an instance and continue to installation?")
                 : tr("\n\nContinue to installation?");
  if (QMessageBox::question(w_, tr("Nexus Collection"), summary,
                            QMessageBox::Yes | QMessageBox::Cancel,
                            QMessageBox::Cancel) != QMessageBox::Yes)
    return;

  if (link.expire && link.expire <= QDateTime::currentSecsSinceEpoch()) {
    QMessageBox::information(w_, tr("Nexus Collection"), tr("This link has expired."));
    return;
  }
  if (!can_change_instance())
    return;
  if (action == ui::nxm::CollectionClickAction::CreateInstance) {
    // Previewing a collection must not create or switch instances.
    ModpackInstallWizard wizard(std::move(*pack), ModpackInstallWizard::Mode::CreateNew,
                                w_);
    wizard.exec();
    return;
  }

  // Append. The chooser only ever listed instances of the collection's own
  // game, so its answer is a legal target by construction; an empty answer
  // means there was none, and the active instance is not a substitute unless
  // the decision already said it is the right game.
  std::string target_folder = select_dialog.selected_folder();
  if (target_folder.empty() && action == ui::nxm::CollectionClickAction::AppendToActive)
    target_folder = active_folder;
  if (target_folder.empty()) {
    QMessageBox::information(
        w_, tr("Nexus Collection"),
        tr("No instance of this game is available to append to.\n\n"
           "Choose \"Create New\" to make one for the collection."));
    return;
  }

  auto target = engine::Instance::from_root(engine::resolve_instance_path(target_folder));
  if (target.info().root.empty() || !target.read_toml() ||
      target.info().game_id != game_id) {
    QMessageBox::warning(w_, tr("Nexus Collection"),
                         tr("\"%1\" is not an instance of this game, so the "
                            "collection was not installed.")
                             .arg(QString::fromStdString(target_folder)));
    return;
  }
  install_pack_into(std::move(*pack), target, /*create_new=*/false);
}

std::optional<engine::gmmpack::Gmmpack>
SettingsController::fetch_collection_pack(const std::string &url) {
  ModpackImportDialog import_dialog(w_);
  import_dialog.set_collection_url(QString::fromStdString(url));
  if (import_dialog.exec() != QDialog::Accepted || !import_dialog.has_pack())
    return std::nullopt;
  return import_dialog.pack();
}

void SettingsController::install_pack_into(engine::gmmpack::Gmmpack pack,
                                           const engine::Instance &target,
                                           bool create_new) {
  const auto paths = checked_paths(w_, target);
  if (!paths)
    return;
  ModpackInstallWizard wizard(std::move(pack),
                              create_new ? ModpackInstallWizard::Mode::CreateNew
                                         : ModpackInstallWizard::Mode::Append,
                              w_);
  // Seeded from the instance itself. Append mode skips the Paths step, so
  // without this an append has no instance at all and downloads relative to
  // the process's working directory.
  wizard.set_paths(
      QString::fromStdString(target.info().root.string()),
      QString::fromStdString(paths->mods.string()),
      QString::fromStdString(paths->downloads.string()),
      QString::fromStdString(paths->profiles.string()));
  // The paths page names the profiles container, not a profile. Only
  // bind an actual selected profile of this verified append destination.
  if (!create_new && target.info().root.is_absolute() && !target.info().game_id.empty() &&
      target.info().game_id == wizard.pack().manifest.info.gmm_game_id) {
    const bool current = target.info().root == w_->current_instance_root_;
    const auto &name = current ? w_->current_profile_name_ : target.info().active_profile;
    const auto &profiles = paths->profiles;
    if (profiles.is_absolute() && !name.empty() && name != "." && name != ".." &&
        name.find_first_of("/\\:\0", 0, 4) == std::string::npos &&
        (!current || profiles == w_->profiles_dir_path()))
      wizard.set_ini_profile(profiles / name);
  }
  wizard.exec();
}

void SettingsController::export_modpack() {
  if (w_->current_instance_root_.empty()) {
    QMessageBox::information(w_, tr("No Instance"),
                             tr("Load an instance before exporting."));
    return;
  }
  auto inst = engine::Instance::from_root(w_->current_instance_root_);
  engine::Instance::Paths paths;
  if (!load_paths(w_, inst, paths))
    return;
  engine::InstanceSnapshot snapshot;
  try {
    snapshot = engine::InstanceSnapshot::capture(inst);
  } catch (const std::exception &e) {
    QMessageBox::warning(w_, tr("Export Failed"),
                         tr("Could not capture the instance.\n%1")
                             .arg(QString::fromUtf8(e.what())));
    return;
  }
  // The packer validates its own output against the shipped schemas, and
  // derives an exact version pin from the archive that was actually downloaded.
  const auto schema_dir = engine::gmmpack::find_schema_dir(
      QCoreApplication::applicationDirPath().toStdString());
  ui::ExportWizard wizard(std::move(snapshot), paths.mods, paths.downloads, schema_dir,
                          w_);
  if (w_->mod_model_)
    wizard.set_conflict_reversed(w_->mod_model_->is_conflict_order_reversed());
  wizard.exec();
}

bool SettingsController::switch_to_instance(const QString &name) {
  return switch_instance(name, nullptr);
}

bool SettingsController::switch_instance(const QString &name,
                                          const engine::Uri::NxmLink *pending) {
  if (!can_change_instance(/*allow_pause=*/true))
    return false;
  QScopedValueRollback<bool> switching(switching_, true);
  auto selected = name.toStdString();
  if (selected.empty())
    return false;

  const std::filesystem::path selected_root = engine::resolve_instance_path(selected);
  if (selected_root.empty())
    return false;

  // Don't reload if already on w_ instance
  if (!w_->current_instance_root_.empty() &&
      selected_root == w_->current_instance_root_)
    return true;

  // Validate the target BEFORE touching the current window: a broken target
  // must show an error and leave the current instance running, not close the
  // window and then fail to relaunch (the old window is already gone at that
  // point, so the app would exit entirely).
  auto inst = engine::Instance::from_root(selected_root);
  if (!inst.read_toml()) {
    QMessageBox::warning(w_, tr("Error"),
                         tr("Failed to read instance.toml for %1").arg(name));
    return false;
  }

  if (!checked_paths(w_, inst))
    return false;
  auto &info = inst.info();
  if (info.game_id.empty()) {
    QMessageBox::warning(w_, tr("Error"),
                         tr("Instance %1 has no game set in instance.toml").arg(name));
    return false;
  }

  const std::string game_id = info.game_id;
  std::string display_name;
  if (w_->plugin_loader_) {
    display_name = w_->plugin_loader_->display_name_for(game_id);
  }
  if (display_name.empty())
    display_name = game_id;

  // What the switch has to do (Workspace-gb0b): with "Restart when switching
  // game instance" on (the default) every switch restarts into the target
  // instance like MO2 does - a live switch reuses every controller, model and
  // in-flight worker, which is the root of the cross-instance stale-state bug
  // class. With it off, only a differing effective theme/style/icons/plugin
  // set forces a restart (the already-loaded plugin set cannot hot-swap).
  const auto expired = [this, expiry = pending ? pending->expire : 0] {
    if (!expiry || expiry > QDateTime::currentSecsSinceEpoch())
      return false;
    QMessageBox::information(w_, tr("NXM Download"), tr("This link has expired."));
    return true;
  };
  if (expired())
    return false;
  const auto plan =
      ui::instance_switch_plan(w_->current_instance_root_, inst.info().root);
  const auto activate = [&] {
    return activate_live(game_id, display_name, "Default", info.game_dir,
                         inst.info().root, selected,
                         pending ? std::optional(*pending) : std::nullopt);
  };
  if (plan == ui::InstanceSwitch::Live) {
    if (!w_->tab_mode_->close_instance_options_for_switch())
      return false;
    return activate();
  }

  // MO2 U044 parity (Workspace-nef3): confirm the restart instead of
  // restarting silently. With the restart setting on there is no honest
  // "continue without reset" - the live path is exactly what the setting
  // exists to avoid - so the dialog offers Restart / Cancel only. With the
  // setting off, Continue live-switches and accepts possibly stale state
  // (notably the already-loaded plugin set - "some things might be weird").
  // Closing the dialog aborts the switch and stays on the current instance.
  if (plan == ui::InstanceSwitch::Ask) {
    const bool allow_continue = !Settings::instance().restart_on_instance_switch();
    TaskDialog dlg(w_);
    configure_instance_restart_dialog(dlg, allow_continue);
    const auto reply = dlg.exec();
    if (reply == QMessageBox::Yes || (allow_continue && reply == QMessageBox::No)) {
      if (expired())
        return false;
    }
    if (allow_continue) {
      if (reply != QMessageBox::Yes && reply != QMessageBox::No)
        return false;
      if (reply == QMessageBox::No) {
        if (!w_->tab_mode_->close_instance_options_for_switch())
          return false;
        engine::Logger::instance().info("Per-instance settings differ for " + selected +
                                        " - continuing without restart");
        return activate();
      }
    } else if (reply != QMessageBox::Yes) {
      return false;  // Cancel or closed: stay on the current instance
    }
  }
  if (!w_->tab_mode_->close_instance_options_for_switch())
    return false;
  engine::Logger::instance().info("Switching to instance " + selected +
                                  " - restarting to apply");

  // Keep the original target across asynchronous pause acknowledgements.
  // Only an accepted close may change the next launch's instance.
  if (!instance_available(/*allow_pause=*/true))
    return false;
  return w_->downloads_->pause_active_for_restart(
      [this, selected, expired, link = pending ? std::optional(*pending) : std::nullopt] {
    QScopedValueRollback<bool> guard(switching_, true);
    if (!instance_available(/*allow_pause=*/false) || expired())
      return false;
    w_->begin_restart();
    if (!w_->close())
      return false;
    engine::write_last_instance(selected);
    const QStringList args{"--instance", QString::fromStdString(selected)};
    if (restart_hook_) {
      restart_hook_(args);
    } else if (link) {
      const bool sent = restart_for_download(QString::fromStdString(selected), link->full_url);
      if (!sent)
        QMessageBox::warning(w_, tr("NXM Download"),
                             tr("Could not transfer the download. Open the link again."));
      // A cold-start link can arrive before QApplication::exec().
      QTimer::singleShot(0, qApp, &QCoreApplication::quit);
      return sent;
    } else {
      ui::restart_application(args);
    }
    return true;
  });
}

void SettingsController::refresh_recent_instances() {
  if (!w_->menu_bar_)
    return;
  std::vector<std::string> names;
  std::error_code ec;
  for (const auto &root : engine::instance_roots()) {
    if (!std::filesystem::is_directory(root, ec))
      continue;
    for (const auto &entry : std::filesystem::directory_iterator(root, ec)) {
      if (!entry.is_directory())
        continue;
      if (!std::filesystem::exists(entry.path() / "instance.toml"))
        continue;
      names.push_back(entry.path().filename().string());
    }
  }
  std::sort(names.begin(), names.end());
  names.erase(std::unique(names.begin(), names.end()), names.end());
  w_->menu_bar_->set_recent_instances(names);
}

bool SettingsController::handle_global_event(QObject *obj, QEvent *event) {
  if (event->type() == QEvent::KeyPress && !w_->current_instance_root_.empty()) {
    auto *ke = static_cast<QKeyEvent *>(event);
    int key  = ke->key();
    (void)obj;

    if (w_->konami_state_ < 10) {
      if (key == w_->konami_sequence_[w_->konami_state_]) {
        ++w_->konami_state_;
      } else if (key == w_->konami_sequence_[0]) {
        w_->konami_state_ = 1;
      } else {
        w_->konami_state_ = 0;
      }
    }

    if (w_->konami_state_ == 10 && (key == Qt::Key_Enter || key == Qt::Key_Return)) {
      auto flag = w_->current_instance_root_ / "debugging.enabled";
      std::error_code ec;
      if (!std::filesystem::exists(flag, ec)) {
        std::ofstream ofs(flag.string());
        ofs << "enabled\n";
        engine::Logger::instance().debug("Debug mode enabled (Konami code entered)");
        w_->status_bar_->set_status(tr("Debug mode enabled"));
      } else {
        std::filesystem::remove(flag, ec);
        engine::Logger::instance().debug("Debug mode disabled");
        w_->status_bar_->set_status(tr("Debug mode disabled"));
      }
      w_->konami_state_ = 0;

      bool enabled = std::filesystem::exists(flag);
      if (enabled) {
        if (!w_->debug_window_) {
          w_->debug_window_ = create_debug_window();
        }
        // Same rebind as set_game_info(): the Konami toggle can fire while
        // the active instance has changed since the window was last
        // shown. Refresh the cached identity and repopulate so the
        // user sees the current instance, not the one bound at first
        // construction.
        w_->debug_window_->rebind_for_instance(
            w_->current_instance_root_, w_->current_game_id_, w_->current_game_name_);
        // Unconditional for the same reason as set_game_info(): a guarded
        // re-bind leaves the panel on the previous instance's freed
        // ProfileManager whenever the new one has not been built yet.
        w_->debug_window_->set_active_profile(w_->active_profile_.get());
        w_->debug_window_->set_current_instance(&w_->current_instance_);
        w_->debug_window_->show();
        w_->debug_window_->raise();
      } else if (w_->debug_window_) {
        w_->debug_window_->hide();
      }
      return true;
    }
  }
  return false;
}

}  // namespace ui

#include "moc_settings_controller.cpp"
