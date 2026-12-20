#pragma once

#include <QList>
#include <QString>
#include <QStringList>

namespace ui {

class MainWindow;
struct ModEntry;

// The one place that changes which mods exist.
//
// Callers (the mod-list actions, the mod-info dialog, ...) never touch the
// mod folder, the model row, the download manifest or the plugin event bus
// themselves: they hand ModStore ids and get a per-id result back. Everything
// that has to change together for a removal changes here, in one order, so
// the paths cannot drift apart. Identity is the mod id, never a row index: ids
// stay valid while the model shifts underneath a multi-mod operation.
//
// Removal is per mod and fail-safe: the model row and the "removed" event only
// change after the folder is really gone; a failure leaves that mod untouched
// and does not stop the others.
class ModStore {
public:
  explicit ModStore(MainWindow *w);

  struct Failure {
    QString id;
    QString reason;  // user-presentable
  };
  struct RemoveResult {
    QStringList removed;
    QList<Failure> failed;
    [[nodiscard]] bool all_ok() const { return failed.isEmpty(); }
  };

  // Empty only for rows owned by the instance. Rechecked at removal time.
  [[nodiscard]] static QString removal_block_reason(const ModEntry &entry);
  [[nodiscard]] RemoveResult remove(const QStringList &ids);

private:
  MainWindow *w_;
};

}  // namespace ui
