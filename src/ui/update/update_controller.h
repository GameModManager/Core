#pragma once

#include <QObject>

#include <memory>

#include "engine/update/self_updater.h"

class QWidget;

namespace ui {

// Owns the app-update flow: the scheduled background check, the prompt and the
// install. Everything platform-specific lives behind engine::update::SelfUpdater;
// the skip/cadence policy lives in engine/update/update_offer.h.
class UpdateController : public QObject {
  Q_OBJECT
public:
  explicit UpdateController(QWidget *parent_window);

  // Runs the scheduled check when the setting is on and one is due.
  void check_if_due();
  // A check the user asked for: ignores the cadence and the skipped version.
  void check_now();

private:
  void start_check(bool user_initiated);
  void present(const engine::update::UpdateInfo &info, bool user_initiated);
  void install(const engine::update::UpdateInfo &info);

  QWidget *window_;
  bool busy_ = false;
  std::shared_ptr<engine::update::SelfUpdater> updater_;
};

}  // namespace ui
