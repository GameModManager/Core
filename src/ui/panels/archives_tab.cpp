#include "ui/panels/archives_tab.h"

#include <QAbstractItemView>
#include <QLabel>
#include <QSize>
#include <QTreeWidget>
#include <QVBoxLayout>

namespace ui {

// --- ArchivesTab ---
ArchivesTab::ArchivesTab(QWidget *parent) : QWidget(parent) {
  auto *layout = new QVBoxLayout(this);
  layout->setContentsMargins(0, 0, 0, 0);
  invalidation_ = new QLabel(this);
  layout->addWidget(invalidation_);
  tree_ = new QTreeWidget(this);
  tree_->setWhatsThis(
      tr("The archives this instance draws files from, and what is inside them."));
  tree_->setColumnCount(1);
  tree_->setHeaderHidden(true);
  tree_->setRootIsDecorated(false);
  tree_->setAlternatingRowColors(true);
  tree_->setSelectionMode(QAbstractItemView::SingleSelection);
  tree_->setIconSize(QSize(16, 16));
  tree_->setEditTriggers(QAbstractItemView::NoEditTriggers);
  layout->addWidget(tree_, 1);
}

void ArchivesTab::set_archives(const QStringList &names, const QStringList &missing) {
  QStringList verified = names;
  for (const auto &name : missing)
    verified.removeAll(name);
  set_archives(names, missing, verified);
}

void ArchivesTab::set_profile_invalidation(bool active, bool supported) {
  if (!supported) {
    invalidation_->setText(active ? tr("Archive invalidation requested but unavailable")
                                  : tr("Archive invalidation off in profile (unavailable)"));
    return;
  }
  invalidation_->setText(active ? tr("Profile requests automatic archive invalidation")
                                : tr("Automatic archive invalidation off in profile"));
}

void ArchivesTab::set_archives(const QStringList &names, const QStringList &missing,
                               const QStringList &verified) {
  tree_->clear();
  for (const auto &name : names) {
    auto *item = new QTreeWidgetItem(tree_);
    item->setText(0, name);
    if (verified.contains(name, Qt::CaseInsensitive))
      item->setToolTip(0, tr("%1: present on disk").arg(name));
    else if (missing.contains(name, Qt::CaseInsensitive))
      item->setToolTip(0, tr("%1: not found on disk").arg(name));
    else
      item->setToolTip(0, tr("%1: listed in profile, location unknown").arg(name));
  }
  tree_->resizeColumnToContents(0);
}

}  // namespace ui