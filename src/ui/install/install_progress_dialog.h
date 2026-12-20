#pragma once

#include <QDialog>

class QPushButton;
class QLabel;
class QProgressBar;

namespace ui {

// Non-blocking modal progress. Cancel requests wait for a staging checkpoint.
class InstallProgressDialog : public QDialog {
  Q_OBJECT
public:
  explicit InstallProgressDialog(QWidget *parent = nullptr);

  // Reset for the next install: window title + empty status + 0% bar.
  void begin(const QString &title);
  // Updates the status line and the bar. percent < 0 switches the bar to
  // the indeterminate (busy) animation; a determinate update switches back.
  void set_status(const QString &status, int percent);

  void set_cancel_enabled(bool enabled);

signals:
  void cancel_requested();

protected:
  void reject() override;

private:
  QPushButton *cancel_button_ = nullptr;
  QLabel *status_label_       = nullptr;
  QProgressBar *progress_bar_ = nullptr;
};

}  // namespace ui
