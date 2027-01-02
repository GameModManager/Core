#pragma once

#include "engine/plugin_host/builtin_diagnostics.h"
#include "engine/plugin_host/diagnose_registry.h"

#include <QObject>
#include <QTimer>

#include <atomic>
#include <functional>
#include <memory>
#include <mutex>
#include <vector>

namespace ui {

class MainWindow;

// Debounced async Notifications / Problems checker (MO2 U056 parity).
// Runs DiagnoseRegistry providers + built-in checks off the UI thread with a
// 500ms debounce timer, mutex, and recheck flag so overlapping triggers
// coalesce into one extra pass instead of piling up or blocking the UI.
class NotificationsController : public QObject {
  Q_OBJECT
public:
  using CollectorFn = std::function<std::vector<engine::DiagnoseRegistry::Problem>(
      const engine::DiagnosticSnapshot &, const engine::DiagnosticActions &)>;

  explicit NotificationsController(MainWindow *w, QObject *parent = nullptr);
  // Standalone constructor for unit tests without a MainWindow.
  explicit NotificationsController(CollectorFn collector, int debounce_ms = 500,
                                   QObject *parent = nullptr);
  ~NotificationsController() override;

  // Schedules a debounced async check (500ms single-shot).
  void schedule_check();

  // Runs a fresh check synchronously on the calling thread, updates the UI
  // indicators, and returns the collected problems.
  std::vector<engine::DiagnoseRegistry::Problem> collect_now();

  // Refreshes notifications, opens NotificationsDialog, and schedules a
  // follow-up check when it closes.
  void open_dialog();

  // Set a custom snapshot provider (used in tests).
  void set_snapshot_provider(
      std::function<engine::DiagnosticSnapshot()> snapshot_provider);

  [[nodiscard]] const std::vector<engine::DiagnoseRegistry::Problem> &
  problems() const {
    return problems_;
  }
  [[nodiscard]] size_t problem_count() const { return problems_.size(); }

signals:
  void problems_updated(size_t count);

private:
  struct SharedState {
    std::mutex mutex;
    bool running        = false;
    bool check_required = false;
    engine::DiagnosticSnapshot pending_snapshot;
    engine::DiagnosticActions pending_actions;
    std::atomic<bool> alive{true};
  };

  engine::DiagnosticSnapshot build_snapshot() const;
  engine::DiagnosticActions build_actions() const;
  void start_async_check();
  void apply_problems(std::vector<engine::DiagnoseRegistry::Problem> problems);

  MainWindow *w_ = nullptr;
  CollectorFn collector_;
  std::function<engine::DiagnosticSnapshot()> snapshot_provider_;
  QTimer timer_;
  std::shared_ptr<SharedState> state_;
  std::vector<engine::DiagnoseRegistry::Problem> problems_;
};

}  // namespace ui
