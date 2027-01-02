#pragma once

#include "ui/widgets/mod_list_model.h"
#include <QSortFilterProxyModel>
#include <Qt>

namespace ui {

// Presentation-only sort/filter proxy between ModView and ModList.
// Source order, priorities, separator bands, folds, and drag semantics are
// preserved: the proxy only permutes ordinary sibling mods inside a band.
class ModListSortProxy : public QSortFilterProxyModel {
  Q_OBJECT
public:
  explicit ModListSortProxy(ModList *source, QObject *parent = nullptr);

  // Display order the user requested (may differ from the base sort order,
  // which is always Ascending because ranks already encode direction).
  Qt::SortOrder display_order() const { return display_order_; }
  int sort_column() const { return sort_column_; }

  void sort(int column, Qt::SortOrder order = Qt::AscendingOrder) override;

  bool lessThan(const QModelIndex &left, const QModelIndex &right) const override;

  bool filterAcceptsRow(int source_row, const QModelIndex &source_parent) const override;

  // Drag guard: internal mod moves only while sorted by Priority ascending.
  bool canDropMimeData(const QMimeData *data, Qt::DropAction action, int row,
                       int column, const QModelIndex &parent) const override;
  bool dropMimeData(const QMimeData *data, Qt::DropAction action, int row,
                    int column, const QModelIndex &parent) override;

  // Rebuild ranks after structural changes.
  void rebuild_ranks();

  // Access to the source model.
  ModList *mod_list() const { return mod_list_; }

  // Between this proxy's indexes and the mod list's. Use these rather than
  // mapToSource/mapFromSource: an MO2 plugin may put its own proxy (a nested
  // separator tree) between the two.
  QModelIndex mapToMods(const QModelIndex &index) const;
  QModelIndex mapFromMods(const QModelIndex &index) const;

signals:
  void drag_refused();

private:
  void rebuild_rank_for(int column, Qt::SortOrder order);

  // The mod list index behind an index of sourceModel().
  QModelIndex below_source(QModelIndex index) const;

  ModList *mod_list_ = nullptr;
  int sort_column_   = ModList::Priority;
  Qt::SortOrder display_order_ = Qt::AscendingOrder;
  mutable QVector<int> rank_;  // rank_[source_row] = display position
};

}  // namespace ui
