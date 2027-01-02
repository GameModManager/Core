#include "ui/controllers/notifications_controller.h"

#include "engine/game/registry/game_knowledge.h"
#include "engine/plugin_host/plugin_loader.h"
#include "ui/controllers/overwrite_controller.h"
#include "ui/main_window/main_window.h"
#include "ui/panels/plugins_tab.h"
#include "ui/widgets/main_toolbar.h"
#include "ui/widgets/notifications_dialog.h"
#include "ui/widgets/right_panel.h"
#include "ui/widgets/status_bar.h"

#include <QCoreApplication>
#include <QMetaObject>
#include <QPointer>
#include <QThreadPool>

namespace ui {

namespace {

  constexpr int kDefaultDebounceMs = 500;

  bool is_failed_discovery(engine::DiscoveryResult::Kind kind) {
    using Kind = engine::DiscoveryResult::Kind;
    return kind == Kind::Failed || kind == Kind::AbiMismatch ||
           kind == Kind::Interrupted || kind == Kind::Unavailable ||
           kind == Kind::UnmetRequirement || kind == Kind::DuplicateGame;
  }

  std::vector<engine::DiagnoseRegistry::Problem>
  default_collect(const engine::DiagnosticSnapshot &snapshot,
                  const engine::DiagnosticActions &actions) {
    std::vector<engine::DiagnoseRegistry::Problem> out;
    if (!snapshot.game_id.empty()) {
      auto external =
          engine::DiagnoseRegistry::instance().collect_diagnostics(snapshot.game_id);
      out.insert(out.end(), std::make_move_iterator(external.begin()),
                 std::make_move_iterator(external.end()));
    }
    auto builtin = engine::collect_builtin_diagnostics(snapshot, actions);
    out.insert(out.end(), std::make_move_iterator(builtin.begin()),
               std::make_move_iterator(builtin.end()));
    return out;
  }

}  // namespace

NotificationsController::NotificationsController(MainWindow *w, QObject *parent)
    : QObject(parent), w_(w), collector_(default_collect),
      state_(std::make_shared<SharedState>()) {
  timer_.setSingleShot(true);
  timer_.setInterval(kDefaultDebounceMs);
  connect(&timer_, &QTimer::timeout, this,
          &NotificationsController::start_async_check);
}

NotificationsController::NotificationsController(CollectorFn collector, int debounce_ms,
                                                 QObject *parent)
    : QObject(parent), collector_(std::move(collector)),
      state_(std::make_shared<SharedState>()) {
  timer_.setSingleShot(true);
  timer_.setInterval(debounce_ms);
  connect(&timer_, &QTimer::timeout, this,
          &NotificationsController::start_async_check);
}

NotificationsController::~NotificationsController() {
  timer_.stop();
  state_->alive.store(false, std::memory_order_relaxed);
}

void NotificationsController::set_snapshot_provider(
    std::function<engine::DiagnosticSnapshot()> snapshot_provider) {
  snapshot_provider_ = std::move(snapshot_provider);
}

engine::DiagnosticSnapshot NotificationsController::build_snapshot() const {
  if (snapshot_provider_)
    return snapshot_provider_();
  engine::DiagnosticSnapshot snap;
  if (!w_)
    return snap;

  snap.game_id       = w_->current_game_id_;
  snap.check_form_43 = engine::game_checks_form_43(snap.game_id);
  if (!w_->current_instance_root_.empty()) {
    snap.overwrite_dir = w_->overwrite_dir_path();
    if (w_->knowledge_ && !w_->current_game_id_.empty()) {
      snap.mods_subpath =
          w_->knowledge_->get(w_->current_game_id_, "mods_subpath", "");
    }
  }

  if (w_->right_panel_) {
    if (auto *pt = w_->right_panel_->plugins_tab()) {
      for (const auto &p : pt->plugins()) {
        engine::DiagnosticPluginEntry entry;
        entry.name              = p.name;
        entry.enabled           = p.enabled;
        entry.is_light_flagged  = p.is_light_flagged;
        entry.is_medium_flagged = p.is_medium_flagged;
        entry.form_version      = p.form_version;
        entry.missing_masters   = p.missing_masters;
        snap.plugins.push_back(std::move(entry));
      }
    }
  }

  if (w_->plugin_loader_) {
    for (const auto &res : w_->plugin_loader_->discovery()) {
      if (!is_failed_discovery(res.kind))
        continue;
      snap.failed_plugins.push_back({res.path, res.detail});
    }
  }
  return snap;
}

engine::DiagnosticActions NotificationsController::build_actions() const {
  engine::DiagnosticActions actions;
  if (!w_)
    return actions;
  QPointer<MainWindow> win(w_);
  actions.open_overwrite = [win] {
    if (win && win->overwrite_)
      win->overwrite_->show_overwrite_info_dialog();
  };
  return actions;
}

void NotificationsController::schedule_check() {
  if (!timer_.isActive())
    timer_.start();
}

void NotificationsController::start_async_check() {
  auto snapshot  = build_snapshot();
  auto actions   = build_actions();
  auto state     = state_;
  auto collector = collector_;
  QPointer<NotificationsController> self(this);

  bool launch_worker = false;
  {
    std::lock_guard<std::mutex> lock(state->mutex);
    state->pending_snapshot = std::move(snapshot);
    state->pending_actions  = std::move(actions);
    state->check_required   = true;
    if (!state->running) {
      state->running = true;
      launch_worker  = true;
    }
  }
  if (!launch_worker)
    return;

  QThreadPool::globalInstance()->start([self, state, collector]() {
    std::vector<engine::DiagnoseRegistry::Problem> latest;
    for (;;) {
      engine::DiagnosticSnapshot snap;
      engine::DiagnosticActions acts;
      {
        std::lock_guard<std::mutex> lock(state->mutex);
        if (!state->alive.load(std::memory_order_relaxed) || !state->check_required) {
          state->running = false;
          break;
        }
        state->check_required = false;
        snap                  = std::move(state->pending_snapshot);
        acts                  = std::move(state->pending_actions);
      }
      latest = collector ? collector(snap, acts)
                         : std::vector<engine::DiagnoseRegistry::Problem>{};
    }

    if (!state->alive.load(std::memory_order_relaxed))
      return;
    if (auto *app = QCoreApplication::instance()) {
      QMetaObject::invokeMethod(
          app,
          [self, state, result = std::move(latest)]() mutable {
            if (!self || !state->alive.load(std::memory_order_relaxed))
              return;
            self->apply_problems(std::move(result));
          },
          Qt::QueuedConnection);
    }
  });
}

std::vector<engine::DiagnoseRegistry::Problem> NotificationsController::collect_now() {
  const auto snapshot = build_snapshot();
  const auto actions  = build_actions();
  auto result         = collector_ ? collector_(snapshot, actions)
                                   : std::vector<engine::DiagnoseRegistry::Problem>{};
  apply_problems(result);
  return result;
}

void NotificationsController::apply_problems(
    std::vector<engine::DiagnoseRegistry::Problem> problems) {
  problems_ = std::move(problems);
  const size_t count = problems_.size();
  if (w_) {
    if (w_->toolbar_)
      w_->toolbar_->set_notification_count(count);
    if (w_->status_bar_)
      w_->status_bar_->set_notifications(count > 0);
    if (auto *dlg = w_->findChild<NotificationsDialog *>(
            QStringLiteral("__notificationsDialog"))) {
      if (!dlg->property("gmm_refreshing").toBool())
        dlg->set_problems(problems_);
    }
  }
  emit problems_updated(count);
}

void NotificationsController::open_dialog() {
  auto latest = collect_now();
  QPointer<NotificationsController> self(this);
  QWidget *parent = w_;
  auto *dlg =
      parent ? parent->findChild<NotificationsDialog *>(
                   QStringLiteral("__notificationsDialog"))
             : nullptr;
  if (!dlg) {
    // Modeless singleton (matches OverwriteInfoDialog) so clicking "Fix" can
    // open Overwrite or other windows without Qt's ApplicationModal exec()
    // blocking input to them.
    dlg = new NotificationsDialog(
        std::move(latest),
        [self, parent] {
          if (!self)
            return std::vector<engine::DiagnoseRegistry::Problem>{};
          QPointer<NotificationsDialog> open_dlg =
              parent ? parent->findChild<NotificationsDialog *>(
                           QStringLiteral("__notificationsDialog"))
                     : nullptr;
          if (open_dlg)
            open_dlg->setProperty("gmm_refreshing", true);
          auto out = self->collect_now();
          if (open_dlg)
            open_dlg->setProperty("gmm_refreshing", false);
          return out;
        },
        parent);
    dlg->setObjectName(QStringLiteral("__notificationsDialog"));
    dlg->setAttribute(Qt::WA_DeleteOnClose);
    connect(dlg, &QDialog::finished, dlg, &QObject::deleteLater);
    connect(dlg, &QObject::destroyed, this, [self] {
      if (self)
        self->schedule_check();
    });
  } else {
    dlg->set_problems(std::move(latest));
  }
  dlg->show();
  dlg->raise();
  dlg->activateWindow();
}

}  // namespace ui
