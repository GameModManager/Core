#include "ui/workers/pipeline_worker.h"
#include "engine/pipeline/pipeline.h"
#include "engine/pipeline/fetch_stage.h"
#include "engine/pipeline/stage.h"
#include "engine/source/update_policy.h"
#include "engine/mod/model/mod.h"
#include "engine/source/download/manager.h"
#include "engine/source/modpub/provider.h"
#include "engine/uri/router.h"
#include "engine/log/logger.h"
#include "ui/settings/settings.h"

#include <QEventLoop>
#include <QRunnable>
#include <QScopeGuard>
#include <QThreadPool>
#include <chrono>
#include <filesystem>
#include <future>
#include <functional>

namespace ui {

namespace {
  class QueuedNameProbe : public QRunnable {
  public:
    explicit QueuedNameProbe(std::function<void()> fn) : fn_(std::move(fn)) {}
    void run() override { fn_(); }

  private:
    std::function<void()> fn_;
  };
}  // namespace

// --- FetchRunner ---

void FetchRunner::run(const std::string &id, engine::Mod mod,
                      const std::string &mods_dir) {
  run_in_directory(id, std::move(mod), mods_dir, {});
}

void FetchRunner::run_in_directory(const std::string &id, engine::Mod mod,
                                    const std::string &mods_dir,
                                    const std::filesystem::path &downloads_dir,
                                    std::shared_ptr<engine::DownloadReservation> reservation) try {
  engine::Logger::instance().debug("[Fetch] run started: id=" + id +
                                   " source=" + mod.download_source_type +
                                   " source_id=" + mod.download_source_id);
  // Keep the reservation with this request, including while it waits for
  // a slot. No path, callback or cancellation state carries to the next job.
  engine::Pipeline pipeline;
  pipeline.set_flow_id("download");
  if (!reservation)
    reservation = std::make_shared<engine::DownloadReservation>();
  pipeline.add_stage(std::make_unique<engine::FetchStage>(std::move(reservation)));
  auto &ctx = pipeline.ctx();

  ctx.should_abort = [this]() {
    return cancel_flag_.load();
  };
  ctx.downloads_dir_override = downloads_dir;
  if (!mods_dir.empty())
    ctx.mods_dir = std::filesystem::path(mods_dir);

  ctx.on_progress = [this, id](int64_t dl, int64_t total, double speed) {
    emit download_progress(id, dl, total, speed);
  };

  // Fire the resolved name as soon as FetchStage knows it (before the bytes
  // flow) so the UI can drop its placeholder immediately.
  ctx.on_download_meta = [this, id](const std::string &archive_name,
                                    const std::string &display_name) {
    emit download_meta(id, archive_name, display_name);
  };

  engine::Logger::instance().debug("[Fetch] Starting pipeline run for id=" + id);
  const bool success = pipeline.run(mod) == engine::PipelineResult::Success;
  engine::Logger::instance().debug("[Fetch] Pipeline run completed for id=" + id +
                                   " success=" + (success ? "true" : "false"));

  if (ctx.download_paused) {
    // Cancel and Pause abort the same transfer, so which one the user asked
    // for is only knowable here, after the abort has come back.
    if (discard_partial_.load()) {
      engine::Logger::instance().debug("[Fetch] Download cancelled: " + id);
      emit cancelled(id);
    } else {
      engine::Logger::instance().debug("[Fetch] Download paused: " + id);
      emit paused(id);
    }
    emit fetch_finished(id);
    return;
  }

  // FetchStage records the downloaded archive in mod.files[0].
  std::string archive_path;
  if (!mod.files.empty())
    archive_path = mod.files[0].relative_path;

  // Real display name only when the provider resolved one (FetchStage
  // overwrote the "Mod file <id>" placeholder); empty otherwise so the UI
  // keeps its own placeholder.
  std::string display_name = (mod.name == "Mod file " + id) ? std::string{} : mod.name;

  if (success) {
    engine::Logger::instance().debug("[Fetch] Download complete: " + id +
                                     " path=" + archive_path);
    emit download_complete(id, true, archive_path, display_name);
  } else {
    engine::Logger::instance().error("[Fetch] Download failed: " + id);
    emit download_complete(id, false, archive_path, display_name);
    if (ctx.download_auth_rejected)
      emit download_auth_rejected(id, ctx.error_message);
  }
  emit fetch_finished(id);
} catch (...) {
  emit download_complete(id, false, {}, {});
  emit fetch_finished(id);
}

// --- PipelineWorker ---

PipelineWorker::PipelineWorker(QObject *parent) : QObject(parent) {
  // Build the download pool. Downloads are background work with no UI lock,
  // so a pool of transfer threads is safe; installs still serialize on this
  // worker (the UI locks for the duration of an install).
  for (int i = 0; i < kMaxConcurrentDownloads; ++i) {
    auto *thread = new QThread(this);
    thread->setObjectName(QStringLiteral("gmm-download"));
    auto *runner = new FetchRunner();
    runner->moveToThread(thread);
    connect(thread, &QThread::finished, runner, &QObject::deleteLater);
    // Relay the pool slots' signals through this object so all existing
    // UI wiring keeps listening to a single, stable emitter.
    connect(runner, &FetchRunner::download_progress, this,
            &PipelineWorker::download_progress);
    connect(runner, &FetchRunner::download_meta, this,
            &PipelineWorker::download_meta);
    connect(runner, &FetchRunner::download_auth_rejected, this,
            &PipelineWorker::download_auth_rejected);
    connect(runner, &FetchRunner::download_complete, this,
            &PipelineWorker::download_complete);
    connect(runner, &FetchRunner::paused, this, &PipelineWorker::paused);
    connect(runner, &FetchRunner::cancelled, this, &PipelineWorker::cancelled);
    connect(runner, &FetchRunner::fetch_finished, this,
            &PipelineWorker::on_fetch_finished);
    runners_.push_back(runner);
    thread->start();
  }
}

PipelineWorker::~PipelineWorker() {
  request_stop();
  drain_fetches();
}

void PipelineWorker::request_stop() {
  if (stopping_.exchange(true))
    return;
  for (auto &runner : runners_)
    runner->cancel_flag().store(true);
}

void PipelineWorker::drain_fetches() {
  pending_.clear();
  // finished deletes each runner. Drop every lookup before quitting any
  // thread, including those used by queued pause and completion callbacks.
  std::vector<QThread *> threads;
  for (auto *runner : runners_)
    threads.push_back(runner->thread());
  running_.clear();
  runners_.clear();
  nexus_in_flight_.clear();
  for (auto *thread : threads)
    thread->quit();
  for (auto *thread : threads)
    thread->wait();
}

void PipelineWorker::set_pipeline(std::unique_ptr<engine::Pipeline> pipeline) {
  pipeline_ = std::move(pipeline);
}

void PipelineWorker::set_context(engine::PipelineContext ctx) {
  ctx_ = std::move(ctx);
}

void PipelineWorker::install_mod(const std::string &id, const std::string &zip_path,
                                 const std::string &source_type,
                                 const std::string &source_id, int file_id,
                                 const std::string &name, const std::string &page_url) try {
  if (stopping_.load()) {
    emit install_canceled(id);
    return;
  }
  engine::Logger::instance().debug("Installing mod: " + id);

  // One line naming every object the install will act on. "Which archive did
  // this install actually run from" is the question the whole Downloads tab
  // hangs on - the row it came from, the file the user downloaded and the file
  // meta.ini will record are three separate names, and only this line states
  // all three together.
  engine::Logger::instance().debug(
      "[Flow] install begin: id=" + id + " archive='" +
      std::filesystem::path(zip_path).filename().string() + "' path=" + zip_path +
      " source=" + source_type + " source_id=" + source_id +
      " file_id=" + std::to_string(file_id) + " name='" + name + "'");

  if (!pipeline_) {
    emit install_complete(id, false, "the install pipeline is not configured");
    return;
  }

  engine::Mod mod;
  mod.id                   = id;
  mod.name                 = name.empty() ? id : name;
  mod.state                = engine::ModState::Downloaded;
  mod.download_source_type = source_type;
  mod.download_source_id   = source_id;
  mod.download_nxm.file_id = file_id;
  mod.download_page_url    = page_url;

  // Add the zip file to mod files
  engine::ModFile file;
  file.relative_path = zip_path;
  mod.files.push_back(file);

  // Record the archive name (FetchStage used to set this; InstallStage's
  // meta.ini record reads it).
  mod.archive_filename = std::filesystem::path(zip_path).filename().string();

  engine::PipelineResult result;
  {
    auto &ctx = pipeline_->ctx();
    auto previous_abort = std::move(ctx.should_abort);
    // Release per-install callbacks before any terminal signal, even on failure.
    const auto cleanup = qScopeGuard([&] {
      ctx.should_abort = std::move(previous_abort);
      install_cancel_.store(CancelState::Closed);
      ctx.on_stage_progress = nullptr;
      ctx.archive_digest = {};
    });

    // Route engine install-stage progress (extract/copy) to the UI. The
    // callback runs on this worker thread; the signal is auto-queued to the
    // main thread's progress dialog.
    ctx.on_stage_progress = [this, id](int percent, const std::string &status) {
      emit install_progress(id, percent, status);
    };

    // Read the extraction-priority toggle on every install (not cached at
    // startup) and forward it to the engine via PipelineContext. The engine is
    // Qt-free and never touches QSettings directly.
    ctx.low_priority_extraction =
        Settings::instance().extraction_low_priority();

    // Extraction and interactive staging can finish safely. The install stage
    // atomically closes cancellation before it starts changing live files.
    install_cancel_.store(CancelState::Open);
    ctx.replaced_archive.clear();
    ctx.should_abort = [this]() {
      const auto state = install_cancel_.exchange(CancelState::Closed);
      emit install_cancel_closed();
      return stopping_.load() || state == CancelState::Requested;
    };

    // Overlap the archive read with extraction. Never reuse a result across
    // runs, even if a later download has the same name.
    namespace fs = std::filesystem;
    std::error_code ec;
    const auto size = fs::file_size(zip_path, ec);
    if (!ec && size > 0) {
      const auto time = fs::last_write_time(zip_path, ec);
      if (!ec) {
        auto digest = std::async(std::launch::async | std::launch::deferred,
                                 [path = std::string(zip_path)] {
                                   return engine::Source::compute_file_sha256(path);
                                 }).share();
        ctx.archive_digest =
            [path = std::string(zip_path), size, time, digest](
                const std::string &archive, std::uintmax_t bytes) -> std::string {
          if (path != archive || size != bytes)
            return {};
          const auto &hash = digest.get();
          std::error_code error;
          if (fs::last_write_time(path, error) != time || error ||
              fs::file_size(path, error) != size || error)
            return {};
          return hash;
        };
      }
    }
    result = pipeline_->run(mod);
  }

  if (result == engine::PipelineResult::Success) {
    engine::Logger::instance().debug(
        "[Flow] install finished: id=" + id + " archive='" + mod.archive_filename +
        "' folder='" + pipeline_->ctx().installed_mod_folder + "'" +
        (pipeline_->ctx().replaced_archive.empty()
             ? std::string()
             : " replaced_archive='" + pipeline_->ctx().replaced_archive + "'"));
    engine::Logger::instance().debug("Mod installed: " + id);
    if (!pipeline_->ctx().replaced_archive.empty()) {
      engine::Logger::instance().debug("InstallStage: replacing " +
                                       pipeline_->ctx().replaced_archive +
                                       " left no mod");
      emit mod_replaced(pipeline_->ctx().replaced_archive);
    }
    emit install_complete(id, true, "Success", pipeline_->ctx().installed_mod_folder,
                          mod.archive_filename);
  } else if (result == engine::PipelineResult::Canceled) {
    // User canceled an interactive stage (FOMOD wizard, overwrite dialog).
    // Not a failure: the download keeps whatever state it had.
    engine::Logger::instance().debug("Mod install canceled: " + id);
    emit install_canceled(id);
  } else {
    // The reason the failing stage recorded, so the UI can tell the user what
    // went wrong instead of a generic failure. The stage already logged it, so
    // this line stays a breadcrumb naming the mod, not a second copy of the
    // reason.
    const std::string &reason = pipeline_->ctx().error_message;
    engine::Logger::instance().error("Failed to install mod: " + id);
    emit install_complete(id, false, reason);
  }
} catch (...) {
  emit install_complete(id, false, "Unexpected error while installing the mod");
}

void PipelineWorker::download_mod(const std::string &id,
                                  const engine::Uri::NxmLink &link,
                                  const std::string &mods_dir) {
  download_mod_to(id, link, mods_dir, {});
}

void PipelineWorker::download_mod_to(const std::string &id,
                                     const engine::Uri::NxmLink &link,
                                     const std::string &mods_dir,
                                     const std::filesystem::path &downloads_dir,
                                     std::shared_ptr<engine::DownloadReservation> reservation) {
  engine::Logger::instance().debug("[Pipeline] download_mod called: id=" + id +
                                   " mod_id=" + std::to_string(link.mod_id) +
                                   " file_id=" + std::to_string(link.file_id) +
                                   " domain=" + link.nexus_domain);

  engine::Mod mod;
  mod.id                        = id;
  mod.name                      = "Mod file " + id;
  mod.state                     = engine::ModState::Downloaded;
  mod.download_source_type      = "nexus";
  mod.download_source_id        = std::to_string(link.mod_id);
  mod.download_nxm.file_id      = link.file_id;
  mod.download_nxm.key          = link.key;
  mod.download_nxm.expire       = link.expire;
  mod.download_nxm.user_id      = link.user_id;
  mod.download_nxm.nexus_domain = link.nexus_domain;

  dispatch_fetch({id, std::move(mod), mods_dir, downloads_dir, std::move(reservation)});
}

void PipelineWorker::download_mod_url(const std::string &id, const std::string &url,
                                      const std::string &mods_dir) {
  download_mod_url_to(id, url, mods_dir, {});
}

void PipelineWorker::download_mod_url_to(const std::string &id, const std::string &url,
                                         const std::string &mods_dir,
                                         const std::filesystem::path &downloads_dir,
                                         std::shared_ptr<engine::DownloadReservation> reservation) {
  engine::Logger::instance().debug("Downloading URL: " + id);

  engine::Mod mod;
  mod.id                   = id;
  mod.name                 = "Mod file " + id;
  mod.state                = engine::ModState::Downloaded;
  mod.download_source_type = "loverslab";
  mod.download_source_id   = id;
  mod.download_url         = url;

  dispatch_fetch({id, std::move(mod), mods_dir, downloads_dir, std::move(reservation)});
}

void PipelineWorker::download_modl(const std::string &id,
                                   const engine::Uri::ModlLink &link,
                                   const std::string &mods_dir) {
  download_modl_to(id, link, mods_dir, {});
}

void PipelineWorker::download_modl_to(const std::string &id,
                                      const engine::Uri::ModlLink &link,
                                      const std::string &mods_dir,
                                      const std::filesystem::path &downloads_dir,
                                      std::shared_ptr<engine::DownloadReservation> reservation) {
  if (!link.valid()) {
    engine::Logger::instance().warn("download_modl: invalid modl link for " + id);
    emit download_complete(id, false, {}, {});
    return;
  }
  engine::Logger::instance().debug("Downloading modl: " + id + " game=" + link.game_id);

  engine::Mod mod;
  mod.id    = id;
  mod.name  = "Mod file " + id;
  mod.state = engine::ModState::Downloaded;
  // Source attribution comes from the direct URL's host. modl:// is a URI
  // handler, not a source: mod.pub -> "modpub" (fetched by the ModPub
  // provider using the direct URL it has pre-resolved); any other host names
  // no source, so the mod is "manual" - FetchStage hands the already-resolved
  // URL to the direct-URL transport.
  const auto derived =
      engine::Uri::Router::derive_source_from_direct_url(link.direct_url);
  mod.download_source_type =
      derived.source_type.empty() ? std::string("manual") : derived.source_type;
  // source_id:
  //   * modpub -> the numeric mod id extracted from the canonical page URL
  //     (install_stage writes it to [ModPub]mod_id and the panel uses it
  //     for Visit/Refresh).
  //   * manual (generic modl) -> the URL basename, ?query/#fragment
  //     stripped and percent-decoded via the existing helper, so a
  //     download_url like ".../file.zip?token=abc" yields "file.zip" and
  //     the on-disk archive has a meaningful default name.
  if (derived.source_type == "modpub") {
    mod.download_source_id =
        engine::Source::ModPub::Provider::extract_mod_id(derived.page_url);
    mod.download_page_url = derived.page_url;  // canonical https page
  } else {
    mod.download_source_id = engine::download::url_path_basename(link.direct_url);
    mod.download_page_url  = link.full_url;  // modl:// audit trail
  }
  mod.download_url = link.direct_url;

  dispatch_fetch({id, std::move(mod), mods_dir, downloads_dir, std::move(reservation)});
}

void PipelineWorker::dispatch_fetch(PendingDownload &&pd) {
  if (stopping_.load())
    return;
  engine::Logger::instance().debug(
      "[Pipeline] dispatch_fetch: id=" + pd.id + " source=" +
      pd.mod.download_source_type + " source_id=" + pd.mod.download_source_id +
      " nexus_queue=" + (nexus_queue_downloads_.load() ? "on" : "off") +
      " nexus_in_flight=" + std::to_string(nexus_in_flight_.size()) + " free_slots=" +
      std::to_string(std::count_if(runners_.begin(), runners_.end(), [](const auto &r) {
        return !r->busy().load();
      })));
  // Per-source queueing: when enabled, a Nexus download waits while any
  // other Nexus download is still in flight, even if a pool slot is free.
  // Other sources ignore the rule (a LoversLab download may run alongside).
  if (pd.mod.download_source_type == "nexus" && nexus_queue_downloads_.load() &&
      !nexus_in_flight_.empty()) {
    engine::Logger::instance().debug(
        "[Pipeline] dispatch_fetch: QUEUED (nexus one-at-a-time) id=" + pd.id);
    probe_queued_name(pd);
    pending_.push_back(std::move(pd));
    return;
  }
  // Round-robin scan for a free slot (THREADING §5: transfers live on their
  // own threads, the UI is never blocked on network).
  for (std::size_t i = 0; i < runners_.size(); ++i) {
    const auto slot = (next_runner_ + i) % runners_.size();
    auto *runner = runners_[slot];
    if (runner->busy().load())
      continue;
    engine::Logger::instance().debug(
        "[Pipeline] dispatch_fetch: DISPATCHED to runner slot " +
        std::to_string(slot) + " id=" + pd.id);
    next_runner_ = (slot + 1) % runners_.size();
    start_fetch_on(runner, std::move(pd));
    return;
  }
  // Every slot is busy: park it. on_fetch_finished drains the queue in order
  // (FIFO - earlier downloads keep their place over later ones).
  engine::Logger::instance().debug(
      "[Pipeline] dispatch_fetch: QUEUED (all slots busy) id=" + pd.id);
  probe_queued_name(pd);
  pending_.push_back(std::move(pd));
}

void PipelineWorker::probe_queued_name(const PendingDownload &pd) {
  // MO2 resolves download metadata on enqueue, so a queued row already shows
  // its real name before any bytes flow. Run on the shared pool so a slow
  // metadata request never blocks dispatch of other downloads.
  if (pd.id.empty() || pd.mod.download_source_type.empty())
    return;
  const std::string id = pd.id;
  engine::Mod mod      = pd.mod;
  QThreadPool::globalInstance()->start(new QueuedNameProbe(
      [this, id, mod = std::move(mod)]() mutable {
        auto *provider = engine::fetch_provider_for(mod);
        if (!provider)
          return;
        const auto info = provider->resolve_download_info(mod);
        if (info.display_name.empty() && info.archive_name.empty())
          return;
        QMetaObject::invokeMethod(
            this,
            [this, id, archive = info.archive_name, display = info.display_name]() {
              if (!stopping_.load())
                emit download_meta(id, archive, display);
            },
            Qt::QueuedConnection);
      }));
}

void PipelineWorker::start_fetch_on(FetchRunner *runner, PendingDownload &&pd) {
  engine::Logger::instance().debug("[Pipeline] start_fetch_on: id=" + pd.id +
                                   " source=" + pd.mod.download_source_type);
  // Reset the cooperative-pause flag BEFORE dispatch so a stale flag from a
  // previous run on this slot can't abort the new download. A pause arriving
  // after this point still wins: it finds the id in running_ and the flag is
  // polled by the transfer before/while it starts.
  runner->cancel_flag().store(false);
  // Shutdown can race the reset above. Check after it so an abort cannot be lost.
  if (stopping_.load())
    return;
  runner->busy().store(true);
  // Same reasoning for the cancel-vs-pause marker: it must not survive from
  // the previous run on this slot, or a plain pause would be reported as a
  // cancel and the row would lose its resumable partial.
  runner->discard_partial().store(false);
  if (pd.mod.download_source_type == "nexus")
    nexus_in_flight_.insert(pd.id);
  running_[pd.id] = runner;

  const std::string id = pd.id;
  QMetaObject::invokeMethod(
      runner,
      [runner, id, mod = std::move(pd.mod),
       mods_dir = std::move(pd.mods_dir),
       downloads_dir = std::move(pd.downloads_dir),
       reservation = std::move(pd.reservation)]() mutable {
        engine::Logger::instance().debug(
            "[Pipeline] FetchRunner lambda executing, calling run() for id=" + id);
        runner->run_in_directory(id, std::move(mod), mods_dir, downloads_dir,
                                 std::move(reservation));
      },
      Qt::QueuedConnection);
}

void PipelineWorker::on_fetch_finished(const std::string &id) {
  if (stopping_.load())
    return;
  engine::Logger::instance().debug("[Pipeline] on_fetch_finished: id=" + id);
  auto it = running_.find(id);
  if (it == running_.end()) {
    engine::Logger::instance().warn(
        "[Pipeline] on_fetch_finished: id not found in running_: " + id);
    return;
  }
  FetchRunner *runner = it->second;
  running_.erase(it);
  runner->busy().store(false);
  nexus_in_flight_.erase(id);

  // A slot freed up: hand it the next queued download, if any. Nexus
  // downloads respect the one-at-a-time rule - a queued Nexus download takes
  // the slot only when no other Nexus transfer is in flight. A non-Nexus
  // download may always take it (so the second pool slot never idles behind
  // a blocked Nexus front-runner).
  if (!stopping_.load() && !pending_.empty()) {
    for (auto pit = pending_.begin(); pit != pending_.end(); ++pit) {
      if (pit->mod.download_source_type == "nexus" && nexus_queue_downloads_.load() &&
          !nexus_in_flight_.empty())
        continue;
      auto pd = std::move(*pit);
      pending_.erase(pit);
      engine::Logger::instance().debug(
          "[Pipeline] on_fetch_finished: dequeuing next id=" + pd.id);
      start_fetch_on(runner, std::move(pd));
      return;
    }
  }
  engine::Logger::instance().debug(
      "[Pipeline] on_fetch_finished: no pending downloads to dequeue");
}

void PipelineWorker::pause_download(const std::string &id) {
  // In-flight: set the slot's cooperative cancel flag; the transfer's poll
  // loop aborts and keeps the partial file for a later resume.
  auto it = running_.find(id);
  if (it != running_.end()) {
    it->second->cancel_flag().store(true);
    return;
  }
  // Queued behind a busy pool but not started yet: drop it from the queue
  // and report the same terminal state. Nothing was fetched, so there is no
  // partial file to keep - the UI just shows Paused.
  for (auto pit = pending_.begin(); pit != pending_.end(); ++pit) {
    if (pit->id == id) {
      pending_.erase(pit);
      emit paused(id);
      return;
    }
  }
}

void PipelineWorker::cancel_download(const std::string &id) {
  // Same lookup shape as pause_download: the abort is identical, only the
  // report differs.
  auto it = running_.find(id);
  if (it != running_.end()) {
    it->second->discard_partial().store(true);
    it->second->cancel_flag().store(true);
    return;
  }
  for (auto pit = pending_.begin(); pit != pending_.end(); ++pit) {
    if (pit->id == id) {
      pending_.erase(pit);
      emit cancelled(id);
      return;
    }
  }
}

// --- PipelineThread ---

PipelineThread::PipelineThread(QObject *parent) : QObject(parent) {
  thread_ = new QThread(this);
  worker_ = new PipelineWorker();

  connect(thread_, &QThread::finished, worker_, &QObject::deleteLater);
}

PipelineThread::~PipelineThread() {
  stop();
}

void PipelineThread::start() {
  if (worker_ && !thread_->isRunning()) {
    worker_->moveToThread(thread_);
    thread_->start();
  }
}

void PipelineThread::stop() {
  if (!thread_->isRunning()) {
    // Before start(), the worker and its pool controllers still live here.
    delete worker_;
    worker_ = nullptr;
    return;
  }

  worker_->request_stop();
  // Queue behind the active install. Join fetches on the worker while the
  // GUI services blocking prompt and keyring calls, even after app.exec(). Keep
  // the worker alive until the GUI has received the drain acknowledgement.
  bool drained = false;
  QMetaObject::invokeMethod(
      worker_,
      [this, &drained] {
        worker_->drain_fetches();
        // Relay terminal fetch signals queued during the joins before the
        // window saves the manifest.
        QMetaObject::invokeMethod(
            worker_,
            [this, &drained] {
              QMetaObject::invokeMethod(this, [&drained] { drained = true; },
                                        Qt::QueuedConnection);
            },
            Qt::QueuedConnection);
      },
      Qt::QueuedConnection);
  QEventLoop loop;
  while (!drained)
    loop.processEvents(QEventLoop::ExcludeUserInputEvents |
                       QEventLoop::WaitForMoreEvents);

  thread_->quit();
  thread_->wait();
  worker_ = nullptr;
}

}  // namespace ui
