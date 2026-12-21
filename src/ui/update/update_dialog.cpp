#include "ui/update/update_dialog.h"

#include <QDialogButtonBox>
#include <QLabel>
#include <QPushButton>
#include <QTextBrowser>
#include <QVBoxLayout>

namespace ui {

UpdateDialog::UpdateDialog(const QString &version, const QString &changelog,
                           bool can_install, QWidget *parent)
    : QDialog(parent) {
  setWindowTitle(tr("Update available"));
  setMinimumSize(480, 360);

  auto *layout = new QVBoxLayout(this);
  auto *title =
      new QLabel(tr("GameModManager %1 is available.").arg(version.toHtmlEscaped()), this);
  title->setTextFormat(Qt::PlainText);
  QFont f = title->font();
  f.setBold(true);
  title->setFont(f);
  layout->addWidget(title);

  auto *notes = new QTextBrowser(this);
  notes->setOpenLinks(false);
  notes->setPlainText(changelog.isEmpty() ? tr("No release notes.") : changelog);
  layout->addWidget(notes, 1);

  auto *buttons = new QDialogButtonBox(this);
  auto *primary = buttons->addButton(can_install ? tr("Download and Restart")
                                                 : tr("Open Release Page"),
                                     QDialogButtonBox::AcceptRole);
  auto *skip    = buttons->addButton(tr("Skip This Version"), QDialogButtonBox::ActionRole);
  auto *cancel  = buttons->addButton(QDialogButtonBox::Cancel);
  primary->setDefault(true);
  layout->addWidget(buttons);

  connect(primary, &QPushButton::clicked, this, [this, can_install] {
    choice_ = can_install ? Choice::Install : Choice::OpenReleasePage;
    accept();
  });
  connect(skip, &QPushButton::clicked, this, [this] {
    choice_ = Choice::Skip;
    accept();
  });
  connect(cancel, &QPushButton::clicked, this, &QDialog::reject);
}

}  // namespace ui
