#include "ui/main_window/deploy_worker.h"

#include "engine/game/esp/plugin_database.h"
#include <QElapsedTimer>
#include <QMetaObject>
#include <QThread>

#include <exception>
#include <utility>

namespace ui {

DeployWorker::DeployWorker(QObject *parent) : QObject(parent) {}

void DeployWorker::run(engine::LaunchPrepRequest req) {
  run_with_plugins(std::move(req), {}, {});
}

void DeployWorker::run_with_plugins(engine::LaunchPrepRequest req,
                                    const std::string &profile,
                                    const PluginWriter &writer) {
  // Throttle progress to ~10 Hz; the final state (done == total) always
  // passes so the UI ends on the exact count. QElapsedTimer is reentrant and
  // elapsed() only reads its internal timestamp, so concurrent invocations
  // from the executor's worker threads are safe.
  QElapsedTimer throttle;
  throttle.start();
  engine::LaunchParams params;
  try {
    params = engine::prepare_launch_params(req, [this, &throttle](int done, int total) {
      if (throttle.elapsed() >= 100 || done >= total)
        emit progress(done, total);
    });
    if (!params.launch_blocked && writer) {
      *writer = engine::PluginDb::Database::prepare_plugin_writer(
          req.game_dir, req.instance_root, req.game_id, params.steam_appid,
          req.knowledge, req.platform, profile);
    }
  } catch (const std::exception &error) {
    params.game_dir = req.game_dir;
    params.launch_blocked = true;
    params.launch_block_reason = error.what();
  } catch (...) {
    params.game_dir = req.game_dir;
    params.launch_blocked = true;
    params.launch_block_reason = "Unexpected launch preparation error";
  }
  // Only after the deploy is fully finished.
  emit prepared(std::move(params));
}

DeployThread::DeployThread(QObject *parent) : QObject(parent) {
  qRegisterMetaType<engine::LaunchParams>();
  qRegisterMetaType<engine::LaunchPrepRequest>();
  thread_ = new QThread(this);
  thread_->setObjectName(QStringLiteral("gmm-deploy"));
  worker_ = new DeployWorker(nullptr);
  worker_->moveToThread(thread_);
  // Keep the receiver alive through a concurrent shutdown and queue attempt.
  // Return it to the owner thread before the worker event loop disappears.
  connect(thread_, &QThread::finished, worker_,
          [worker = worker_, owner = thread()] { worker->moveToThread(owner); },
          Qt::DirectConnection);
  connect(thread_, &QThread::finished, this, &DeployThread::operation_finished);
  thread_->start();
}

DeployThread::~DeployThread() {
  thread_->quit();
  thread_->wait();
  delete worker_;
}

void DeployThread::start(engine::LaunchPrepRequest req) {
  (void)try_start(std::move(req), {}, {});
}

bool DeployThread::try_start(engine::LaunchPrepRequest req, std::string profile,
                             PluginWriter writer) {
  if (!thread_->isRunning())
    return false;
  return QMetaObject::invokeMethod(
      worker_,
      [worker = worker_, expected = thread_, req = std::move(req), profile = std::move(profile),
       writer = std::move(writer)]() mutable {
        if (QThread::currentThread() == expected)
          worker->run_with_plugins(std::move(req), profile, writer);
      },
      Qt::QueuedConnection);
}

}  // namespace ui
