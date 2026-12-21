#include "ui/update/update_controller.h"

#include <QDateTime>
#include <QDesktopServices>
#include <QMessageBox>
#include <QMetaObject>
#include <QPointer>
#include <QProgressDialog>
#include <QThreadPool>
#include <QUrl>

#include <chrono>
#include <optional>

#include "engine/update/update_offer.h"
#include "ui/settings/settings.h"
#include "ui/update/update_dialog.h"

namespace ui {

namespace eu = engine::update;

UpdateController::UpdateController(QWidget *parent_window)
    : QObject(parent_window), window_(parent_window) {}

void UpdateController::check_if_due() {
  auto &s = Settings::instance();
  if (!s.check_for_updates())
    return;
  const QDateTime last = s.last_update_check();
  std::optional<std::chrono::system_clock::time_point> last_tp;
  if (last.isValid())
    last_tp = std::chrono::system_clock::time_point(
        std::chrono::milliseconds(last.toMSecsSinceEpoch()));
  if (!eu::update_check_due(last_tp, std::chrono::system_clock::now()))
    return;
  start_check(false);
}

void UpdateController::check_now() { start_check(true); }

void UpdateController::start_check(bool user_initiated) {
  if (busy_)
    return;
  busy_ = true;
  QPointer<UpdateController> self(this);

  QThreadPool::globalInstance()->start([self, user_initiated] {
    // Created here so a build with no updater (Flatpak, QtIFW, unknown layout)
    // costs nothing and asks nothing of the network.
    std::shared_ptr<eu::SelfUpdater> updater = eu::SelfUpdater::create();
    eu::UpdateInfo info;
    if (updater)
      info = updater->check_for_update();
    if (!self)
      return;
    QMetaObject::invokeMethod(
        self.data(),
        [self, updater, info, user_initiated, has_updater = bool(updater)] {
          if (!self)
            return;
          self->busy_    = false;
          self->updater_ = updater;
          if (!has_updater) {
            if (user_initiated)
              QMessageBox::information(self->window_, tr("Check for updates"),
                                       tr("Updates for this installation come from "
                                          "where you installed it."));
            return;
          }
          if (info.error_message.empty())
            Settings::instance().set_last_update_check(QDateTime::currentDateTime());
          if (!info.error_message.empty() && user_initiated) {
            QMessageBox::warning(self->window_, tr("Check for updates"),
                                 QString::fromStdString(info.error_message));
            return;
          }
          if (!info.available && user_initiated && info.error_message.empty()) {
            QMessageBox::information(self->window_, tr("Check for updates"),
                                     tr("GameModManager is up to date."));
            return;
          }
          self->present(info, user_initiated);
        },
        Qt::QueuedConnection);
  });
}

void UpdateController::present(const eu::UpdateInfo &info, bool user_initiated) {
  auto &s = Settings::instance();
  if (!eu::should_offer_update(info, s.skipped_update_version().toStdString(),
                               user_initiated))
    return;

  const bool can_install = updater_ && updater_->can_install(info);
  UpdateDialog dlg(QString::fromStdString(info.version),
                   QString::fromStdString(info.changelog), can_install, window_);
  if (dlg.exec() != QDialog::Accepted)
    return;

  switch (dlg.choice()) {
  case UpdateDialog::Choice::Skip:
    s.set_skipped_update_version(QString::fromStdString(info.version));
    break;
  case UpdateDialog::Choice::OpenReleasePage:
    if (!info.release_url.empty())
      QDesktopServices::openUrl(QUrl(QString::fromStdString(info.release_url)));
    break;
  case UpdateDialog::Choice::Install:
    install(info);
    break;
  case UpdateDialog::Choice::Cancel:
    break;
  }
}

void UpdateController::install(const eu::UpdateInfo &info) {
  if (busy_ || !updater_)
    return;
  busy_ = true;

  auto *progress = new QProgressDialog(tr("Downloading update\u2026"), QString(), 0, 100,
                                       window_);
  progress->setWindowModality(Qt::WindowModal);
  progress->setCancelButton(nullptr);
  progress->setMinimumDuration(0);
  progress->setValue(0);

  QPointer<UpdateController> self(this);
  QPointer<QProgressDialog> bar(progress);
  auto updater = updater_;

  QThreadPool::globalInstance()->start([self, bar, updater, info] {
    const auto result = updater->install_update(info, [bar](float p) {
      if (bar)
        QMetaObject::invokeMethod(
            bar.data(), [bar, p] { if (bar) bar->setValue(int(p * 100)); },
            Qt::QueuedConnection);
    });
    if (!self)
      return;
    QMetaObject::invokeMethod(
        self.data(),
        [self, bar, updater, result] {
          if (bar)
            bar->deleteLater();
          if (!self)
            return;
          self->busy_ = false;
          if (!result.success) {
            QMessageBox::warning(self->window_, tr("Update failed"),
                                 QString::fromStdString(result.error_message));
            return;
          }
          if (result.requires_restart)
            updater->restart();
        },
        Qt::QueuedConnection);
  });
}

}  // namespace ui
