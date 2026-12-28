#include "ui/controllers/downloads_controller.h"
#include "platform/platform.h"
#include "ui/controllers/mod_list_controller.h"
#include "ui/controllers/settings_controller.h"
#include "ui/fomod/fomod_wizard_dialog.h"
#include "ui/install/install_name_dialog.h"
#include "ui/install/layout_dialog.h"
#include "ui/overwrite/query_overwrite_dialog.h"
#include "ui/widgets/task_dialog.h"
#include "ui/widgets/mod_list_model.h"

#include <QCheckBox>
#include <QCoreApplication>
#include <QCryptographicHash>
#include <QDateTime>
#include <QScopeGuard>
#include <QScopedValueRollback>
#include <QFile>
#include <QInputDialog>
#include <QMessageBox>
#include <QPointer>
#include <QPushButton>
#include <QThread>
#include <QTimer>
#include <QUrl>
#include <charconv>
#include <cstdint>
#include <cstring>
#include <limits>
#include <memory>
#include <optional>
#include <unordered_map>
#include <utility>
#include <vector>

#include "engine/events/event_bus.h"
#include "engine/log/logger.h"
#include "engine/mod/meta/mod_meta.h"
#include "engine/network/network_manager.h"
#include "engine/trace/trace_recorder.h"
#include "engine/util/fs_utils.h"
#include "engine/source/update/mod_update_db_client.h"
#include "engine/deploy/interface.h"
#include "engine/deploy/launch/overlay_launcher.h"
#include "engine/game/registry/game_knowledge.h"
#include "engine/pipeline/extract_stage.h"
#include "engine/pipeline/fomod_stage.h"
#include "engine/pipeline/install_stage.h"
#include "engine/pipeline/plugin_claim_stage.h"
#include "engine/plugin_host/plugin_loader.h"
#include "engine/pipeline/registry/stage_registry.h"
#include "engine/source/loverslab/auth.h"
#include "engine/source/nexus/auth.h"
#include "engine/source/loverslab/provider.h"
#include "engine/source/nexus/update_check.h"
#include "engine/source/managed_games.h"
#include "engine/source/interface.h"
#include "engine/source/registry.h"
#include "engine/uri/router.h"
#include "ui/install/install_progress_dialog.h"
#include "ui/main_window/main_window.h"
#include "ui/network/network_options_bridge.h"
#include "ui/nxm/nxm_ipc.h"
#include "ui/panels/tab_panels.h"
#include "ui/settings/settings.h"
#include "ui/widgets/error_popup.h"
#include "ui/widgets/right_panel.h"
#include "ui/widgets/save_info_dialog.h"
#include "ui/workers/pipeline_worker.h"

namespace ui {

namespace {

  bool valid_direct_url(const QUrl &url) {
    return url.isValid() && url.scheme() == QStringLiteral("https") &&
           !url.host().isEmpty() && url.userInfo().isEmpty();
  }

  // Controllers can disappear during a game switch. Keep coalescing across
  // windows and join only at application shutdown, outside any cache lock.
  class PostInstallChecks final : public QObject {
  public:
    explicit PostInstallChecks(QCoreApplication *app) : QObject(app) {
      connect(app, &QCoreApplication::aboutToQuit, this, &PostInstallChecks::drain);
    }

    ~PostInstallChecks() override { drain(); }

    void start(const std::string &game) {
      if (stopping_ || active_.count(game))
        return;
      engine::Logger::instance().debug(
          "[Flow] update check: fetching the update index for game='" + game + "'");
      auto *worker = QThread::create(
          [game, client = engine::update::ModUpdateDbClient::shared_instance()] {
            (void)client->fetch_index(game);
          });
      worker->setParent(this);
      active_.emplace(game, worker);
      connect(worker, &QThread::finished, this, [this, game] { active_.erase(game); });
      connect(worker, &QThread::finished, worker, &QObject::deleteLater);
      worker->start();
    }

  private:
    void drain() {
      stopping_ = true;
      // fetch_index is synchronous and needs no UI callback to finish.
      for (const auto &entry : active_)
        entry.second->wait();
    }

    bool stopping_ = false;
    std::unordered_map<std::string, QThread *> active_;
  };

  // FNV-1a 64-bit. std::hash<std::string> is implementation-defined and (on
  // libstdc++) randomized per-process via SipHash, so manifest keys derived
  // from it change between runs and break resume / produce duplicates on a
  // re-click. FNV-1a is process-stable and good enough as a map key.
  uint64_t stable_hash64(const std::string &s) {
    uint64_t h = 0xcbf29ce484222325ULL;
    for (unsigned char c : s) {
      h ^= c;
      h *= 0x100000001b3ULL;
    }
    return h;
  }

  // Nexus Provider::query_info reads QtKeychain via a blocking GUI call.
  // Shutdown joins these workers on the GUI thread, so use the same source
  // lookup with the key captured before dispatch.
  engine::Source::DownloadInfoResult query_nexus_info(
      const engine::Source::DownloadInfoQuery &query, const std::string &api_key) {
    namespace Update = engine::Source::Nexus::UpdateCheck;
    using Result = engine::Source::DownloadInfoResult;
    Result result;
    if (query.domain.empty() || query.md5_hex.empty() || api_key.empty())
      return result;

    Update::Md5Candidate match;
    switch (Update::query_file_by_md5(query.domain, api_key, query.md5_hex,
                                      query.archive_name, match)) {
    case Update::Md5QueryOutcome::Matched:
      result.outcome = Result::Outcome::Matched;
      result.mod_id  = match.mod_id;
      result.file_id = match.file_id;
      result.name    = match.name;
      result.version = match.version;
      result.domain  = query.domain;
      break;
    case Update::Md5QueryOutcome::NotFound:
      result.outcome = Result::Outcome::NotFound;
      break;
    case Update::Md5QueryOutcome::Ambiguous:
      result.outcome = Result::Outcome::Ambiguous;
      break;
    case Update::Md5QueryOutcome::Unreachable:
      result.outcome = Result::Outcome::Unreachable;
      break;
    }
    return result;
  }

}  // namespace

DownloadsController::DownloadsController(MainWindow *w, QObject *parent)
    : QObject(parent), w_(w) {
  restart_timeout_.setSingleShot(true);
  connect(&restart_timeout_, &QTimer::timeout, this, [this]() {
    restart_ready_ = {};
    engine::Logger::instance().warn("[Downloads] Instance switch timed out");
    w_->on_notification(tr("Instance switch cancelled"),
                        tr("Some downloads or metadata lookups did not finish in time."));
  });
}

DownloadsController::~DownloadsController() {
  stop_metadata_jobs();
}

void DownloadsController::start_metadata_job(QThread *job) {
  job->setParent(metadata_jobs_.get());
  connect(job, &QThread::finished, job, &QObject::deleteLater);
  job->start();
}

void DownloadsController::stop_metadata_jobs() {
  if (!metadata_jobs_)
    return;
  const auto jobs = metadata_jobs_->findChildren<QThread *>();
  for (auto *job : jobs)
    job->requestInterruption();
  for (auto *job : jobs)
    job->wait();
  // No worker can post again. Drop pending completions and any threads
  // whose deferred deletion hasn't run yet, even without an event loop.
  metadata_jobs_.reset();
}

void DownloadsController::setup_pipeline() {
  if (w_->pipeline_thread_)
    return;
  w_->pipeline_thread_ = new PipelineThread(w_);
  w_->pipeline_thread_->start();
  // Nexus downloads queue one-at-a-time per Settings (free Regular/Supporter
  // accounts are throttled; see Settings::nexus_queue_downloads). Pushed at
  // startup and re-pushed after the settings dialog closes.
  w_->pipeline_thread_->worker()->set_nexus_queue_downloads(
      Settings::instance().nexus_queue_downloads());
  // Push the network options once at startup so any startup-time fetch
  // (masterlists, update check, icon cache) sees the current Settings.
  engine::network::push_settings_to_network();

  connect(w_->pipeline_thread_->worker(), &PipelineWorker::download_auth_rejected, this,
          [this](const std::string &id, const std::string &reason) {
            if (stopping_)
              return;
            ui::report_error(tr("Nexus download failed (%1)").arg(QString::fromStdString(id)),
                             w_, QString::fromStdString(reason));
          });

  // Download finished (download-only, MO2 model): the row becomes Complete
  // with a real file path; installation is a separate user-triggered step.
  connect(
      w_->pipeline_thread_->worker(), &PipelineWorker::download_complete, this,
      [this](const std::string &id, bool success, const std::string &archive_path,
             const std::string &name) {
        auto *dt = w_->right_panel_->downloads_tab();
        if (dt) {
          if (!archive_path.empty())
            dt->set_file_path(id, archive_path);
          // Replace the "Mod #<id> - file <id>" placeholder with the real
          // name the provider resolved (empty = nothing available).
          if (!name.empty())
            dt->rename_download(id, name);
          dt->mark_complete(id, success);
        }
        // What the transfer was called. Falls back to the row key, which
        // is what the row still shows when the provider resolved no name.
        const std::string label = name.empty() ? id : name;
        engine::EventBus::instance().dispatch(
            success ? engine::events::kDownloadComplete
                    : engine::events::kDownloadFailed,
            engine::json_obj({{"id", id}, {"name", label}}));
        // MO2 shows a tray notification on completion and on failure
        // (downloadmanager.cpp:1825, :2405). There is no tray on this
        // platform, so the status bar is the surface - the same one every
        // other transient message uses, and the one the
        // "Show download notifications" setting has always claimed to
        // control.
        if (Settings::instance().show_download_notifications()) {
          if (success) {
            w_->on_notification(
                tr("Download complete"),
                tr("%1 is ready to be installed.").arg(QString::fromStdString(label)));
          } else {
            w_->on_notification(
                tr("Download failed"),
                tr("%1 failed to download.").arg(QString::fromStdString(label)));
          }
        }
        // Persist download state
        finish_transfer(id);
      });

  // Download metadata resolved by the provider right before the bytes flow:
  // replace the "Mod #<id> - file <id>" / "LoversLab file <id>" placeholder
  // with the real name immediately, instead of only when the download ends.
  // Prefer the source-resolved mod/file name; fall back to the raw archive
  // name (extension stripped) so the row is descriptive either way.
  connect(w_->pipeline_thread_->worker(), &PipelineWorker::download_meta, this,
          [this](const std::string &id, const std::string &archive_name,
                 const std::string &display_name) {
            auto *dt = w_->right_panel_->downloads_tab();
            if (!dt)
              return;
            // The bytes go to "<archive_name>.unfinished" until they are all in
            // and the row carries no file_path until then - record where they
            // are, so removing the row while it is still running takes the
            // partial with it instead of stranding it.
            dt->note_partial_archive(id, archive_name);
            std::string name = display_name;
            if (name.empty() && !archive_name.empty())
              name = std::filesystem::path(archive_name).stem().string();
            if (!name.empty())
              dt->rename_download(id, name);
          });

  // A Replace deleted the mod folder an earlier download had installed, so
  // that download is not installed any more. MO2 emits the same signal and
  // marks the download back as not-installed
  // (references/modorganizer/src/installationmanager.cpp:418-424 ->
  // mainwindow.cpp:507-510 -> downloadmanager.cpp:1594). Merge, Rename and
  // Cancel never reach here, so they leave the row alone.
  connect(w_->pipeline_thread_->worker(), &PipelineWorker::mod_replaced, this,
          [this](const std::string &archive_filename) {
            if (!w_->install_matches_instance())
              return;
            auto *dt = w_->right_panel_->downloads_tab();
            if (!dt)
              return;
            dt->mark_uninstalled(archive_filename);
            save_download_manifest();
          });

  // Install finished (user-triggered via the Downloads context menu or
  // double-click): add just the newly installed row to the mod list instead
  // of reloading the whole mods dir, and mark the entry Installed. The UI
  // lock put up at install_requested is released on every terminal signal
  // (success, failure, cancel). A failed install leaves the download row in
  // its download state - only a failed download marks it Failed.
  connect(
      w_->pipeline_thread_->worker(), &PipelineWorker::install_complete, this,
      [this](const std::string &mod_id, bool success, const std::string &error_message,
             const std::string &installed_folder, const std::string &archive_filename) {
        {
          QScopedValueRollback<bool> handling(handling_instance_work_, true);
          hide_install_progress();
          const bool same_instance = w_->install_matches_instance();
          const auto origin = w_->install_instance_root_.value_or(w_->current_instance_root_);
          w_->install_instance_root_.reset();
          w_->install_game_id_.clear();
          w_->unlock_ui();
          w_->install_pending_ = false;
          if (success && !same_instance) {
            QMessageBox::warning(w_, tr("Installation finished"),
                                 tr("Reopen the original instance to refresh its mods: %1")
                                     .arg(QString::fromStdString(origin.string())));
            return;
          }
          if (success && !w_->mod_list_->sync_installed_mod(installed_folder)) {
            if (QMessageBox::question(
                    w_, tr("Mod list out of date"),
                    tr("The installer finished, but the output folder could not be "
                       "scanned (%1). Reload the mod list from disk?")
                        .arg(QString::fromStdString(installed_folder))) == QMessageBox::Yes &&
                w_->current_instance_root_ == origin)
              w_->mod_list_->load_mods_from_game();
            return;
          }
          if (success) {
            w_->mod_list_->focus_installed_mod(installed_folder);
            // A reinstall uses the mod folder as its id. Fall back to the archive.
            if (auto *dt = w_->right_panel_->downloads_tab())
              dt->mark_installed(mod_id, archive_filename);
            save_download_manifest();
            check_mod_updates_after_install();
            engine::EventBus::instance().dispatch(engine::events::kModInstalled,
                                                  engine::json_obj({
                                                      {"mod", installed_folder},
                                                      {"name", installed_folder},
                                                  }));
          }
        }
        // A credential read may dispatch a switch or close. Persist and
        // notify first, and leave no rollback guard alive across that read.
        if (success) {
          record_installed_version(installed_folder);
          return;
        }

        // A failed install is otherwise completely silent: the progress
        // popup is gone and the row is unchanged, so a corrupt download, a
        // password-protected archive and a disk error would all look like
        // nothing happened. Report the reason the failing stage recorded.
        // A modal is the right weight here - only one install runs at a
        // time (the UI is locked for its duration), the progress popup has
        // just been torn down, and a row or status line would be missed.
        if (!stopping_) {
          const QString reason = QString::fromStdString(error_message);
          ui::report_error(tr("Installation failed"), w_,
                           reason.isEmpty()
                               ? tr("No reason was recorded. See the log for details.")
                               : reason);
        }
      });

  // Install canceled by the user (FOMOD wizard or overwrite dialog): NOT a
  // failure - leave the download in whatever state it had (no Failed mark).
  // Release the UI lock the same way as install_complete.
  connect(w_->pipeline_thread_->worker(), &PipelineWorker::install_canceled, this,
          [this](const std::string &) {
            hide_install_progress();
            w_->install_instance_root_.reset();
            w_->install_game_id_.clear();
            w_->unlock_ui();
            save_download_manifest();
            w_->install_pending_ = false;
          });

  // Forward install-stage progress (extract/copy) to the install progress
  // popup. Emitted on the worker thread; this connection auto-queues it.
  connect(w_->pipeline_thread_->worker(), &PipelineWorker::install_progress, this,
          &DownloadsController::update_install_progress);

  // A download was paused mid-fetch (partial file kept for resume).
  connect(w_->pipeline_thread_->worker(), &PipelineWorker::paused, this,
          [this](const std::string &id) {
            auto *dt = w_->right_panel_->downloads_tab();
            // Shutdown also aborts transfers. Leave interrupted rows in
            // Downloading so restore marks them failed, as the dialog says.
            if (stopping_)
              return;
            if (dt)
              dt->mark_paused(id);
            engine::EventBus::instance().dispatch(engine::events::kDownloadPaused,
                                                  engine::json_obj({{"id", id}}));
            finish_transfer(id);
          });

  // A download was cancelled mid-fetch (partial file dropped, no resume).
  connect(w_->pipeline_thread_->worker(), &PipelineWorker::cancelled, this,
          [this](const std::string &id) {
            auto *dt = w_->right_panel_->downloads_tab();
            if (dt)
              dt->mark_cancelled(id);
            finish_transfer(id);
          });

  // Forward download progress to the DownloadsTab
  connect(w_->pipeline_thread_->worker(), &PipelineWorker::download_progress, this,
          [this](const std::string &mod_id, int64_t dl, int64_t total, double speed) {
            auto *dt = w_->right_panel_->downloads_tab();
            if (dt)
              dt->update_progress(mod_id, dl, total, speed);
          });
}

void DownloadsController::setup_nxm_ipc() {
  // Start IPC server to receive nxm:// URLs from other GMM processes
  w_->nxm_ipc_ = new engine::NxmIpcServer(w_);
  if (w_->nxm_ipc_->startListening()) {
    connect(
        w_->nxm_ipc_, &engine::NxmIpcServer::nxmUrlReceived, this,
        [this](const QString &url) {
          std::string raw = url.toStdString();
          static const std::string prefix = "gmm://nexus/";
          if (raw.starts_with(prefix))
            raw = "nxm://" + raw.substr(prefix.size());
          const auto nxm = engine::Uri::Router::parse(raw);
          if (nxm.valid()) {
            handle_nxm_download(nxm);
            return;
          }
          const auto modl = engine::Uri::Router::parse_modl(raw);
          if (modl.valid())
            handle_modl_download(modl);
          else
            engine::Logger::instance().warn("[NXM-Parse] Invalid download link");
        });
  }
}

bool DownloadsController::confirm_close() {
  // Paused rows still guard directory rescans, but quitting does not
  // interrupt them. Only warn for transfers that are actually in flight.
  if (active_downloads_.empty() ||
      !Settings::instance().confirm_close_with_downloads())
    return true;

  QMessageBox box(w_);
  box.setWindowTitle(tr("Active Downloads"));
  box.setIcon(QMessageBox::Warning);
  box.setText(tr("Quitting will interrupt active downloads. Interrupted downloads "
                 "will be listed as failed. Paused downloads with a saved link "
                 "can be resumed."));
  auto *dont_ask = new QCheckBox(tr("Don't ask again"), &box);
  box.setCheckBox(dont_ask);
  auto *quit = box.addButton(tr("Quit"), QMessageBox::AcceptRole);
  auto *cancel = box.addButton(QMessageBox::Cancel);
  box.setDefaultButton(cancel);
  box.setEscapeButton(cancel);
  box.exec();
  if (box.clickedButton() != quit)
    return false;
  if (dont_ask->isChecked())
    Settings::instance().set_confirm_close_with_downloads(false);
  return true;
}

bool DownloadsController::pause_active_for_restart(std::function<bool()> ready) {
  if (restart_pending() || stopping_ || w_->install_pending_)
    return false;
  // Retry a failed pause save even if the transfer has already stopped.
  auto *tab = w_->right_panel_->downloads_tab();
  if (active_downloads_.empty() && tab && tab->has_active_download() &&
      !save_download_manifest()) {
    w_->on_notification(tr("Instance switch cancelled"),
                        tr("Could not save paused downloads. Check the download folder "
                           "and retry."));
    return false;
  }
  if (active_downloads_.empty() && !pending_lookups_)
    return ready();

  auto *worker = w_->pipeline_worker();
  if (!worker && !active_downloads_.empty())
    return false;
  restart_ready_ = std::move(ready);
  restart_timeout_.start(10000);
  for (const auto &id : active_downloads_) {
    QMetaObject::invokeMethod(worker, [worker, id] { worker->pause_download(id); },
                              Qt::QueuedConnection);
  }
  return true;
}

void DownloadsController::finish_transfer(const std::string &id) {
  const bool saved = save_download_manifest();
  active_downloads_.erase(id);
  if (!saved) {
    const bool switching = restart_pending();
    restart_timeout_.stop();
    restart_ready_ = {};
    w_->on_notification(switching ? tr("Instance switch cancelled") : tr("Downloads"),
                        tr("Could not save download information. Check the download folder "
                           "and retry."));
    return;
  }
  check_restart_ready();
}

void DownloadsController::check_restart_ready() {
  if (!restart_pending() || !active_downloads_.empty() || pending_lookups_)
    return;
  restart_timeout_.stop();
  auto ready = std::exchange(restart_ready_, {});
  ready();
}

bool DownloadsController::resume_link_rebuildable(const ui::DownloadMeta &meta) {
  // Check for the required fields before parsing the Nexus ID below.
  const bool nexus =
      !meta.parent_mod_id.empty() && meta.file_id > 0 && !meta.nexus_domain.empty();
  return nexus || !meta.direct_url.empty();
}

void DownloadsController::restore_resume_links() {
  auto *dt = w_->right_panel_->downloads_tab();
  if (!dt)
    return;
  // Only Paused rows act on a link (Resume is their action), so only they
  // need one rebuilt. deserialize() kept a Paused row exactly when its
  // identity is rebuildable, so the two sides agree by construction.
  for (const auto &meta : dt->to_metas()) {
    if (meta.state != ui::DownloadState::Paused)
      continue;
    if (!resume_link_rebuildable(meta))
      continue;
    const auto &id = meta.parent_mod_id;
    const auto *end = id.data() + id.size();
    int64_t mod_id = 0;
    const auto parsed = std::from_chars(id.data(), end, mod_id);
    if (parsed.ec == std::errc{} && parsed.ptr == end && mod_id > 0 &&
        meta.file_id > 0 && !meta.nexus_domain.empty()) {
      // A rebuilt Nexus link carries no download key: resuming it needs the
      // API key, and the resume path below says so when there is none.
      engine::Uri::NxmLink link;
      link.nexus_domain       = meta.nexus_domain;
      link.mod_id             = mod_id;
      link.file_id            = meta.file_id;
      if (link.valid()) {
        w_->nxm_links_[meta.id] = link;
        resume_download_dirs_[meta.id] = w_->downloads_dir_path();
        continue;
      }
    }
    if (meta.direct_url.empty())
      continue;
    if (meta.source == "LoversLab") {
      w_->url_downloads_[meta.id] = meta.direct_url;
    } else {
      // modl:// rows (ModPub and Manual): the direct URL is the transport,
      // and the restored link belongs to the active instance.
      engine::Uri::ModlLink link;
      link.game_id             = w_->current_game_id_;
      link.direct_url          = meta.direct_url;
      w_->modl_links_[meta.id] = link;
      resume_download_dirs_[meta.id] = w_->downloads_dir_path();
    }
  }
}

bool DownloadsController::save_download_manifest() {
  auto *dt = w_->right_panel_->downloads_tab();
  if (!dt)
    return false;
  const auto downloads_dir = w_->downloads_dir_path();
  return !downloads_dir.empty() && dt->save_changed_metas(downloads_dir, stopping_);
}

void DownloadsController::load_download_manifest() {
  auto *dt = w_->right_panel_->downloads_tab();
  if (!dt)
    return;
  auto downloads_dir = w_->downloads_dir_path();
  if (downloads_dir.empty())
    return;

  const auto legacy = w_->legacy_download_manifest_path();
  std::error_code ec;
  const bool has_legacy = !legacy.empty() && std::filesystem::exists(legacy, ec);
  // A retained manifest can predate later installs, hides and new downloads.
  // Restore those first, even if the legacy file cannot be read.
  const auto metas = read_download_metas(downloads_dir, !has_legacy && !ec);
  if (!metas.empty()) {
    dt->deserialize(metas_to_manifest_json(metas, downloads_dir), downloads_dir);
    dt->remember_restored_metas(downloads_dir);
  }

  if (ec) {
    engine::Logger::instance().warn("downloads: could not check legacy manifest");
    return;
  }
  if (has_legacy) {
    QFile file(QString::fromStdString(legacy.string()));
    if (std::filesystem::is_regular_file(std::filesystem::symlink_status(legacy, ec)) &&
        !ec && file.open(QIODevice::ReadOnly)) {
      const auto size = file.size();
      const auto json = file.readAll();
      const bool complete = file.error() == QFileDevice::NoError &&
                            json.size() == size && file.size() == size;
      file.close();
      if (complete && dt->migrate_legacy_manifest(json, downloads_dir, legacy)) {
        dt->remember_restored_metas(downloads_dir);
        return;
      }
    }
    engine::Logger::instance().warn("downloads: legacy manifest migration incomplete");
  }
}

void DownloadsController::wire_downloads_tab() {
  auto *dt = w_->right_panel_->downloads_tab();
  if (!dt)
    return;

  // Manifest first, then the dir scan: deserialize populates pipeline
  // entries (ids like "<mod_id>-<file_id>") before the scan, so their
  // archives are recognized as already-tracked instead of duplicated as
  // "Manual" rows.
  load_download_manifest();
  // Rebuild the resume links for the rows the manifest restored as Paused:
  // the link maps are in-memory only, so without this a download paused
  // before a restart could never be resumed after it.
  restore_resume_links();
  dt->set_downloads_dir(w_->downloads_dir_path());

  // Finish the drop before opening a wizard that can replace the tab.
  connect(dt, &DownloadsTab::packs_dropped, this,
          [this, origin = w_->current_instance_root_](const QStringList &packs) {
            if (origin != w_->current_instance_root_)
              return;
            for (const auto &pack : packs)
              w_->settings_->import_modpack(pack);
          }, Qt::QueuedConnection);
  connect(dt, &DownloadsTab::install_requested, this,
          [this](const std::string &mod_id, const std::filesystem::path &fp,
                 const std::string &source_type, const std::string &source_id,
                 int file_id, const std::string &display_name,
                 const std::string &page_url) {
            auto *worker = w_->pipeline_worker();
            if (!worker || w_->install_pending_ || w_->install_instance_root_ ||
                restart_pending())
              return;
            // Lock the interface for the duration of the install so the user
            // can't race it (re-trigger, edit the mod list, quit mid-copy).
            // Released by install_complete / install_canceled. OutputRequired
            // because the install's output is what completes it - MO2
            // overrides the lock_gui setting for exactly this case.
            w_->install_pending_ = true;
            w_->lock_ui(LockReason::OutputRequired);
            QMetaObject::invokeMethod(
                worker,
                [worker, mod_id, fp, source_type, source_id, file_id, display_name,
                 page_url]() {
                  worker->install_mod(
                      mod_id, fp.string(), source_type, source_id, file_id,
                      display_name, page_url);
                },
                Qt::QueuedConnection);
          });
  connect(dt, &DownloadsTab::loverslab_url_entered, this,
          &DownloadsController::start_loverslab_download);
  connect(dt, &DownloadsTab::pause_requested, this, [this](const std::string &id) {
    auto *worker = w_->pipeline_worker();
    if (!worker)
      return;
    QMetaObject::invokeMethod(
        worker,
        [worker, id]() {
          worker->pause_download(id);
        },
        Qt::QueuedConnection);
  });
  connect(dt, &DownloadsTab::cancel_requested, this, [this](const std::string &id) {
    auto *worker = w_->pipeline_worker();
    if (!worker)
      return;
    QMetaObject::invokeMethod(
        worker,
        [worker, id]() {
          worker->cancel_download(id);
        },
        Qt::QueuedConnection);
  });
  connect(dt, &DownloadsTab::resume_requested, this, [this](std::string id) {
    if (stopping_ || restart_pending())
      return;
    // A Nexus resume re-requests a signed CDN URL: the one the first attempt got
    // is either expired or single-use, so the bytes cannot simply be
    // continued without credentials. A still-valid download key in the link
    // is a credential of its own; without one, an API key is required
    // (MO2 wraps resume in loggedInAction, downloadstab.cpp:112). Resuming
    // without either would burn the retry budget and fail with a 403 the user
    // has no way to act on, so refuse first and say what to do.
    bool has_key = false;
    if (w_->nxm_links_.contains(id) && w_->nxm_links_.at(id).key.empty()) {
      // QtKeychain can dispatch a switch, shutdown or row removal. Resolve
      // all links and the worker only after the nested event loop returns.
      const auto generation = w_->settings_->instance_generation();
      QPointer<DownloadsController> self(this);
      has_key = engine::Source::Nexus::Auth::instance().has_api_key();
      if (!self || stopping_ || restart_pending() ||
          generation != w_->settings_->instance_generation())
        return;
    }
    auto *worker = w_->pipeline_worker();
    if (!worker)
      return;
    QScopedValueRollback<bool> handling(handling_instance_work_, true);
    // Resolve the links again after any nested keychain events. A removed
    // row must not be put back into Downloading without a transfer.
    auto it_nxm  = w_->nxm_links_.find(id);
    auto it_modl = w_->modl_links_.find(id);
    auto it_url  = w_->url_downloads_.find(id);
    if (it_nxm == w_->nxm_links_.end() && it_modl == w_->modl_links_.end() &&
        it_url == w_->url_downloads_.end()) {
      engine::Logger::instance().warn("[Downloads] Resume ignored for '" + id +
                                      "': no NXM/modl/URL link known this session");
      // The row offers Resume and says Paused, so a refusal the user cannot
      // see leaves a control that appears to do nothing. Say why, and say
      // what does work.
      w_->on_notification(tr("Cannot resume"),
                          tr("The download link for this entry is not known "
                             "after a restart. Download the file again from "
                             "the mod page."));
      return;
    }
    if (it_nxm != w_->nxm_links_.end()) {
      const auto &domain = it_nxm->second.nexus_domain;
      std::string game;
      if (w_->managed_games_)
        game = w_->managed_games_->game_id_for_domain(domain);
      if (game.empty() && w_->plugin_loader_ &&
          w_->plugin_loader_->nexus_domain_for(w_->current_game_id_) == domain)
        game = w_->current_game_id_;
      if (game.empty() || game != w_->current_game_id_) {
        w_->on_notification(tr("Cannot resume"),
                            tr("This Nexus link does not match the active game."));
        return;
      }
      const auto error = nexus_auth_error(it_nxm->second, has_key);
      if (!error.isEmpty()) {
        w_->on_notification(tr("Cannot resume"), error);
        return;
      }
    }

    const auto downloads_dir = w_->downloads_dir_path();
    if (downloads_dir.empty()) {
      w_->on_notification(tr("Downloads"), tr("No download folder is configured."));
      return;
    }
    auto *dtab = w_->right_panel_->downloads_tab();
    if (it_nxm == w_->nxm_links_.end() && it_modl != w_->modl_links_.end()) {
      if (!valid_direct_url(QUrl(QString::fromStdString(it_modl->second.direct_url),
                                 QUrl::StrictMode))) {
        w_->on_notification(tr("Cannot resume"), tr("Invalid HTTPS download link."));
        return;
      }
    }
    if (it_nxm != w_->nxm_links_.end() || it_modl != w_->modl_links_.end()) {
      const auto dir = resume_download_dirs_.find(id);
      if (dir == resume_download_dirs_.end() || dir->second.empty() ||
          dir->second != downloads_dir) {
        w_->on_notification(tr("Cannot resume"), tr("The download folder has changed."));
        return;
      }
    }
    if (dtab && dtab->blocks_refetch(id))
      return;
    if (!active_downloads_.insert(id).second)
      return;
    if (dtab)
      dtab->mark_downloading(id);
    auto reservation = dtab ? dtab->download_reservation(id) : nullptr;
    auto mods_dir = w_->mods_dir_path().string();
    // Nexus downloads resume with their original NXM link...
    if (it_nxm != w_->nxm_links_.end()) {
      QMetaObject::invokeMethod(
          worker,
          [worker, id, link = it_nxm->second, mods_dir, downloads_dir, reservation]() {
            worker->download_mod_to(id, link, mods_dir, downloads_dir, reservation);
          },
          Qt::QueuedConnection);
      return;
    }
    if (it_modl != w_->modl_links_.end()) {
      QMetaObject::invokeMethod(
          worker,
          [worker, id, link = it_modl->second, mods_dir, downloads_dir, reservation]() {
            worker->download_modl_to(id, link, mods_dir, downloads_dir, reservation);
          },
          Qt::QueuedConnection);
      return;
    }
    // ...LoversLab downloads resume with their original URL.
    if (it_url != w_->url_downloads_.end()) {
      auto url = it_url->second;
      QMetaObject::invokeMethod(
          worker,
          [worker, id, url, mods_dir, downloads_dir, reservation]() {
            worker->download_mod_url_to(id, url, mods_dir, downloads_dir, reservation);
          },
          Qt::QueuedConnection);
    }
  });
  connect(dt, &DownloadsTab::query_info_requested, this,
          &DownloadsController::query_download_info);
  connect(dt, &DownloadsTab::entry_removed, this, [this](const std::string &id) {
    w_->nxm_links_.erase(id);
    w_->modl_links_.erase(id);
    resume_download_dirs_.erase(id);
    w_->url_downloads_.erase(id);
    engine::EventBus::instance().dispatch(engine::events::kDownloadRemoved,
                                          engine::json_obj({{"id", id}}));
    save_download_manifest();
  });
  connect(dt, &DownloadsTab::entries_changed, this, [this]() {
    save_download_manifest();
  });
}

void DownloadsController::wire_saves_tab() {
  auto *st = w_->right_panel_->saves_tab();
  if (!st)
    return;

  // Saves live under documents/My Games/<game> (game_mygames_dir()). The
  // "Saves" leaf is knowledge-driven where the game plugin defines it; the
  // Bethesda-family default applies to Skyrim/FO4/etc. Games that keep saves
  // in Steam userdata instead (Isaac: userdata/<userid>/<appid>/remote via
  // the "steam_userdata_saves" hook) resolve there first.
  std::filesystem::path saves_dir;
  if (w_->knowledge_ != nullptr) {
    saves_dir = engine::resolve_steam_userdata_saves_dir(
        w_->current_game_id_, *w_->knowledge_, w_->platform_);
    if (saves_dir.empty()) {
      auto sub  = w_->knowledge_->get(w_->current_game_id_, "saves_subpath", "Saves");
      saves_dir = w_->game_mygames_dir() / sub;
    }
  }
  engine::Logger::instance().debug("Saves tab: scanning " + saves_dir.string());
  st->set_saves_dir(saves_dir);

  // Directory watch + scan triggers (Workspace-69xt, MO2 parity): the tab
  // watches its saves dir with a 500ms debounce and re-scans only while
  // visible, plus the lazy first-show scan (Workspace-ugm3) and the delete
  // flow below. No mod-list/plugin-driven rescans: earlier versions
  // re-scanned on every mod_list_changed (via refresh_plugins_tab) to keep
  // the missing-asset column in sync, but that made a separator fold/unfold
  // trigger a full save scan - so the missing-asset column now reflects
  // launch-time load order only.
  connect(st, &ui::SavesTab::delete_requested, this,
          &DownloadsController::on_saves_delete_requested);
  connect(st, &ui::SavesTab::information_requested, this,
          &DownloadsController::on_save_information_requested);
  connect(st, &ui::SavesTab::fix_missing_requested, this,
          &DownloadsController::on_save_fix_missing_requested);
  // On-demand fill: the tab emits this once when first shown (plus the
  // delete flow below re-scans directly). No eager scan at game load -
  // most sessions never open the Saves tab.
  connect(st, &ui::SavesTab::scan_requested, this,
          &DownloadsController::on_saves_refresh_requested);
}

void DownloadsController::on_saves_refresh_requested() {
  auto *st = w_->right_panel_->saves_tab();
  if (!st)
    return;

  ui::SavesScanRequest request;
  request.saves_dir = st->saves_dir();
  if (request.saves_dir.empty())
    return;
  // Knowledge-driven extensions (Workspace-e2td): Isaac saves are *.dat in
  // the userdata remote dir, Skyrim-family saves are *.ess. Defaults to
  // {"ess"} when the plugin declares no "save_extensions" hook.
  if (w_->knowledge_ != nullptr) {
    request.extensions =
        engine::save_extensions_for(*w_->knowledge_, w_->current_game_id_);
  } else {
    request.extensions = {"ess"};
  }
  request.game_id = w_->current_game_id_;
  // Workspace-69xt: knowledge-declared fast-scan format ("" = none, the
  // scan uses the full parser). The game plugin opts in with the
  // "save_fast_format" hook (e.g. Skyrim-family: "gamebryo-tesv").
  if (w_->knowledge_ != nullptr) {
    request.fast_format =
        engine::save_fast_format_for(*w_->knowledge_, w_->current_game_id_);
  }
  // Snapshot the plugin list so results reflect the load order at the moment
  // the refresh was asked for (missing-asset state moves with toggles).
  request.plugins       = w_->plugins_db_.plugins();
  request.mods_dir      = w_->mods_dir_path();
  request.overwrite_dir = w_->overwrite_dir_path();
  st->request_scan(std::move(request));
}

void DownloadsController::on_saves_delete_requested(const QStringList &filepaths) {
  // Trash (never permanent): engine::remove_path -> QDir::moveToTrash.
  for (const auto &fp : filepaths) {
    engine::remove_path(std::filesystem::path(fp.toStdString()),
                        /*permanent=*/false);
  }
  // The saved state no longer matches disk; re-scan.
  on_saves_refresh_requested();
}

void DownloadsController::on_save_information_requested(int row) {
  // The Saves tab is the source of truth for the current selection's data;
  // pull the parsed SaveGame + the scan's missing-assets list from there.
  // We take a LIVE snapshot of the load order here (not the scan-time one
  // baked into the request) so toggles since the scan show up.
  auto *st = w_->right_panel_->saves_tab();
  if (!st)
    return;
  const engine::SaveGame *save                         = st->save_at(row);
  const std::vector<engine::SaveMissingAsset> *missing = st->missing_at(row);
  if (!save)
    return;

  // ponytail: stack-alloc the dialog, run modal exec(); the dialog's
  // geometry is persisted via Settings so it remembers size/position.
  ui::SaveInfoDialog dlg(*save, w_->plugins_db_.plugins(),
                         missing ? *missing : std::vector<engine::SaveMissingAsset>{},
                         w_);
  dlg.exec();
}

// MO2 SavesTab::fixMods (savestab.cpp:280-305): show what the save needs,
// then enable every plugin that can be enabled and say plainly which cannot.
//
// MO2's ActivateModsDialog also activates the missing mods; installing a mod
// is a download, and this action cannot do that, so anything with no
// providing mod installed is reported instead of being quietly skipped.
void DownloadsController::on_save_fix_missing_requested(int row) {
  auto *st = w_->right_panel_->saves_tab();
  if (!st)
    return;
  const std::vector<engine::SaveMissingAsset> *missing = st->missing_at(row);
  if (!missing || missing->empty())
    return;

  QStringList enable_now;     // in the load order but switched off
  QStringList not_installed;  // no mod on disk provides them
  QStringList blocked;        // a plugin we depend on is off, so this cannot be on
  for (const auto &asset : *missing) {
    if (asset.providing_mods.empty()) {
      not_installed << QString::fromStdString(asset.plugin_name);
    } else if (asset.inactive) {
      enable_now << QString::fromStdString(asset.plugin_name);
    } else {
      blocked << QString::fromStdString(asset.plugin_name);
    }
  }

  QString body;
  if (!enable_now.isEmpty())
    body += tr("Enable these plugins, which this save needs:\n  %1\n\n")
                .arg(enable_now.join("\n  "));
  if (!not_installed.isEmpty())
    body += tr("These are not provided by any installed mod. Install a mod that "
               "provides them:\n  %1\n\n")
                .arg(not_installed.join("\n  "));
  if (!blocked.isEmpty())
    body += tr("These are in the load order but cannot be enabled yet, because a "
               "plugin they depend on is off. Fix that first:\n  %1\n")
                .arg(blocked.join("\n  "));

  if (enable_now.isEmpty()) {
    QMessageBox::information(w_, tr("Fix enabled mods"), body.trimmed());
    return;
  }

  TaskDialog dlg(w_, tr("Fix enabled mods"));
  dlg.main(tr("Fix this save"));
  dlg.content(body.trimmed());
  dlg.add_button({tr("Enable"), QString(), QMessageBox::Ok});
  if (dlg.exec() != QMessageBox::Ok)
    return;

  QStringList failed;
  for (const auto &name : enable_now) {
    std::string err;
    if (!w_->plugins_db_.set_enabled(name.toStdString(), true, &err)) {
      failed << QStringLiteral("%1 (%2)").arg(name, QString::fromStdString(err));
    }
  }
  w_->plugins_db_.save_profile(w_->profiles_dir_path(), w_->current_profile_name_);
  if (auto *pt = w_->right_panel_->plugins_tab())
    pt->sync_enabled(w_->plugins_db_.plugins());

  if (!failed.isEmpty()) {
    QMessageBox::warning(
        w_, tr("Fix enabled mods"),
        tr("These could not be enabled:\n  %1").arg(failed.join("\n  ")));
  }
  // The save's missing list is now stale: it was computed against the load
  // order this action just changed. A re-scan is what makes the column and
  // the menu gate tell the truth again.
  on_saves_refresh_requested();
}

// The metadata owner drops queued completions during teardown. Count a
// lookup until the GUI has applied its result so a restart waits for writes.
void DownloadsController::start_lookup(std::function<ApplyLookup()> lookup) {
  ++pending_lookups_;
  auto apply = std::make_shared<ApplyLookup>();
  auto *thread = QThread::create([apply, lookup = std::move(lookup)] {
    *apply = lookup();
  });
  connect(thread, &QThread::finished, metadata_jobs_.get(), [this, apply] {
    QPointer<DownloadsController> self(this);
    if (*apply)
      (*apply)();
    if (!self)
      return;
    --pending_lookups_;
    check_restart_ready();
  });
  start_metadata_job(thread);
}

void DownloadsController::query_download_info(const std::string &id,
                                              const std::filesystem::path &file_path,
                                              const std::string &source_type,
                                              const std::string &page_url,
                                              const std::string &domain) {
  if (stopping_ || restart_pending())
    return;
  auto *provider = engine::Source::Registry::instance().provider_for(source_type);
  if (!provider || id.empty() || file_path.empty() ||
      !std::filesystem::exists(file_path))
    return;

  // Game context the row itself may not carry: a Manual row is identified
  // within the game it sits in (MO2 queries m_ManagedGame,
  // downloadmanager.cpp:1159-1167).
  std::string game_domain = domain;
  if (game_domain.empty() && w_->mod_list_)
    game_domain = w_->mod_list_->current_nexus_domain().toStdString();

  // Hashing a multi-gigabyte archive and waiting on the source both take
  // seconds: off the GUI thread, exactly like the installed-version lookup
  // above. The row is updated on the GUI thread when the answer lands.
  // The provider pointer is stable: the registry owns its providers for the
  // process lifetime and nothing unregisters them.
  if (!metadata_jobs_)
    return;
  const auto generation = w_->instance_generation_;
  const auto settings_generation = w_->settings_->instance_generation();
  QPointer<DownloadsController> self(this);
  std::string api_key;
  if (source_type == "nexus")
    api_key = engine::Source::Nexus::Auth::instance().get_api_key();
  // QtKeychain can run a nested event loop during the read.
  if (!self || !metadata_jobs_ || stopping_ || restart_pending() ||
      generation != w_->instance_generation_ ||
      settings_generation != w_->settings_->instance_generation())
    return;
  start_lookup([this, generation, origin = w_->current_instance_root_, id,
                file_path, provider, source_type, page_url, game_domain,
                api_key]() -> ApplyLookup {
    // MO2 hashes in 10 MiB steps behind a progress dialog
    // (downloadmanager.cpp:1206-1230); the step size only matters for its
    // progress bar, so a plain chunked read does the same job without one.
    QCryptographicHash hash(QCryptographicHash::Md5);
    QFile file(QString::fromStdString(file_path.string()));
    if (!file.open(QIODevice::ReadOnly)) {
      engine::Logger::instance().warn("[Downloads] Query Info: cannot open '" +
                                      file_path.string() + "'");
      return {};
    }
    constexpr qint64 kChunk = 10 * 1024 * 1024;
    while (!file.atEnd()) {
      if (QThread::currentThread()->isInterruptionRequested())
        return {};
      hash.addData(file.read(kChunk));
    }
    file.close();
    if (QThread::currentThread()->isInterruptionRequested())
      return {};

    engine::Source::DownloadInfoQuery query;
    query.page_url     = page_url;
    query.md5_hex      = hash.result().toHex().toStdString();
    query.archive_name = file_path.filename().string();
    query.domain       = game_domain;
    const auto result = source_type == "nexus" ? query_nexus_info(query, api_key)
                                               : provider->query_info(query);
    engine::Logger::instance().debug(
        "[Downloads] Query Info for '" + id + "' via " + source_type +
        ": outcome=" + std::to_string(static_cast<int>(result.outcome)) +
        (result.outcome == engine::Source::DownloadInfoResult::Outcome::Matched
             ? " mod_id=" + std::to_string(result.mod_id) +
                   " file_id=" + std::to_string(result.file_id)
             : ""));
    const std::string source_display = provider->display_name();
    return [this, generation, origin, id, source_type, source_display, result] {
      if (generation != w_->instance_generation_ || origin != w_->current_instance_root_)
        return;
      auto *tab = w_->right_panel_->downloads_tab();
      if (!tab)
        return;
      using Outcome = engine::Source::DownloadInfoResult::Outcome;
      switch (result.outcome) {
      case Outcome::Matched: {
        tab->apply_query_info(id, source_type, result);
        save_download_manifest();
        const std::string label = result.name.empty() ? id : result.name;
        w_->on_notification(tr("Metadata updated"),
                            tr("%1 is now identified on %2.")
                                .arg(QString::fromStdString(label),
                                     QString::fromStdString(source_display)));
        break;
      }
      case Outcome::NotFound:
        w_->on_notification(
            tr("No match found"),
            tr("No file on the source matches this download's contents. "
               "It may have been renamed or removed."));
        break;
      case Outcome::Ambiguous:
        // The no-guess rule: several files match and none of the
        // tie-breakers separates them. Writing a guess would put wrong
        // metadata on the row permanently, so nothing is written.
        w_->on_notification(
            tr("Match is ambiguous"),
            tr("This download matches several files on the source and "
               "no single one could be identified. Nothing was changed."));
        break;
      case Outcome::Unreachable:
        w_->on_notification(tr("Source unreachable"),
                            tr("The request failed. Try again later."));
        break;
      case Outcome::Unsupported:
        // The source cannot answer for what this row carries (e.g. no
        // game domain is known to ask in). Nothing is written.
        w_->on_notification(
            tr("Cannot query info"),
            tr("This download's source cannot identify it from what the "
               "row carries."));
        break;
      }
    };
  });
}

void DownloadsController::update_install_progress(const std::string &mod_id,
                                                  int percent,
                                                  const std::string &status) {
  // An interactive prompt (FOMOD wizard, overwrite, ...) is open: updates
  // queued before it appeared must not re-show the popup over it.
  if (stopping_ || prompt_open_)
    return;
  // A new install resets the popup (title, bar) and (re)arms the deferred
  // show. Subsequent updates for the same install just refresh it.
  if (mod_id != w_->active_install_progress_id_) {
    w_->active_install_progress_id_ = mod_id;
    if (!w_->install_progress_dialog_) {
      w_->install_progress_dialog_ = new ui::InstallProgressDialog(w_);
      connect(w_->install_progress_dialog_, &InstallProgressDialog::cancel_requested,
              this, [this]() {
                if (auto *worker = w_->pipeline_worker())
                  worker->request_install_cancel();
              });
      connect(w_->pipeline_worker(), &PipelineWorker::install_cancel_closed, this,
              [this]() { w_->install_progress_dialog_->set_cancel_enabled(false); });
    }
    w_->install_progress_dialog_->begin(tr("Installing…"));
    w_->install_progress_dialog_->set_cancel_enabled(
        w_->pipeline_worker() && w_->pipeline_worker()->can_cancel_install());
    if (!w_->install_progress_show_timer_) {
      w_->install_progress_show_timer_ = new QTimer(w_);
      w_->install_progress_show_timer_->setSingleShot(true);
      connect(w_->install_progress_show_timer_, &QTimer::timeout, this, [this]() {
        if (w_->install_progress_dialog_)
          w_->install_progress_dialog_->show();
      });
    }
    // ~300ms delay so a quick install never flashes the dialog (MO2
    // behaves the same way - the popup only appears for the slow part).
    w_->install_progress_show_timer_->start(300);
  } else if (w_->install_progress_dialog_ &&
             !w_->install_progress_dialog_->isVisible()) {
    // The dialog was hidden by an interactive install dialog (FOMOD wizard,
    // name confirm, overwrite) - it is back to being informative now, so
    // show it immediately (the 300ms delay already elapsed long ago).
    w_->install_progress_dialog_->show();
  }

  if (w_->install_progress_dialog_) {
    w_->install_progress_dialog_->set_status(QString::fromStdString(status), percent);
  }
}

bool DownloadsController::cancel_install_prompts() {
  stopping_ = true;
  restart_timeout_.stop();
  restart_ready_ = {};
  hide_install_progress();
  if (!prompt_open_)
    return true;

  // A tray quit can arrive inside exec(). Reject nested dialogs too, then
  // let run_install_prompt retry close once its worker callback can return.
  for (auto *dialog : w_->findChildren<QDialog *>(QString(), Qt::FindDirectChildrenOnly)) {
    if (!dialog->isVisible() || !dialog->isModal())
      continue;
    if (qobject_cast<FomodWizardDialog *>(dialog) ||
        qobject_cast<QueryOverwriteDialog *>(dialog) ||
        qobject_cast<InstallNameDialog *>(dialog) ||
        qobject_cast<LayoutDialog *>(dialog) || qobject_cast<QInputDialog *>(dialog)) {
      for (auto *child : dialog->findChildren<QDialog *>()) {
        if (child->isVisible())
          child->reject();
      }
      dialog->reject();
      break;
    }
  }
  return false;
}

void DownloadsController::hide_install_progress() {
  w_->active_install_progress_id_.clear();
  if (w_->install_progress_show_timer_)
    w_->install_progress_show_timer_->stop();
  if (w_->install_progress_dialog_)
    w_->install_progress_dialog_->hide();
}

QString DownloadsController::nexus_auth_error(const engine::Uri::NxmLink &link,
                                              bool has_api_key) {
  // The provider uses the API key alone only when there is no signed key.
  if (link.key.empty()) {
    if (!has_api_key) {
      engine::Logger::instance().warn("[NXM-Download] No download key or API key");
      return tr("This Nexus link has no download key. Get a new link from the "
                "mod page or add a Nexus API key under Settings > Sources.");
    }
    engine::Logger::instance().debug("[NXM-Download] Using Nexus API key fallback");
    return {};
  }

  if (link.expire > 0 && link.expire <= QDateTime::currentSecsSinceEpoch()) {
    engine::Logger::instance().warn("[NXM-Download] Signed download link expired");
    return tr("This Nexus download link has expired. Get a new link from the "
              "mod page.");
  }
  return {};
}

std::string DownloadsController::start_url(const QString &url) {
  const std::string raw = url.toStdString();
  const auto nxm        = engine::Uri::Router::parse(raw);
  if (nxm.valid() && !nxm.is_collection) {
    handle_nxm_download(nxm);
    return std::to_string(nxm.mod_id) + "-" + std::to_string(nxm.file_id);
  }
  const auto modl = engine::Uri::Router::parse_modl(raw);
  if (!modl.valid())
    return {};
  handle_modl_download(modl);
  return raw;
}

void DownloadsController::handle_nxm_download(const engine::Uri::NxmLink &request) {
  const auto link = request;
  if (stopping_ || restart_pending())
    return;
  engine::Logger::instance().debug("[NXM-Download] handle_nxm_download called");
  if (!link.valid()) {
    engine::Logger::instance().warn(
        "[NXM-Download] Invalid NXM link received");
    return;
  }

  engine::Logger::instance().debug(
      "[NXM-Download] Parsed link: domain=" + link.nexus_domain +
      " mod_id=" + std::to_string(link.mod_id) +
      " file_id=" + std::to_string(link.file_id));

  if (!link.is_collection && (link.mod_id <= 0 || link.file_id <= 0 ||
                              link.file_id > std::numeric_limits<int>::max())) {
    engine::Logger::instance().warn("[NXM-Download] Missing mod or file id");
    QMessageBox::information(w_, tr("NXM Download"),
                             tr("That Nexus link does not point at a single file.\n\n"
                                "Download each file from the mod page instead."));
    return;
  }

  // The parser checks syntax only. Managed domains take precedence, then
  // loaded plugins can identify a game for the instance chooser.
  std::string matched_game_id;
  if (w_->managed_games_) {
    matched_game_id = w_->managed_games_->game_id_for_domain(link.nexus_domain);
    engine::Logger::instance().debug(
        "[NXM-Download] Managed games lookup for domain '" + link.nexus_domain +
        "': " + (matched_game_id.empty() ? "no match" : "matched " + matched_game_id));
  } else {
    engine::Logger::instance().debug(
        "[NXM-Download] No managed_games_ available for domain lookup");
  }

  // Fallback: try matching via loaded plugins
  if (matched_game_id.empty() && w_->plugin_loader_) {
    engine::Logger::instance().debug(
        "[NXM-Download] Falling back to plugin loader for domain '" +
        link.nexus_domain + "'");
    for (const auto &p : w_->plugin_loader_->plugins()) {
      if (p.nexus_domain == link.nexus_domain) {
        matched_game_id = p.game_id;
        engine::Logger::instance().debug(
            "[NXM-Download] Plugin fallback matched: game_id=" + matched_game_id);
        break;
      }
    }
    if (matched_game_id.empty()) {
      engine::Logger::instance().debug(
          "[NXM-Download] Plugin fallback: no plugin matches domain '" +
          link.nexus_domain + "'");
    }
  }

  if (matched_game_id.empty()) {
    engine::Logger::instance().warn("[NXM-Download] No game found for domain: " +
                                    link.nexus_domain);
    QMessageBox::warning(w_, tr("NXM Download"),
                         tr("Unknown Nexus Mods domain: %1\nNo game plugin "
                            "supports this domain.")
                             .arg(QString::fromStdString(link.nexus_domain)));
    return;
  }

  const auto expired = [&] {
    if (!link.expire || link.expire > QDateTime::currentSecsSinceEpoch())
      return false;
    QMessageBox::information(
        w_, tr("NXM Download"),
        tr("This link has expired. Request a new download on Nexus Mods."));
    return true;
  };
  if (expired())
    return;

  // A collection link names a list of mods for the link's game, not a file, so
  // there is no download row to queue and no file id to key one by. It goes to
  // the collection flow, which asks where the mods should go first. This is
  // also the point where the link's game is known, which is what that flow
  // needs - so it sits here rather than above the managed-game check, since a
  // collection may legitimately create the instance it installs into.
  if (link.is_collection) {
    engine::Logger::instance().debug(
        "[NXM-Collection] Collection link for game '" + matched_game_id + "': " +
        (link.collection_revision > 0
             ? "revision " + std::to_string(link.collection_revision)
             : std::string("latest revision")));
    const auto request = matched_game_id + ":collection:" + link.collection_id +
                         ":" + std::to_string(link.collection_revision);
    if (!choosing_instance_.insert(request).second)
      return;
    QPointer<DownloadsController> owner(this);
    const auto clear = qScopeGuard([&] {
      if (owner)
        owner->choosing_instance_.erase(request);
    });
    w_->settings_->handle_collection_link(link, matched_game_id);
    return;
  }

  if (!w_->managed_games_)
    return;

  // A modal chooser runs a nested event loop. Suppress another delivery of
  // this file while it is open, but let other files queue independently.
  if (matched_game_id != w_->current_game_id_ ||
      !w_->managed_games_->is_managed(matched_game_id)) {
    const auto request = matched_game_id + ":" + std::to_string(link.mod_id) +
                         ":" + std::to_string(link.file_id);
    if (!choosing_instance_.insert(request).second)
      return;
    QPointer<DownloadsController> owner(this);
    const auto clear = qScopeGuard([&] {
      if (owner)
        owner->choosing_instance_.erase(request);
    });
    if (!w_->settings_->choose_download_instance(matched_game_id, link) || !owner ||
        w_->current_game_id_ != matched_game_id || expired())
      return;
  }
  // set_game_info asks for Nexus registration on startup and live switches.
  // Declining that prompt must also decline the pending download.
  if (!w_->managed_games_->is_managed(matched_game_id))
    return;

  // QtKeychain can pump GUI events. Validate the instance again before
  // resolving the destination, tab or worker. Signed links need no lookup.
  const auto generation = w_->settings_->instance_generation();
  QPointer<DownloadsController> self(this);
  const bool has_key =
      link.key.empty() && engine::Source::Nexus::Auth::instance().has_api_key();
  if (!self || stopping_ || restart_pending() ||
      generation != w_->settings_->instance_generation() || expired())
    return;
  const auto error = nexus_auth_error(link, has_key);
  if (!error.isEmpty()) {
    QMessageBox::information(w_, tr("NXM Download"), error);
    return;
  }

  const auto downloads_dir = w_->downloads_dir_path();
  if (downloads_dir.empty()) {
    w_->on_notification(tr("Downloads"), tr("No download folder is configured."));
    return;
  }
  auto *worker = w_->pipeline_worker();
  if (!worker)
    return;
  // Route to the active instance - start download via pipeline worker
  engine::Logger::instance().debug(
      "[NXM-Download] Starting download for game: " + w_->current_game_name_ +
      " (mod_id=" + std::to_string(link.mod_id) +
      ", file_id=" + std::to_string(link.file_id) + ")");

  QScopedValueRollback<bool> handling(handling_instance_work_, true);
  // Show in DownloadsTab immediately. The entry key is "<mod_id>-<file_id>"
  // so Main and Optional files of the same mod page stay separate entries.
  const auto mod_id  = std::to_string(link.mod_id);
  const auto file_id = std::to_string(link.file_id);
  const auto key     = mod_id + "-" + file_id;

  // A removed row may still own a transfer until its terminal signal.
  if (active_downloads_.contains(key))
    return;
  auto *dt = w_->right_panel_->ensure_downloads_tab();
  // Did this call make the row, or did one already exist?
  //
  // add_download() starts a fresh row in Downloading - it is the pre-fetch
  // state, set before any worker runs. blocks_refetch() refuses Downloading,
  // so asking it about a row this call just created asks whether the row
  // blocks itself: it always answers yes, and the transfer is never
  // dispatched. The transfer is only ever in flight for a row that was ALREADY
  // here when this link arrived, which is exactly the case add_download()
  // reports false for.
  bool added_row = false;
  if (dt) {
    added_row =
        dt->add_download(key,
                         tr("Mod #%1 - file %2")
                             .arg(QString::fromStdString(mod_id))
                             .arg(link.file_id)
                             .toStdString(),
                         "Nexus Mods", {}, link.nexus_domain, link.file_id, mod_id);
    engine::Logger::instance().debug(std::string("[NXM-Download] ") +
                                     (added_row ? "Added" : "Reused") +
                                     " download entry in DownloadsTab: " + key);

    if (!added_row) {
      if (dt->blocks_refetch(key))
        return;
      // Legacy row IDs and fallback archive names are both numeric pairs.
      // Never reuse another domain's partial file in a shared folder.
      const auto existing = w_->nxm_links_.find(key);
      bool conflict = existing != w_->nxm_links_.end() &&
                      existing->second.nexus_domain != link.nexus_domain;
      if (existing == w_->nxm_links_.end()) {
        for (const auto &meta : dt->to_metas()) {
          if (meta.id == key) {
            conflict = (!meta.nexus_domain.empty() && meta.nexus_domain != link.nexus_domain) ||
                       (!meta.partial_file.empty() &&
                        (meta.nexus_domain != link.nexus_domain ||
                         meta.parent_mod_id != mod_id || meta.file_id != link.file_id));
            break;
          }
        }
      }
      if (conflict) {
        w_->on_notification(tr("NXM Download"),
                            tr("Another Nexus game uses this file ID in the download "
                               "folder. Choose a separate folder for this instance."));
        return;
      }
    }
    // FetchStage resolves both names in one authenticated file request
    // and emits download_meta before transferring the archive.
  } else {
    engine::Logger::instance().warn(
        "[NXM-Download] DownloadsTab not available, cannot add entry");
  }

  if (!active_downloads_.insert(key).second)
    return;
  if (w_->isActiveWindow() && !w_->isMinimized())
    w_->right_panel_->show_downloads_tab();

  // Keep the NXM link so a paused download can be resumed later.
  w_->nxm_links_[key] = link;
  resume_download_dirs_[key] = downloads_dir;

  // Re-assert Downloading. On a fresh row that only rebuilds the progress bar
  // add_download just made; on a Failed or Paused one it is the retry path -
  // update_progress ignores a row that is not Downloading, so without this the
  // bar never moves.
  if (dt)
    dt->mark_downloading(key);
  auto reservation = dt ? dt->download_reservation(key) : nullptr;

  // Build paths for the pipeline context
  auto mods_dir = w_->mods_dir_path();
  engine::Logger::instance().debug("[NXM-Download] Pipeline paths: mods_dir=" +
                                   mods_dir.string());

  // Invoke the pipeline worker asynchronously (download only - install is a
  // separate user-triggered step)
  engine::Logger::instance().debug(
      "[NXM-Download] Invoking download_mod on pipeline worker");
  QMetaObject::invokeMethod(
      worker,
      [worker, key, link, mods_dir, downloads_dir, reservation]() {
        engine::Logger::instance().debug(
            "[NXM-Download] Lambda executing on worker thread, calling download_mod");
        worker->download_mod_to(key, link, mods_dir.string(), downloads_dir, reservation);
      },
      Qt::QueuedConnection);

  engine::Logger::instance().debug("[NXM-Download] Download queued for mod " + mod_id +
                                   " file " + file_id);
}

void DownloadsController::handle_modl_download(const engine::Uri::ModlLink &request) {
  const auto link = request;
  if (stopping_ || restart_pending())
    return;
  if (!link.valid()) {
    engine::Logger::instance().warn("Invalid modl link received");
    return;
  }

  engine::Logger::instance().debug("modl download: game=" + link.game_id);

  // Match the host against loaded plugin game_ids. modl is site-agnostic
  // (mod.pub + anywhere), so there is no managed_games.json lookup to do
  // and no Nexus-style "is_managed" gate - the host is the source of truth.
  std::string matched_game_id;
  if (w_->plugin_loader_) {
    for (const auto &p : w_->plugin_loader_->plugins()) {
      if (p.game_id == link.game_id) {
        matched_game_id = p.game_id;
        break;
      }
    }
  }

  if (matched_game_id.empty() && link.game_id != "other") {
    QMessageBox::warning(
        w_, tr("Modl Download"),
        tr("Unknown modl host: %1\nNo game plugin supports this game id.")
            .arg(QString::fromStdString(link.game_id)));
    return;
  }

  // Active instance must match the host. "other" is the catch-all: fall
  // through to the active instance without changing it.
  if (matched_game_id != w_->current_game_id_ && link.game_id != "other") {
    QMessageBox::information(
        w_, tr("Modl Download"),
        tr("This mod is for %1, but the active instance is %2.\n"
           "Switch to the correct instance first.")
            .arg(QString::fromStdString(
                w_->plugin_loader_->display_name_for(matched_game_id)))
            .arg(QString::fromStdString(w_->current_game_name_)));
    return;
  }

  const QUrl url(QString::fromStdString(link.direct_url), QUrl::StrictMode);
  if (!valid_direct_url(url)) {
    QMessageBox::warning(w_, tr("Modl Download"), tr("Invalid HTTPS download link."));
    return;
  }

  const auto game_id       = w_->current_game_id_;
  const auto instance_root = w_->current_instance_root_;
  const auto downloads_dir = w_->downloads_dir_path();
  const auto mods_dir      = w_->mods_dir_path();
  if (game_id.empty() || downloads_dir.empty() || !w_->pipeline_thread_) {
    QMessageBox::warning(w_, tr("Modl Download"),
                         tr("Open a game instance before downloading."));
    return;
  }

  // Show only the origin. Signed links can carry secrets in the path or query.
  QMessageBox confirm(w_);
  confirm.setWindowTitle(tr("Modl Download"));
  confirm.setIcon(QMessageBox::Question);
  confirm.setTextFormat(Qt::PlainText);
  confirm.setText(tr("Download a file from %1?\n\nGame: %2\nSave to: %3")
                      .arg(url.toString(QUrl::RemoveUserInfo | QUrl::RemovePath |
                                        QUrl::RemoveQuery | QUrl::RemoveFragment |
                                        QUrl::FullyEncoded),
                           QString::fromStdString(w_->current_game_name_),
                           QString::fromStdString(downloads_dir.string())));
  confirm.setStandardButtons(QMessageBox::Yes | QMessageBox::Cancel);
  confirm.setDefaultButton(QMessageBox::Cancel);
  const auto generation = w_->settings_->instance_generation();
  QPointer<DownloadsController> self(this);
  if (confirm.exec() != QMessageBox::Yes || !self || stopping_ || restart_pending() ||
      generation != w_->settings_->instance_generation())
    return;

  // The modal event loop may have changed the active instance or its paths.
  auto *worker = w_->pipeline_worker();
  if (!worker || game_id != w_->current_game_id_ ||
      instance_root != w_->current_instance_root_ ||
      downloads_dir != w_->downloads_dir_path() || mods_dir != w_->mods_dir_path())
    return;

  QScopedValueRollback<bool> handling(handling_instance_work_, true);
  // Entry key: hash the direct URL to keep map keys free of '/' (and
  // idempotent across re-clicks of the same modl link). Use a process-
  // stable hash so the manifest key survives a restart - resume would
  // otherwise look up a different id and re-fetch from byte zero.
  const std::string key = "modl-" + std::to_string(stable_hash64(link.direct_url));

  // Source attribution comes from the direct URL's host (modl is a
  // transport, not a source). mod.pub -> ModPub; anything else -> Manual.
  const auto derived =
      engine::Uri::Router::derive_source_from_direct_url(link.direct_url);
  std::string source_label;
  std::string row_name;
  std::string page_url;
  if (derived.source_type == "modpub") {
    source_label = "ModPub";
    row_name     = tr("ModPub download").toStdString();
    // Use the modl:// URL (carries game_id context) as the page URL until
    // the mod.pub page is visited; the install path will fall back to it.
    page_url = link.full_url;
  } else {
    source_label = "Manual";
    row_name     = tr("Download").toStdString();
    page_url     = link.direct_url;
  }

  // A removed row may still own a transfer until its terminal signal.
  if (active_downloads_.contains(key))
    return;
  auto *dt = w_->right_panel_->ensure_downloads_tab();
  // Same contract as the NXM path: only a row that already existed can be a
  // transfer in flight. add_download() puts a new row in Downloading, which
  // blocks_refetch refuses, so asking about a row this call just created
  // refuses the download that the row was created for.
  const bool added_row =
      dt && dt->add_download(key, row_name, source_label, {}, {}, 0, {}, page_url);

  // Same repeat-link guard as the NXM path: an entry that is already fetching
  // or already on disk must not be fetched a second time. A row this call just
  // added is neither - it has no worker and no bytes yet.
  if (dt && !added_row && dt->blocks_refetch(key, link.direct_url)) {
    engine::Logger::instance().debug("[modl] '" + key +
                                     "' is already queued or on disk; not re-fetching");
    return;
  }

  if (!active_downloads_.insert(key).second)
    return;
  if (w_->isActiveWindow() && !w_->isMinimized())
    w_->right_panel_->show_downloads_tab();

  // Keep the modl link so a paused download can be resumed later.
  w_->modl_links_[key] = link;
  resume_download_dirs_[key] = downloads_dir;
  // Persist the direct URL on the row: the in-memory link map does not
  // survive a restart, and this is what makes the row resumable after one.
  if (dt)
    dt->note_direct_url(key, link.direct_url);

  if (dt)
    dt->mark_downloading(key);
  auto reservation = dt ? dt->download_reservation(key) : nullptr;

  QMetaObject::invokeMethod(
      worker,
      [worker, key, link, mods_dir, downloads_dir, reservation]() {
        worker->download_modl_to(key, link, mods_dir.string(), downloads_dir, reservation);
      },
      Qt::QueuedConnection);

  engine::Logger::instance().debug("modl download queued: " + key);
}

void DownloadsController::start_loverslab_download(const std::string &request) {
  const auto url = request;
  if (stopping_ || restart_pending())
    return;
  if (!engine::Source::LoversLab::Provider::is_loverslab_url(url)) {
    QMessageBox::warning(
        w_, tr("Download from URL"),
        tr("Not a LoversLab download link.\n\n"
           "Right-click a file's Download button on loverslab.com and copy "
           "the link address (it ends in ?do=download), then paste it here."));
    return;
  }

  const auto generation = w_->settings_->instance_generation();
  QPointer<DownloadsController> self(this);
  const bool has_cookie = engine::Source::LoversLab::Auth::instance().has_cookie();
  if (!self || stopping_ || restart_pending() ||
      generation != w_->settings_->instance_generation())
    return;
  auto *worker = w_->pipeline_worker();
  if (!worker)
    return;
  if (!has_cookie) {
    QMessageBox::information(
        w_, tr("Download from URL"),
        tr("No LoversLab session cookie is configured.\n\n"
           "LoversLab has no public API, so downloads need the session "
           "cookie from a signed-in browser tab. Set it under Settings > "
           "Sources > LoversLab, then try again."));
    return;
  }

  QScopedValueRollback<bool> handling(handling_instance_work_, true);
  // Redact the CSRF token in logs - it is a session-bound secret. The shared
  // redactor replaces the csrfKey=-only scrub this line used before and also
  // covers any other sensitive parameter the URL may carry.
  const std::string log_url = engine::network::redaction::redact_url(url);
  engine::Logger::instance().debug("LoversLab download: " + log_url);

  const auto downloads_dir = w_->downloads_dir_path();
  if (downloads_dir.empty()) {
    w_->on_notification(tr("Downloads"), tr("No download folder is configured."));
    return;
  }
  // Entry key is the file id when the URL carries one, else a stable hash
  // (keeps map keys and archive-name fallbacks free of '/' characters).
  // Use a process-stable hash so a paused LoversLab download can be resumed
  // after a restart - std::hash<std::string> is randomized on libstdc++.
  std::string file_id = engine::Source::LoversLab::Provider::extract_file_id(url);
  const std::string key =
      file_id.empty() ? "ll-" + std::to_string(stable_hash64(url)) : file_id;

  // A removed row may still own a transfer until its terminal signal.
  if (active_downloads_.contains(key))
    return;
  auto *dt = w_->right_panel_->ensure_downloads_tab();
  // Same contract as the NXM path: only a row that already existed can be a
  // transfer in flight. add_download() puts a new row in Downloading, which
  // blocks_refetch refuses, so asking about a row this call just created
  // refuses the download that the row was created for.
  const bool added_row =
      dt &&
      dt->add_download(
          key, tr("LoversLab file %1").arg(QString::fromStdString(key)).toStdString(),
          "LoversLab", {}, {}, 0, {},
          engine::Source::LoversLab::Provider::mod_page_url(url));

  // Same repeat-link guard as the NXM path: an entry that is already fetching
  // or already on disk must not be fetched a second time. A row this call just
  // added is neither - it has no worker and no bytes yet.
  if (dt && !added_row && dt->blocks_refetch(key, url)) {
    engine::Logger::instance().debug("[LoversLab] '" + key +
                                     "' is already queued or on disk; not re-fetching");
    return;
  }

  if (!active_downloads_.insert(key).second)
    return;
  if (w_->isActiveWindow() && !w_->isMinimized())
    w_->right_panel_->show_downloads_tab();

  // Keep the URL so a paused download can be resumed later.
  w_->url_downloads_[key] = url;
  // Persist it on the row too: the in-memory map does not survive a restart,
  // and this is what makes the row resumable after one.
  if (dt)
    dt->note_direct_url(key, url);

  if (dt)
    dt->mark_downloading(key);
  auto reservation = dt ? dt->download_reservation(key) : nullptr;

  // Build paths for the pipeline context
  auto mods_dir = w_->mods_dir_path();

  QMetaObject::invokeMethod(
      worker,
      [worker, key, url, mods_dir, downloads_dir, reservation]() {
        worker->download_mod_url_to(key, url, mods_dir.string(), downloads_dir, reservation);
      },
      Qt::QueuedConnection);

  engine::Logger::instance().debug("LoversLab download queued: " + key);
}

// MO2 asks the mod update database about the mod that was just installed when
// InterfaceSettings::checkUpdateAfterInstallation is on
// (references/modorganizer/src/mainwindow.cpp:2461-2476 ->
// checkModsForUpdates). The setting that gates it is the mod-update one, and
// nothing in this path touches the application updater. The fetch is a
// network call on the install-complete path, so it goes to its own thread
// rather than blocking the UI the install just unblocked.
void DownloadsController::check_mod_updates_after_install() {
  if (!Settings::instance().check_update_after_mod_install())
    return;
  const std::string game = w_ ? w_->current_game_id() : std::string();
  auto *app = QCoreApplication::instance();
  if (game.empty() || !app || QCoreApplication::closingDown())
    return;
  static QPointer<PostInstallChecks> checks;
  if (!checks)
    checks = new PostInstallChecks(app);
  checks->start(game);
}

// Make the update-available symbol agree with the version that was just
// recorded for this mod.
//
// The sweeps write [General] nexus_update (Nexus) or [General]
// update_available (the page-scrape sources) together with [General]
// newestversion, and nothing that ran afterwards re-read them. Installing the
// newest file made [General] version equal the newestversion the sweep had
// recorded, and the row kept wearing the orange symbol for a mod that is now
// up to date - the user saw version 1.0.2 next to "an update is available".
// The verdict is the engine's to make, but it was made against the version
// the source last stated, and that is exactly what the install replaced: so
// when the two now match, the verdict is recomputed here rather than waiting
// for the next sweep, which can be a month away.
//
// Both paths that can record a version call this - the archive's own manifest
// (record_installed_version, before its source lookup) and the source answer
// itself (apply_installed_version) - because either one can be the version
// that makes the badge stale, and neither one knew about the other's.
//
// Only a row that IS flagged is touched. Writing "false" into every freshly
// installed mod would put a verdict nobody asked the source for into
// meta.ini - the exact lie the sweeps refuse to state for an unknown mod.
void DownloadsController::reconcile_update_symbol(ui::MainWindow *w,
                                                  const std::filesystem::path &mods_dir,
                                                  const std::string &folder_name,
                                                  engine::ModMeta &meta) {
  reconcile_update_symbol_impl(w, mods_dir, folder_name, meta, true);
}

void DownloadsController::reconcile_update_symbol_impl(ui::MainWindow *w,
                                                  const std::filesystem::path &mods_dir,
                                                  const std::string &folder_name,
                                                  engine::ModMeta &meta,
                                                  bool refresh_model) {
  if (!w || folder_name.empty())
    return;
  const std::string installed_version = meta.get("General", "version");
  // Both spellings: the sweeps write newestversion (kKeyNewest) and the
  // install stage writes newestVersion. The load path reads the same pair in
  // the same order (mod_list_controller.cpp), and a badge that disagreed with
  // the row's own version column would be worse than no badge.
  std::string newest = meta.get("General", "newestversion");
  if (newest.empty())
    newest = meta.get("General", "newestVersion");
  // Nexus writes nexus_update; the page-scrape sources write
  // update_available. Same meaning, same reconciliation.
  const std::string verdict_key =
      meta.source_type() == "nexus" ? "nexus_update" : "update_available";
  if (meta.get("General", verdict_key) != "true" || installed_version.empty() ||
      newest.empty() || installed_version != newest)
    return;

  meta.set("General", verdict_key, "false");
  if (!meta.save(mods_dir, folder_name))
    return;
  engine::Logger::instance().debug(
      "[Flow] update check: cleared the update symbol for '" + folder_name +
      "' - installed version '" + installed_version +
      "' is the newest known, so the sweep's verdict no longer holds");
  if (!refresh_model)
    return;
  w->mod_model_->set_update_state(
      QString::fromStdString(folder_name), false, QString::fromStdString(newest),
      QString::fromStdString(
          engine::Source::Nexus::UpdateCheck::read_ignored_version(meta)));
}

void DownloadsController::record_installed_version(const std::string &folder_name) {
  if (folder_name.empty())
    return;
  const std::string game = w_ ? w_->current_game_id() : std::string();
  if (game.empty())
    return;

  const auto generation = w_->instance_generation_;
  const std::filesystem::path mods_dir = w_->mods_dir_path();
  auto meta                            = engine::ModMeta::load(mods_dir, folder_name);
  // Before EVERY gate below, including the API key one. The reconcile compares
  // two strings that are already in meta.ini - it spends no request and asks
  // nobody - so gating it behind "we hold a Nexus key" made the one step that
  // can take a stale badge off a mod a step that stops working the moment the
  // user removes their key: the verdict the sweep had already written sits in
  // the meta, the install supersedes it, and the row keeps the symbol forever.
  // It also runs when the lookup below is skipped because the archive already
  // supplied a version, which is the common case - the archive's own version is
  // exactly what can make the badge stale.
  reconcile_update_symbol(w_, mods_dir, folder_name, meta);

  if (stopping_ || restart_pending())
    return;
  const auto settings_generation = w_->settings_->instance_generation();
  QPointer<DownloadsController> self(this);
  const std::string api_key = engine::Source::Nexus::Auth::instance().get_api_key();
  if (!self || !metadata_jobs_ || stopping_ || restart_pending() ||
      generation != w_->instance_generation_ ||
      settings_generation != w_->settings_->instance_generation())
    return;
  if (api_key.empty()) {
    engine::Logger::instance().debug("[Flow] installed version: folder='" +
                                     folder_name +
                                     "' skipped, no Nexus API key is configured");
    return;
  }

  // Every gate below spends nothing and says nothing, so each one names
  // itself. "The version never arrived" and "we never asked" are the same
  // blank cell in the row, and only this line tells them apart.
  const std::string version_on_file = meta.get("General", "version");
  const std::string mod_id          = meta.get("Nexusmods", "modid");
  const std::string file_id_text    = meta.get("Nexusmods", "fileid");
  const long long file_id = file_id_text.empty() ? 0 : std::stoll(file_id_text);
  if (!version_on_file.empty()) {
    engine::Logger::instance().debug("[Flow] installed version: folder='" +
                                     folder_name + "' skipped, version already " +
                                     "recorded as '" + version_on_file + "'");
    return;
  }
  if (mod_id.empty() || file_id <= 0) {
    engine::Logger::instance().debug("[Flow] installed version: folder='" +
                                     folder_name +
                                     "' skipped, not a Nexus download (modid='" +
                                     mod_id + "' fileid='" + file_id_text + "')");
    return;
  }
  engine::Logger::instance().debug("[Flow] installed version: folder='" + folder_name +
                                   "' game='" + game + "' mod_id=" + mod_id +
                                   " file_id=" + std::to_string(file_id) +
                                   " -> asking Nexus");

  // The request is a blocking network call, so it never runs on the GUI thread
  // the install just unblocked; the write and the row refresh hop back onto it.
  start_lookup([this, generation, origin = w_->current_instance_root_, game, api_key,
                mod_id, file_id, folder_name, mods_dir, file_id_text]() -> ApplyLookup {
    const std::string version =
        engine::Source::Nexus::UpdateCheck::lookup_installed_version(game, mod_id,
                                                                     api_key, file_id);
    if (version.empty())
      return {};
    return [this, generation, origin, version, folder_name, mods_dir, mod_id,
            file_id_text] {
      if (origin != w_->current_instance_root_)
        return;
      // A reinstall or manual edit can supersede the lookup even in
      // the original instance. Never recreate or overwrite that metadata.
      const auto current = engine::ModMeta::load(mods_dir, folder_name);
      if (current.get("Nexusmods", "modid") != mod_id ||
          current.get("Nexusmods", "fileid") != file_id_text ||
          !current.get("General", "version").empty())
        return;
      apply_installed_version_impl(w_, mods_dir, folder_name, version,
                                   generation == w_->instance_generation_ &&
                                       mods_dir == w_->mods_dir_path());
    };
  });
}

void DownloadsController::apply_installed_version(ui::MainWindow *w,
                                                  const std::filesystem::path &mods_dir,
                                                  const std::string &folder_name,
                                                  const std::string &version) {
  apply_installed_version_impl(w, mods_dir, folder_name, version, true);
}

void DownloadsController::apply_installed_version_impl(ui::MainWindow *w,
                                                  const std::filesystem::path &mods_dir,
                                                  const std::string &folder_name,
                                                  const std::string &version,
                                                  bool refresh_model) {
  if (!w || folder_name.empty() || version.empty())
    return;
  auto meta = engine::ModMeta::load(mods_dir, folder_name);
  meta.set("General", "version", version);
  if (!meta.save(mods_dir, folder_name)) {
    engine::Logger::instance().warn("Could not record version " + version + " for " +
                                    folder_name + "; the Version column stays blank");
    return;
  }
  engine::Logger::instance().debug("Install recorded version " + version + " for " +
                                   folder_name);
  if (refresh_model)
    w->mod_list_->set_mod_version(QString::fromStdString(folder_name),
                                  QString::fromStdString(version));
  // The version Nexus just answered with can be the newest one - which is
  // exactly when the badge the last sweep left has to go with it. This is the
  // user's own log line: "Install recorded version 1.0.2", with the row still
  // wearing the orange symbol for 1.0.2. `meta` already carries the version
  // just written, so the reconcile sees the post-install state.
  reconcile_update_symbol_impl(w, mods_dir, folder_name, meta, refresh_model);
}

}  // namespace ui
