#pragma once

#include <QDialog>
#include <QString>

namespace ui {

// The "a new version is available" prompt. One dialog for every platform:
//   Download and Restart  - install in place (only when `can_install`)
//   Open Release Page     - shown instead when this build cannot install
//   Skip This Version     - silence the automatic prompt for this release
//   Cancel                - ask again at the next scheduled check
class UpdateDialog : public QDialog {
  Q_OBJECT
public:
  enum class Choice { Install, OpenReleasePage, Skip, Cancel };

  UpdateDialog(const QString &version, const QString &changelog, bool can_install,
               QWidget *parent = nullptr);

  Choice choice() const { return choice_; }

private:
  Choice choice_ = Choice::Cancel;
};

}  // namespace ui
