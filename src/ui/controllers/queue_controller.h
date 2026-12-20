#pragma once

#include <QJsonObject>
#include <QObject>
#include <QString>

#include "ui/main_window/main_window.h"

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
  void flush_before_launch();

public slots:
  void flush_pending_changes();
  void update_queue_label();
  void flush_pending_nxm();

private:
  enum class Replay { Restore, Exit, Launch };
  void reconcile(Replay mode);
  QString journal_path() const;
  QJsonObject toggle_record(const ModEntry &row, bool enabled, bool at_exit) const;
  MainWindow *w_ = nullptr;
};

}  // namespace ui