#include "ui/widgets/notifications_dialog.h"

#include <QDesktopServices>
#include <QDialogButtonBox>
#include <QFont>
#include <QHeaderView>
#include <QPushButton>
#include <QSettings>
#include <QTextBrowser>
#include <QTreeWidget>
#include <QUrl>
#include <QVBoxLayout>

namespace ui {

namespace {

  QString problem_short_text(const engine::DiagnoseRegistry::Problem &problem) {
    if (problem.short_description && !problem.short_description->empty())
      return QString::fromStdString(*problem.short_description);
    if (problem.full_description && !problem.full_description->empty())
      return QString::fromStdString(*problem.full_description);
    return QObject::tr("Description missing");
  }

  QString problem_full_text(const engine::DiagnoseRegistry::Problem &problem) {
    if (problem.full_description && !problem.full_description->empty())
      return QString::fromStdString(*problem.full_description);
    if (problem.short_description && !problem.short_description->empty())
      return QString::fromStdString(*problem.short_description);
    return QObject::tr("Description missing");
  }

}  // namespace

NotificationsDialog::NotificationsDialog(
    std::vector<engine::DiagnoseRegistry::Problem> problems, RefreshFn refresh_fn,
    QWidget *parent)
    : QDialog(parent), problems_(std::move(problems)),
      refresh_fn_(std::move(refresh_fn)) {
  setWindowTitle(tr("Notifications"));
  resize(620, 420);

  auto *layout = new QVBoxLayout(this);

  problems_widget_ = new QTreeWidget(this);
  problems_widget_->setColumnCount(2);
  problems_widget_->setHeaderHidden(true);
  problems_widget_->setRootIsDecorated(false);
  problems_widget_->setSelectionMode(QAbstractItemView::SingleSelection);
  problems_widget_->header()->setStretchLastSection(false);
  problems_widget_->header()->setSectionResizeMode(0, QHeaderView::Stretch);
  problems_widget_->header()->setSectionResizeMode(1, QHeaderView::ResizeToContents);
  layout->addWidget(problems_widget_, 1);

  description_text_ = new QTextBrowser(this);
  description_text_->setReadOnly(true);
  description_text_->setOpenExternalLinks(false);
  description_text_->setPlaceholderText(
      tr("Click a notification above to get more details..."));
  description_text_->setMinimumHeight(140);
  layout->addWidget(description_text_, 1);

  auto *buttons = new QDialogButtonBox(QDialogButtonBox::Close, this);
  connect(buttons, &QDialogButtonBox::rejected, this, &QDialog::accept);
  layout->addWidget(buttons);

  connect(problems_widget_, &QTreeWidget::itemSelectionChanged, this,
          &NotificationsDialog::on_selection_changed);
  connect(description_text_, &QTextBrowser::anchorClicked, this,
          [](const QUrl &url) {
            const auto scheme = url.scheme().toLower();
            if (scheme == QLatin1String("http") || scheme == QLatin1String("https") ||
                scheme == QLatin1String("file")) {
              QDesktopServices::openUrl(url);
            }
          });

  populate();

  QSettings settings;
  const QByteArray geom =
      settings.value(QStringLiteral("notifications_dialog/geometry")).toByteArray();
  if (!geom.isEmpty())
    restoreGeometry(geom);
}

NotificationsDialog::~NotificationsDialog() {
  QSettings settings;
  settings.setValue(QStringLiteral("notifications_dialog/geometry"), saveGeometry());
}

void NotificationsDialog::set_problems(
    std::vector<engine::DiagnoseRegistry::Problem> problems) {
  problems_ = std::move(problems);
  populate();
}

void NotificationsDialog::populate() {
  problems_widget_->clear();
  has_problems_ = !problems_.empty();

  if (!has_problems_) {
    auto *item = new QTreeWidgetItem(problems_widget_);
    item->setText(0, tr("(There are no notifications)"));
    item->setText(1, QString());
    item->setData(0, Qt::UserRole, QString());
    QFont font = item->font(0);
    font.setItalic(true);
    item->setFont(0, font);
    description_text_->clear();
    return;
  }

  for (size_t i = 0; i < problems_.size(); ++i) {
    const auto &problem = problems_[i];
    auto *item          = new QTreeWidgetItem(problems_widget_);
    item->setText(0, problem_short_text(problem));
    item->setData(0, Qt::UserRole, problem_full_text(problem));

    if (problem.has_guided_fix && problem.start_guided_fix) {
      auto *fix_button = new QPushButton(tr("Fix"), problems_widget_);
      fix_button->setAutoDefault(false);
      connect(fix_button, &QPushButton::clicked, this, [this, i] { run_fix(i); });
      problems_widget_->setItemWidget(item, 1, fix_button);
    } else {
      item->setText(1, tr("No guided fix"));
    }
  }

  if (problems_widget_->topLevelItemCount() > 0)
    problems_widget_->setCurrentItem(problems_widget_->topLevelItem(0));
}

void NotificationsDialog::on_selection_changed() {
  auto *item = problems_widget_->currentItem();
  if (!item) {
    description_text_->clear();
    return;
  }
  const QString text = item->data(0, Qt::UserRole).toString();
  description_text_->setHtml(text);
}

void NotificationsDialog::run_fix(size_t index) {
  if (index >= problems_.size())
    return;
  auto fix = problems_[index].start_guided_fix;
  if (fix)
    fix();
  if (refresh_fn_)
    set_problems(refresh_fn_());
}

}  // namespace ui
