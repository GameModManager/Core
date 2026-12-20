#pragma once

#include <QJsonObject>
#include <QObject>
#include <QString>

#include "ui/main_window/main_window.h"

namespace engine::profile {
struct ModRenamePlan;
}

namespace ui {

struct ModEntry;

// Deferred-until-game-exit queues: pending mod toggles (applied when the game
// exits) and pending NXM downloads (flushed after the game closes). Split out
// of the 7211-line main_window.cpp (Issue #16).
class QueueController : public QObject {
  Q_OBJECT
public:
  explicit QueueController(MainWindow *w, QObject *parent = nullptr);

  bool queue_toggle(const QString &id, bool enabled);
  bool queue_profile();
  void complete_immediate_toggle(const QString &id);
  void restore_toggles();
  [[nodiscard]] bool has_unresolved_toggles() const { return unresolved_toggles_; }
  bool flush_before_launch();
  void prepare_toggle_rename(const ModEntry &row, const engine::profile::ModRename &rename,
                             engine::profile::ModRenamePlan &plan) const;

public slots:
  void flush_pending_changes();
  void update_queue_label();
  void flush_pending_nxm();

private:
  enum class Replay { Restore, Exit, Launch };
  bool reconcile(Replay mode);
  QString journal_path() const;
  QString journal_path(const std::filesystem::path &directory) const;
  QJsonObject toggle_record(const ModEntry &row, bool enabled, bool at_exit) const;
  bool unresolved_toggles_ = false;
  MainWindow *w_ = nullptr;
};

}  // namespace ui