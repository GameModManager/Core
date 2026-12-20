#include "ui/panels/data_tab.h"
#include "ui/main_window/data_tab_build_worker.h"
#include "ui/panels/panel_utils.h"
#include "ui/preview/preview_window.h"
#include "ui/settings/settings.h"
#include "ui/widgets/column_toggle_header.h"
#include "ui/widgets/file_dialog_memory.h"
#include "ui/widgets/mod_list_model.h"

#include "engine/log/logger.h"
#include "engine/deploy/deploy_utils.h"
#include "engine/deploy/root_override.h"

#include <QAction>
#include <QApplication>
#include <QCheckBox>
#include <QColor>
#include <QDesktopServices>
#include <QFile>
#include <QFileDialog>
#include <QFileInfo>
#include <QFont>
#include <QHash>
#include <QHeaderView>
#include <QIcon>
#include <QMenu>
#include <QShortcut>
#include <QShowEvent>
#include <QSize>
#include <QTextStream>
#include <QTimer>
#include <QTreeWidget>
#include <QTreeWidgetItem>
#include <QUrl>
#include <QVBoxLayout>

#include <algorithm>
#include <cstdint>
#include <filesystem>
#include <utility>
#include <functional>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace ui {

// --- MIME icon + tree helpers ---
namespace {

  QIcon icon_for_file(const QString &file_path) {
    static QFileIconProvider prov;
    auto px = prov.icon(QFileInfo(file_path)).pixmap(16, 16);
    return QIcon(px);
  }

  QIcon folder_icon() {
    static QIcon folder;
    if (folder.isNull()) {
      folder =
          engine::IconManager::instance().resolve_icon("folder", QStyle::SP_DirIcon);
    }
    return folder;
  }

  // MO2 FileTree's MenuItem hint/disabledHint/setTips protocol
  // (filetree.cpp:60-115): an enabled entry shows its hint, and a disabled one
  // shows the hint followed by "Disabled because: <reason>", so the status bar
  // answers why an entry is greyed out instead of going silent. An empty
  // `reason` means the entry has no "disabled because" clause at all.
  void set_menu_tip(QAction *action, const QString &hint,
                    const QString &reason = QString()) {
    if (action->isEnabled() || reason.isEmpty()) {
      action->setStatusTip(hint);
      return;
    }
    QString text = hint.trimmed();
    if (!text.isEmpty()) {
      if (!text.endsWith('.'))
        text += '.';
      text += "\n";
    }
    text += QObject::tr("Disabled because") + ": " + reason.trimmed();
    if (!text.endsWith('.'))
      text += ".";
    action->setStatusTip(text);
  }

  // Find or create a child tree item by name under parent.
  QTreeWidgetItem *ensure_child(QTreeWidgetItem *parent, const QString &name,
                                bool is_dir) {
    for (int i = 0; i < parent->childCount(); ++i) {
      if (parent->child(i)->text(0) == name)
        return parent->child(i);
    }
    auto *item = new QTreeWidgetItem(parent);
    item->setText(0, name);
    if (is_dir)
      item->setIcon(0, folder_icon());
    return item;
  }

  // Roles on Data tab file items (column 0) - set by show_data, consumed by the
  // context menu. Local to this TU; the signals carry the resolved values out.
  enum DataTabItemRole {
    DataRealPathRole = Qt::UserRole,  // QString - on-disk path of the winner
    DataVfsPathRole,                  // QString - merged-view path, game-dir
                                      //           relative (deploy-relative)
    DataOriginModRole,                // QString - winner mod id
    DataHiddenRole,                   // bool - file carries a hidden suffix
    DataProviderPathsRole,            // QStringList - on-disk copy per provider
    DataProviderIdsRole,              // QStringList - provider mod ids
    DataNavRole,                      // int - nav target (kNavTargetData/Root);
                                      //      unset on ordinary rows
    DataArchiveRole,                  // bool - row came out of an archive
                                      //       listing, not the data tree
  };

  // Nav-row targets carried by DataNavRole (see DataTab::View).
  constexpr int kNavTargetData = 0;
  constexpr int kNavTargetRoot = 1;

  // Recursively sort a tree so directories come first, then alphabetical.
  // Navigation rows (DataNavRole set) are pinned to the front at every level so
  // the ".." / data-dir switcher stays reachable regardless of sort order.
  void sort_dirs_first(QTreeWidgetItem *parent) {
    std::vector<QTreeWidgetItem *> children;
    children.reserve(parent->childCount());
    for (int i = 0; i < parent->childCount(); ++i)
      children.push_back(parent->child(i));

    auto first_non_nav = std::stable_partition(
        children.begin(), children.end(), [](const QTreeWidgetItem *c) {
          return !c->data(0, DataNavRole).isNull();
        });

    std::sort(first_non_nav, children.end(),
              [](const QTreeWidgetItem *a, const QTreeWidgetItem *b) {
                bool a_dir = a->childCount() > 0;
                bool b_dir = b->childCount() > 0;
                if (a_dir != b_dir)
                  return a_dir;
                return a->text(0) < b->text(0);
              });

    parent->takeChildren();
    for (auto *c : children)
      parent->addChild(c);
    for (auto *c : children)
      sort_dirs_first(c);
  }

  // Preview support gate: the single source of truth is what the
  // PreviewWindow can render (built-in image/text formats + any
  // plugin-registered preview widget). The context menu and the
  // double-click path both consult it, so a newly registered preview
  // enables both at once.
  static bool can_preview(const QString &path) {
    return preview::PreviewWindow::supports(path);
  }

  // --- Data tab: per-row build + merge helpers. The per-row compute
  // (DataTabRow, build_data_row, the root-view native walk) lives in
  // data_tab_build_worker.{h,cpp} and is shared by the background full build and
  // the incremental install path (apply_mod), so a single row means the same
  // thing in both. The helpers below are the widget-touching half: display-name
  // lookup and the indexed tree upsert.

  // True when the mod list's display-relevant fields (id, name, root-flag) are
  // unchanged. Compared before storing so a show_data with identical inputs can
  // skip the population pass entirely.
  bool same_mod_list(const QVector<ModEntry> &a, const QVector<ModEntry> &b) {
    if (a.size() != b.size())
      return false;
    for (int i = 0; i < a.size(); ++i) {
      if (a[i].id != b[i].id || a[i].name != b[i].name ||
          a[i].root_override != b[i].root_override)
        return false;
    }
    return true;
  }

  // mod id -> display name lookup (used for the source column and tooltips).
  std::unordered_map<std::string, QString>
  build_display_names(const QVector<ModEntry> &all_mods) {
    std::unordered_map<std::string, QString> names;
    for (const auto &m : all_mods)
      names[m.id.toStdString()] = m.name.isEmpty() ? m.id : m.name;
    return names;
  }

  // Find or create a child tree item by name, indexed by its full display path.
  // Unlike ensure_child (a linear child scan, used by ConflictsTab), lookups are
  // O(1) - the Data tab's tree can hold tens of thousands of rows, where the
  // linear scan made the full rebuild O(n^2). item_index_ is kept in sync by
  // every caller.
  QTreeWidgetItem *ensure_indexed_child(QTreeWidgetItem *parent, const QString &name,
                                        const QString &proposed,
                                        const QString &full_path, bool is_dir,
                                        QHash<QString, QTreeWidgetItem *> &index,
                                        QHash<QString, QString> &names,
                                        QSet<QString> &conflicts) {
    const QString want = proposed.isEmpty() ? name : proposed;
    auto it            = index.constFind(full_path);
    if (it != index.constEnd()) {
      // One CI path is one node. The first on-disk spelling is kept; a second
      // different one (Sounds vs sounds vs SOUNDS) means the name is ambiguous,
      // so fall back to the canonical lowercased key for everyone.
      const auto known = names.constFind(full_path);
      if (known != names.constEnd() && known.value() != want &&
          !conflicts.contains(full_path)) {
        conflicts.insert(full_path);
        (*it)->setText(0, name);
      }
      return *it;
    }
    auto *item = new QTreeWidgetItem(parent);
    item->setText(0, conflicts.contains(full_path) ? name : want);
    names.insert(full_path, want);
    if (is_dir)
      item->setIcon(0, folder_icon());
    index.insert(full_path, item);
    return item;
  }

  // Insert or update one row's tree item. When the row is already present it is
  // overwritten in place (provider counts, winner, sizes) so callers never
  // recreate items - this is what keeps the install path incremental.
  QTreeWidgetItem *upsert_data_row(
      QTreeWidget *tree, const DataTabRow &row,
      QHash<QString, QTreeWidgetItem *> &index, QHash<QString, QString> &names,
      QSet<QString> &conflicts) {
    const QColor dim =
        QApplication::palette().color(QPalette::Disabled, QPalette::Text);
    auto parts        = row.path.split('/');
    auto casing_parts = row.casing_path.split('/');
    auto *parent      = tree->invisibleRootItem();
    QString parent_path;
    for (int i = 0; i < parts.size() - 1; ++i) {
      if (!parent_path.isEmpty())
        parent_path += '/';
      parent_path += parts[i];
      const QString proposed = i < casing_parts.size() ? casing_parts[i] : QString();
      parent = ensure_indexed_child(parent, parts[i], proposed, parent_path, true,
                                    index, names, conflicts);
    }

    const QString file_proposed =
        casing_parts.size() == parts.size() ? casing_parts.last() : QString();
    auto *file_item = ensure_indexed_child(parent, parts.last(), file_proposed,
                                           row.path, false, index, names, conflicts);

    // A hidden copy whose display name is already owned by a visible (or
    // earlier hidden) row stays invisible - the visible copy wins.
    if (row.hidden && !file_item->data(0, DataRealPathRole).toString().isEmpty())
      return file_item;

    file_item->setIcon(0, icon_for_file(parts.last()));
    file_item->setText(1, row.size >= 0 ? format_size(row.size) : QString());
    file_item->setText(2, row.source);
    file_item->setToolTip(2, row.all_sources.join(", "));
    if (row.providers > 1) {
      file_item->setText(3, QString::number(row.providers));
      file_item->setToolTip(3, row.all_sources.join("\n"));
    } else {
      file_item->setText(3, QString());
      file_item->setToolTip(3, QString());
    }

    // Per-file metadata for the context menu (real path, merged-view path,
    // origin mod, hidden state, provider copies for preview navigation).
    file_item->setData(0, DataRealPathRole, row.real_path);
    file_item->setData(0, DataVfsPathRole, row.vfs_path);
    file_item->setData(0, DataOriginModRole, row.origin_id);
    file_item->setData(0, DataHiddenRole, row.hidden);
    file_item->setData(0, DataProviderPathsRole, row.provider_paths);
    file_item->setData(0, DataProviderIdsRole, row.provider_ids);

    if (row.hidden) {
      file_item->setForeground(0, dim);
      file_item->setForeground(2, dim);
      file_item->setToolTip(0, DataTab::tr("Hidden file"));
    } else {
      // Reclaim the slot from a previously inserted hidden copy of the same
      // base name: drop its dim so the visible file renders normally.
      file_item->setData(0, Qt::ForegroundRole, QVariant());
      file_item->setData(2, Qt::ForegroundRole, QVariant());
    }
    return file_item;
  }

  // --- Root view (root-override mods + game-native root files) helpers ---

  // Mod ids flagged [General] rootOverride, as displayed in the mod list.
  std::unordered_set<std::string>
  root_override_mod_ids(const QVector<ModEntry> &all_mods) {
    std::unordered_set<std::string> out;
    for (const auto &m : all_mods)
      if (m.root_override)
        out.insert(m.id.toStdString());
    return out;
  }

  // Navigation row that switches the merged tree scope (".." up to the game
  // root, or the data-dir folder back into the data view). Pinned to the front
  // of the tree by insert order (the worker's dirs-first sort keeps it first).
  QTreeWidgetItem *make_nav_item(const QString &label, int target) {
    auto *item = new QTreeWidgetItem();
    item->setText(0, label);
    item->setIcon(0, folder_icon());
    item->setData(0, DataNavRole, target);
    return item;
  }

}  // anonymous namespace

// --- DataTab ---
DataTab::DataTab(QWidget *parent) : QWidget(parent) {
  auto *layout = new QVBoxLayout(this);
  layout->setContentsMargins(0, 0, 0, 0);

  tree_ = new QTreeWidget(this);
  tree_->setWhatsThis(
      tr("This is an overview of your data directory as visible to the game (and "
         "tools). Double-click a file to open or preview it; the right-click menu "
         "refreshes the tree and hides or un-hides individual files."));
  tree_->setColumnCount(4);
  tree_->setHeaderLabels({tr("Name"), tr("Size"), tr("Source"), tr("Providers")});
  auto *header = new ColumnToggleHeaderView(Qt::Horizontal, tree_);
  header->set_column_labels({tr("Name"), tr("Size"), tr("Source"), tr("Providers")});
  tree_->setHeader(header);
  header->setSectionsMovable(true);
  header->setStretchLastSection(false);
  header->setSectionResizeMode(0, QHeaderView::Stretch);
  header->setSectionResizeMode(1, QHeaderView::Interactive);
  header->setSectionResizeMode(2, QHeaderView::Interactive);
  header->setSectionResizeMode(3, QHeaderView::Interactive);
  header->resizeSection(1, 90);
  tree_->setAlternatingRowColors(true);
  tree_->setSelectionMode(QAbstractItemView::SingleSelection);
  tree_->setIconSize(QSize(16, 16));
  tree_->setEditTriggers(QAbstractItemView::NoEditTriggers);
  layout->addWidget(tree_, 1);

  // MO2 parity: double-click opens/executes a file; right-click shows the
  // file/context menu (see on_custom_context_menu).
  connect(tree_, &QTreeWidget::itemDoubleClicked, this,
          &DataTab::on_item_double_clicked);
  tree_->setContextMenuPolicy(Qt::CustomContextMenu);
  connect(tree_, &QTreeWidget::customContextMenuRequested, this,
          &DataTab::on_custom_context_menu);
  connect(tree_, &QTreeWidget::itemExpanded, this, [this](QTreeWidgetItem *item) {
    expand_archive(item);
  });

  // MO2's filter bar (mainwindow.ui:1155-1195). Below the tree, in one row,
  // with MO2's own labels and tooltips. "Archives" also carries the Workarounds
  // "Enable archive parsing" setting (MO2 filetreemodel.cpp:270 ANDs the two),
  // so a build that turned archive parsing off cannot list archive contents
  // even with this box ticked.
  show_archives_ = Settings::instance().experimental_archive_parsing();
  auto *bar      = new QHBoxLayout();
  bar->setContentsMargins(4, 2, 4, 2);
  bar->setSpacing(8);
  auto add_filter = [this, bar](const QString &label, const QString &tip, bool checked,
                                void (DataTab::*setter)(bool)) {
    auto *box = new QCheckBox(label, this);
    box->setToolTip(tip);
    box->setStatusTip(tip);
    box->setWhatsThis(tip);
    box->setChecked(checked);
    connect(box, &QCheckBox::toggled, this, setter);
    bar->addWidget(box);
  };
  add_filter(tr("Conflicts only"),
             tr("Filter the list so that only conflicts are displayed."),
             conflicts_only_, &DataTab::set_conflicts_only);
  add_filter(tr("Archives"),
             tr("Filter the list so that files from archives are shown."),
             show_archives_, &DataTab::set_archives);
  add_filter(tr("Hidden files"), tr("Filter the list so that hidden files are shown."),
             show_hidden_files_, &DataTab::set_hidden_files);
  bar->addStretch(1);
  layout->addLayout(bar);

  // Enter-key activation (Workspace-636): the Enter/Return keys run the
  // same open/preview resolution as a plain double-click on the current
  // item. Dedicated shortcuts (not the activated signal) so a single
  // mouse click can never trigger an open.
  for (const auto key : {Qt::Key_Return, Qt::Key_Enter}) {
    auto *enter = new QShortcut(QKeySequence(key), tree_);
    enter->setContext(Qt::WidgetWithChildrenShortcut);
    connect(enter, &QShortcut::activated, this, [this]() {
      on_item_double_clicked(tree_->currentItem(), 0);
    });
  }

  // Background row building (THREADING.md §0): the per-file stat pass runs on
  // the worker thread; the finished row set arrives via a queued signal and
  // is chunked into the tree on the main thread.
  build_thread_ = new DataTabBuildThread(this);
  connect(build_thread_->worker(), &DataTabBuildWorker::finished, this,
          &DataTab::on_build_finished);
}

DataTab::~DataTab() {
  // Drop the worker thread before the widget dies (its dtor quits and waits
  // for the worker to finish; an in-flight build result is discarded by the
  // receiver being destroyed).
  delete build_thread_;
}

void DataTab::clear_content() {
  // Invalidate any in-flight or in-progress population and wipe the tree.
  ++build_generation_;
  build_pending_ = false;
  pending_rows_.clear();
  pending_pos_ = 0;
  tree_->clear();
  item_index_.clear();
  path_display_names_.clear();
  path_casing_conflicts_.clear();
  applied_rows_.clear();
  // A show event before the next conflict scan must not rebuild the old instance.
  stored_registry_.clear();
  stored_mods_.clear();
  stored_mods_dir_.clear();
  stored_game_mods_dir_.clear();
  stored_game_root_dir_.clear();
  stored_mods_subpath_.clear();
  stored_deploy_prefix_.clear();
  view_ = View::Data;
  dirty_ = false;
}

// --- filter bar + archive contents (MO2 filetreemodel / mainwindow.ui) ---

void DataTab::set_filter_text(const QString &text) {
  if (filter_text_ == text)
    return;
  filter_text_ = text;
  apply_filters();
}

void DataTab::set_conflicts_only(bool on) {
  if (conflicts_only_ == on)
    return;
  conflicts_only_ = on;
  apply_filters();
}

void DataTab::set_archives(bool on) {
  if (show_archives_ == on)
    return;
  show_archives_ = on;
  refresh_archive_indicators();
}

void DataTab::refresh_archive_indicators() {
  for (auto *item : std::as_const(item_index_))
    update_archive_indicator(item);
  apply_filters();
}

void DataTab::set_hidden_files(bool on) {
  if (show_hidden_files_ == on)
    return;
  show_hidden_files_ = on;
  apply_filters();
}

bool DataTab::is_listable_archive(const QString &path) {
  // What the engine can actually open, plus the game archive extensions MO2
  // lists. A .bsa is here because the user will click it and MO2 lists it; the
  // read fails on this platform's libarchive build and the row says so rather
  // than expanding to nothing. Everything else stays a leaf, so no arrow is
  // offered for a file the tree cannot open.
  static const QStringList kExtensions = {"zip", "7z", "tar", "rar", "gz",
                                          "bz2", "xz", "bsa", "ba2"};
  return kExtensions.contains(QFileInfo(path).suffix().toLower());
}

void DataTab::fill_archive_children(QTreeWidgetItem *item, const QString &real_path) {
  std::string error;
  auto archive = engine::FileTree::make_tree_from_archive(
      std::filesystem::path(real_path.toStdString()), &error);
  if (!archive) {
    // MO2 shows an archive node with nothing under it and logs the failure;
    // here the reason goes on the row, because a subtree that stays empty with
    // no explanation reads as "this archive is empty".
    auto *note = new QTreeWidgetItem(item);
    note->setData(0, DataArchiveRole, true);
    note->setText(0, tr("(could not be read)"));
    note->setToolTip(0, QString::fromStdString(error));
    note->setForeground(
        0, QApplication::palette().color(QPalette::Disabled, QPalette::Text));
    return;
  }
  fill_archive_level(item, archive);
}

void DataTab::fill_archive_level(QTreeWidgetItem *parent,
                                 const std::shared_ptr<const engine::FileTree> &tree) {
  for (const auto &entry : *tree) {
    const QString name = QString::fromStdString(entry->name());
    if (name.isEmpty())
      continue;
    auto *child = new QTreeWidgetItem(parent);
    child->setText(0, name);
    child->setIcon(0, entry->is_dir() ? ui::folder_icon() : ui::icon_for_file(name));
    // Marked so the filters and the archive-clearing walk can tell an archive
    // listing from a real data row: it has no provider count, no origin mod
    // and no on-disk path of its own.
    child->setData(0, DataArchiveRole, true);
    if (entry->is_dir()) {
      if (auto sub = entry->as_tree())
        fill_archive_level(child, sub);
    }
  }
}

void DataTab::expand_archive(QTreeWidgetItem *item) {
  if (!item || item->childCount() > 0)
    return;
  if (item->data(0, DataNavRole).isValid())
    return;
  const QString real_path = item->data(0, DataRealPathRole).toString();
  if (real_path.isEmpty() || !is_listable_archive(real_path))
    return;
  // Both gates, exactly MO2: the Workarounds setting AND the filter bar
  // (filetreemodel.cpp:270).
  if (!show_archives_ || !Settings::instance().experimental_archive_parsing())
    return;
  fill_archive_children(item, real_path);
  apply_filters_to(item);
}

void DataTab::apply_filters() {
  if (!tree_)
    return;
  tree_->setUpdatesEnabled(false);
  apply_filters_to(tree_->invisibleRootItem());
  tree_->setUpdatesEnabled(true);
}

bool DataTab::apply_filters_to(QTreeWidgetItem *item) {
  bool visible = item->data(0, DataNavRole).isValid();
  for (int i = 0; i < item->childCount(); ++i)
    visible |= apply_filters_to(item->child(i));

  // Directories follow their descendants. Archive entries have no providers
  // of their own, so the containing file enforces the checkbox filters.
  const bool archive_entry = item->data(0, DataArchiveRole).isValid();
  if (archive_entry || item->data(0, DataHiddenRole).isValid()) {
    bool match = filter_text_.isEmpty();
    for (int col = 0; !match && col < item->columnCount(); ++col)
      match = item->text(col).contains(filter_text_, Qt::CaseInsensitive);
    visible |= match;
    if (!archive_entry) {
      if (conflicts_only_ &&
          item->data(0, DataProviderPathsRole).toStringList().size() < 2)
        visible = false;
      if (!show_hidden_files_ && item->data(0, DataHiddenRole).toBool())
        visible = false;
    }
  }
  if (item != tree_->invisibleRootItem())
    item->setHidden(!visible);
  return visible;
}

void DataTab::upsert_row(const DataTabRow &row) {
  // A winner change keeps the tree item but invalidates its lazy listing.
  auto *previous = item_index_.value(row.path);
  if (previous && !row.hidden && previous->childCount() > 0 &&
      previous->data(0, DataRealPathRole).toString() != row.real_path) {
    previous->setExpanded(false);
    clear_archive_children(previous);
  }
  auto *item = upsert_data_row(tree_, row, item_index_, path_display_names_,
                               path_casing_conflicts_);
  update_archive_indicator(item);
}

void DataTab::update_archive_indicator(QTreeWidgetItem *item) {
  const QString path = item->data(0, DataRealPathRole).toString();
  if (show_archives_ && !path.isEmpty() && is_listable_archive(path) &&
      Settings::instance().experimental_archive_parsing()) {
    item->setChildIndicatorPolicy(QTreeWidgetItem::ShowIndicator);
  } else if (item->childIndicatorPolicy() == QTreeWidgetItem::ShowIndicator) {
    item->setExpanded(false);
    clear_archive_children(item);
    item->setChildIndicatorPolicy(QTreeWidgetItem::DontShowIndicatorWhenChildless);
  }
}

void DataTab::clear_archive_children(QTreeWidgetItem *parent) {
  for (int i = parent->childCount() - 1; i >= 0; --i) {
    if (parent->child(i)->data(0, DataArchiveRole).isValid())
      delete parent->takeChild(i);
  }
}

bool DataTab::has_visible_child(QTreeWidgetItem *parent) {
  for (int i = 0; i < parent->childCount(); ++i)
    if (!parent->child(i)->isHidden())
      return true;
  return false;
}
void DataTab::show_data(
    const std::unordered_map<std::string, std::vector<std::pair<std::string, int>>>
        &registry,
    const QVector<ModEntry> &all_mods, bool conflict_reversed,
    const std::filesystem::path &mods_dir, const std::filesystem::path &game_mods_dir,
    const std::filesystem::path &game_root_dir, const std::string &mods_subpath,
    const std::string &deploy_prefix, bool deploy_include_mod_id) {
  // No-op when nothing display-relevant changed: after a recompute that
  // leaves the registry and mod list untouched, skip the population pass
  // instead of rebuilding the whole tree.
  const bool inputs_changed =
      registry != stored_registry_ || !same_mod_list(stored_mods_, all_mods) ||
      stored_conflict_reversed_ != conflict_reversed || stored_mods_dir_ != mods_dir ||
      stored_game_mods_dir_ != game_mods_dir ||
      stored_game_root_dir_ != game_root_dir || stored_mods_subpath_ != mods_subpath ||
      stored_deploy_prefix_ != deploy_prefix ||
      stored_deploy_include_mod_id_ != deploy_include_mod_id;

  stored_registry_              = registry;
  stored_mods_                  = all_mods;
  stored_conflict_reversed_     = conflict_reversed;
  stored_mods_dir_              = mods_dir;
  stored_game_mods_dir_         = game_mods_dir;
  stored_game_root_dir_         = game_root_dir;
  stored_mods_subpath_          = mods_subpath;
  stored_deploy_prefix_         = deploy_prefix;
  stored_deploy_include_mod_id_ = deploy_include_mod_id;

  if (inputs_changed)
    dirty_ = true;
  if (dirty_)
    request_populate();
}

void DataTab::switch_view(View v) {
  if (view_ == v)
    return;
  view_ = v;
  applied_rows_.clear();  // Navigation changes even if the file rows match.
  // A different view shows a different row set - always repopulate, even if
  // the stored inputs are unchanged.
  dirty_ = true;
  request_populate();
}

void DataTab::showEvent(QShowEvent *) {
  if (dirty_)
    request_populate();
}

void DataTab::request_populate() {
  dirty_         = false;
  build_pending_ = true;
  ++build_generation_;
  build_thread_->start(build_request(), build_generation_);
}

DataTabBuildRequest DataTab::build_request() const {
  DataTabBuildRequest req;
  req.registry              = stored_registry_;
  req.display_names         = build_display_names(stored_mods_);
  req.root_override_mods    = root_override_mod_ids(stored_mods_);
  req.conflict_reversed     = stored_conflict_reversed_;
  req.root_view             = view_ == View::Root;
  req.mods_dir              = stored_mods_dir_;
  req.game_mods_dir         = stored_game_mods_dir_;
  req.game_root_dir         = stored_game_root_dir_;
  req.mods_subpath          = stored_mods_subpath_;
  req.deploy_prefix         = stored_deploy_prefix_;
  req.deploy_include_mod_id = stored_deploy_include_mod_id_;
  return req;
}

void DataTab::on_build_finished(DataTabBuildResult result, quint64 generation) {
  if (generation != build_generation_)
    return;  // a newer build superseded it
  build_pending_ = false;
  apply_build_result(std::move(result));
}

void DataTab::apply_build_result(DataTabBuildResult result) {
  // Identical row set for the current view: the tree already shows it, and
  // applying it again would recreate every item and collapse the user's
  // expansion state (rows encode everything display-relevant, so equality
  // is exact).
  if (!applied_rows_.empty() && result.rows == applied_rows_)
    return;

  // Incremental path: on a mod reorder only the winners of conflicted files
  // change - the path set is identical and most rows compare equal. Updating
  // just the changed rows in place avoids tree_->clear() + recreating all
  // 25k items (the visible reorder stall). Added/removed paths (mod
  // install/uninstall) and small winner-only deltas both go through here;
  // only large structural changes fall through to the chunked full rebuild.
  if (!applied_rows_.empty() && !result.rows.empty()) {
    // Effective row per display path: the worker sorts the visible copy
    // first, so the first occurrence claims the tree slot (mirrors the
    // upsert skip for dimmed duplicates).
    QHash<QString, const DataTabRow *> old_eff;
    old_eff.reserve(static_cast<int>(applied_rows_.size()));
    for (const auto &r : applied_rows_) {
      if (!old_eff.contains(r.path))
        old_eff.insert(r.path, &r);
    }
    QHash<QString, const DataTabRow *> new_eff;
    new_eff.reserve(static_cast<int>(result.rows.size()));
    for (const auto &r : result.rows) {
      if (!new_eff.contains(r.path))
        new_eff.insert(r.path, &r);
    }

    std::vector<QString> removed;
    std::vector<const DataTabRow *> added;
    std::vector<const DataTabRow *> changed;
    removed.reserve(old_eff.size() / 8);
    for (auto it = old_eff.constBegin(); it != old_eff.constEnd(); ++it) {
      auto nit = new_eff.constFind(it.key());
      if (nit == new_eff.constEnd())
        removed.push_back(it.key());
      else if (*(*nit) != *it.value())
        changed.push_back(*nit);
    }
    for (auto it = new_eff.constBegin(); it != new_eff.constEnd(); ++it) {
      if (!old_eff.contains(it.key()))
        added.push_back(it.value());
    }

    const std::size_t delta = removed.size() + added.size() + changed.size();
    const auto base =
        static_cast<std::size_t>(std::max(old_eff.size(), new_eff.size()));
    // Hidden rows share their display slot with a visible copy (the worker
    // sorts the visible copy first and upsert_data_row skips a hidden row
    // whose slot is taken). A delta that flips a slot between hidden and
    // visible cannot be applied with plain upserts, so those rare cases
    // fall through to the full rebuild.
    bool any_hidden = false;
    for (const auto *row : added) {
      if (row->hidden) {
        any_hidden = true;
        break;
      }
    }
    for (const auto *row : changed) {
      if (row->hidden) {
        any_hidden = true;
        break;
      }
    }
    // Nav-row expectation for the current view: a mismatch (view switch
    // with an empty game root, game-root set/cleared) needs the full
    // rebuild so the nav row is recreated correctly.
    bool has_nav    = false;
    auto *root_item = tree_->invisibleRootItem();
    for (int i = 0; i < root_item->childCount(); ++i) {
      if (!root_item->child(i)->data(0, DataNavRole).isNull()) {
        has_nav = true;
        break;
      }
    }
    const bool want_nav = view_ == View::Root || !stored_game_root_dir_.empty();
    if (has_nav != want_nav) {
      // Fall through to the full rebuild below.
    } else if (!any_hidden && base > 0 && delta * 2 <= base) {
      tree_->setUpdatesEnabled(false);
      for (const auto &path : removed) {
        auto it = item_index_.find(path);
        if (it == item_index_.end())
          continue;
        QTreeWidgetItem *item = *it;
        QTreeWidgetItem *parent =
            item->parent() != nullptr ? item->parent() : root_item;
        parent->removeChild(item);
        item_index_.erase(it);
        delete item;
        // Prune directories left empty by the removal (never the
        // invisible root, file-backed items, or the nav row).
        QString dir_path     = path;
        const int slash      = dir_path.lastIndexOf('/');
        dir_path             = slash >= 0 ? dir_path.left(slash) : QString();
        QTreeWidgetItem *cur = parent;
        while (cur != nullptr && cur != root_item && cur->childCount() == 0 &&
               cur->data(0, DataRealPathRole).toString().isEmpty() &&
               cur->data(0, DataNavRole).isNull()) {
          QTreeWidgetItem *grand = cur->parent() != nullptr ? cur->parent() : root_item;
          grand->removeChild(cur);
          if (!dir_path.isEmpty())
            item_index_.remove(dir_path);
          delete cur;
          cur         = grand;
          const int s = dir_path.lastIndexOf('/');
          dir_path    = s >= 0 ? dir_path.left(s) : QString();
        }
      }
      for (const auto *row : added)
        upsert_row(*row);
      for (const auto *row : changed)
        upsert_row(*row);
      // Winner-only deltas (reorder) keep path order, so no re-sort is
      // needed; structural deltas re-sort once (pointer moves, no item
      // recreation).
      if (!added.empty() || !removed.empty())
        sort_dirs_first(root_item);
      apply_filters_to(root_item);
      tree_->setUpdatesEnabled(true);
      applied_rows_ = std::move(result.rows);
      pending_rows_.clear();
      pending_pos_ = 0;
      engine::Logger::instance().debug(
          "Data tab updated incrementally (" +
          std::string(view_ == View::Root ? "root" : "data") + " view): " +
          std::to_string(changed.size()) + " changed, " + std::to_string(added.size()) +
          " added, " + std::to_string(removed.size()) + " removed");
      return;
    }
  }

  applied_rows_.clear();  // No complete snapshot until the final chunk.
  tree_->setUpdatesEnabled(false);
  tree_->clear();
  item_index_.clear();
  path_display_names_.clear();
  path_casing_conflicts_.clear();

  // Scope navigation row: ".." climbs from the data dir to the game root,
  // the data-dir folder climbs back down. Inserted before the rows; the
  // worker's dirs-first sort keeps it pinned to the front.
  if (!result.rows.empty()) {
    if (view_ == View::Root) {
      const QString label = stored_mods_subpath_.empty()
                                ? tr("Data")
                                : QString::fromStdString(stored_mods_subpath_);
      tree_->addTopLevelItem(make_nav_item(label, kNavTargetData));
      tree_->topLevelItem(0)->setToolTip(0, tr("Open the %1 folder").arg(label));
    } else if (!stored_game_root_dir_.empty()) {
      tree_->addTopLevelItem(make_nav_item(tr(".."), kNavTargetRoot));
      tree_->topLevelItem(0)->setToolTip(0, tr("Up to the game root directory"));
    }
  }

  pending_rows_ = std::move(result.rows);
  pending_pos_  = 0;
  tree_->setUpdatesEnabled(true);

  if (pending_rows_.empty()) {
    engine::Logger::instance().debug(
        "Data tab populated (" + std::string(view_ == View::Root ? "root" : "data") +
        " view): 0 files");
    return;
  }
  QTimer::singleShot(0, this, [this, generation = build_generation_]() {
    apply_chunk_step(generation);
  });
}

void DataTab::apply_chunk_step(quint64 generation) {
  if (generation != build_generation_ || pending_rows_.empty())
    return;

  // Fill the next ~100 rows in one event-loop turn (with the tree's updates
  // suspended, so one repaint per chunk) and re-queue for the next turn. A
  // small chunk keeps the first paint snappy on large instances - the rest
  // streams in across subsequent event-loop turns.
  constexpr int kChunk = 100;
  tree_->setUpdatesEnabled(false);
  const bool filtering =
      conflicts_only_ || !show_hidden_files_ || !filter_text_.isEmpty();
  int n = 0;
  while (pending_pos_ < pending_rows_.size() && n < kChunk) {
    const auto &row = pending_rows_[pending_pos_];
    const bool replacing = filtering && item_index_.contains(row.path);
    upsert_row(row);
    if (filtering) {
      auto *item = item_index_.value(row.path);
      bool visible = apply_filters_to(item);
      // A new nonmatch cannot hide an existing sibling. Only a replacement
      // can remove a previous match and require checking siblings again.
      for (auto *dir = item->parent(); dir; dir = dir->parent()) {
        if (!visible && dir->childCount() > 1) {
          if (!replacing)
            break;
          visible = has_visible_child(dir);
        }
        dir->setHidden(!visible);
      }
    }
    ++pending_pos_;
    ++n;
  }
  tree_->setUpdatesEnabled(true);

  if (pending_pos_ < pending_rows_.size()) {
    QTimer::singleShot(0, this, [this, generation]() { apply_chunk_step(generation); });
    return;
  }

  applied_rows_ = std::move(pending_rows_);
  engine::Logger::instance().debug(
      "Data tab populated (" + std::string(view_ == View::Root ? "root" : "data") +
      " view): " + std::to_string(applied_rows_.size()) + " files");
  // Folders start collapsed (MO2-style: the tree opens with subfolders
  // closed); double-click expands in place.
}

void DataTab::apply_mod(
    const std::unordered_map<std::string, std::vector<std::pair<std::string, int>>>
        &registry,
    const std::string &mod_id, const QVector<ModEntry> &all_mods,
    bool conflict_reversed, const std::filesystem::path &mods_dir,
    const std::filesystem::path &game_mods_dir,
    const std::filesystem::path &game_root_dir, const std::string &mods_subpath,
    const std::string &deploy_prefix, bool deploy_include_mod_id) {
  if (registry.empty())
    return;

  // Keep the stored inputs in sync so a later view switch rebuilds with the
  // freshly installed mod included.
  stored_registry_              = registry;
  stored_mods_                  = all_mods;
  stored_conflict_reversed_     = conflict_reversed;
  stored_mods_dir_              = mods_dir;
  stored_game_mods_dir_         = game_mods_dir;
  stored_game_root_dir_         = game_root_dir;
  stored_mods_subpath_          = mods_subpath;
  stored_deploy_prefix_         = deploy_prefix;
  stored_deploy_include_mod_id_ = deploy_include_mod_id;

  // A background population is in flight (building on the worker thread, or
  // its row set still being chunked into the tree). Merging into the
  // half-built tree would interleave stale rows with the new mod's - cancel
  // the in-flight build and let a fresh one supersede it instead.
  if (build_pending_ || !pending_rows_.empty()) {
    ++build_generation_;
    pending_rows_.clear();
    pending_pos_ = 0;
    dirty_       = true;
    if (isVisible())
      request_populate();
    return;
  }

  const bool root_view     = view_ == View::Root;
  const auto display_names = build_display_names(all_mods);
  const auto root_mods     = root_override_mod_ids(all_mods);

  bool any = false;
  for (const auto &[path, owners] : registry) {
    if (owners.empty())
      continue;
    bool provides = false;
    for (const auto &[owner, _] : owners) {
      if (owner == mod_id) {
        provides = true;
        break;
      }
    }
    if (!provides)
      continue;
    const auto cls =
        engine::classify_registry_path(path, owners, root_mods, deploy_prefix);
    if (root_view && cls.space != engine::DeploySpace::Root)
      continue;
    if (!root_view && cls.space != engine::DeploySpace::Data)
      continue;
    any = true;
    upsert_row(build_data_row(path, cls.display_path, owners, display_names,
                              conflict_reversed, mods_dir, game_mods_dir,
                              cls.space, deploy_prefix, deploy_include_mod_id,
                              root_mods));
  }

  if (any) {
    sort_dirs_first(tree_->invisibleRootItem());
    apply_filters();
    applied_rows_.clear();  // the in-place merge no longer matches the last build
    engine::Logger::instance().debug(
        "Data tab updated incrementally for installed mod: " + mod_id);
  }
}

void DataTab::on_item_double_clicked(QTreeWidgetItem *item, int column) {
  (void)column;
  if (!item)
    return;
  // Navigation rows (".." / data-dir folder) switch the merged tree scope.
  if (!item->data(0, DataNavRole).isNull()) {
    switch_view(item->data(0, DataNavRole).toInt() == kNavTargetRoot ? View::Root
                                                                     : View::Data);
    return;
  }
  const QString real_path = item->data(0, DataRealPathRole).toString();
  if (real_path.isEmpty())
    return;
  // Modifier roles (Workspace-co2/636, user ruling 2026-09-26): Ctrl reveals
  // the containing folder in the OS file manager (mirroring the mod list,
  // featuremap row 784), Alt is the on-the-fly swap between the OS handler and
  // the built-in preview, and the doubleClicksOpenPreviews setting is the
  // persisted default that plain double-click follows. Precedence and the full
  // truth table live on resolve_double_click in the header.
  const auto mods   = QApplication::keyboardModifiers();
  const bool ctrl   = mods & Qt::ControlModifier;
  const bool alt    = mods & Qt::AltModifier;
  const bool is_exe = real_path.endsWith(".exe", Qt::CaseInsensitive) ||
                      QFileInfo(real_path).isExecutable();
  switch (resolve_double_click(Settings::instance().double_clicks_open_previews(), ctrl,
                               alt, can_preview(real_path), is_exe)) {
  case DoubleClickAction::Reveal:
    reveal_item(item);
    break;
  case DoubleClickAction::Preview:
    preview_item(item);
    break;
  case DoubleClickAction::Execute:
  case DoubleClickAction::Open:
    open_item(item);
    break;
  }
}

DataTab::DoubleClickAction DataTab::resolve_double_click(bool previews_setting_on,
                                                         bool ctrl_pressed,
                                                         bool alt_pressed,
                                                         bool preview_supported,
                                                         bool is_executable) {
  // Truth table and precedence are documented on the declaration in
  // data_tab.h. In short: Ctrl reveals, executables execute, Alt inverts the
  // previews setting for this one click, and anything with no preview handler
  // always falls back to the OS handler.
  if (ctrl_pressed)
    return DoubleClickAction::Reveal;
  if (is_executable)
    return DoubleClickAction::Execute;
  const bool want_preview = previews_setting_on != alt_pressed;
  if (want_preview && preview_supported)
    return DoubleClickAction::Preview;
  return DoubleClickAction::Open;
}

QString DataTab::reveal_dir(const QString &real_path) {
  if (real_path.isEmpty())
    return {};
  return QFileInfo(real_path).absolutePath();
}

void DataTab::reveal_item(QTreeWidgetItem *item) {
  const QString dir = reveal_dir(item->data(0, DataRealPathRole).toString());
  if (!dir.isEmpty())
    QDesktopServices::openUrl(QUrl::fromLocalFile(dir));
}

void DataTab::open_item(QTreeWidgetItem *item) {
  const QString real_path = item->data(0, DataRealPathRole).toString();
  if (real_path.isEmpty())
    return;
  const bool is_exe = real_path.endsWith(".exe", Qt::CaseInsensitive);
  if (is_exe || QFileInfo(real_path).isExecutable())
    emit execute_requested(real_path, is_exe,
                           item->data(0, DataVfsPathRole).toString());
  else
    emit open_requested(real_path);
}

void DataTab::preview_item(QTreeWidgetItem *item) {
  const QString primary = item->data(0, DataRealPathRole).toString();
  if (primary.isEmpty())
    return;
  const QStringList paths = item->data(0, DataProviderPathsRole).toStringList();
  const QStringList names = item->data(0, DataProviderIdsRole).toStringList();
  emit preview_requested(primary, paths, names);
}

void DataTab::on_custom_context_menu(const QPoint &pos) {
  auto *item = tree_->itemAt(pos);
  if (!item)
    return;
  // Navigation rows have no file menu - double-click switches the scope.
  if (!item->data(0, DataNavRole).isNull())
    return;

  QMenu menu(this);
  menu.setToolTipsVisible(true);

  // File actions only for leaf items backed by a real file. Directories and
  // empty space get the common menus only (MO2's addDirectoryMenus is a
  // no-op, so this matches).
  if (item->childCount() == 0 && !item->data(0, DataRealPathRole).toString().isEmpty())
    add_file_menus(menu, item);

  add_common_menus(menu);
  menu.exec(tree_->viewport()->mapToGlobal(pos));
}

void DataTab::add_file_menus(QMenu &menu, QTreeWidgetItem *item) {
  const QString real_path = item->data(0, DataRealPathRole).toString();
  const bool hidden       = item->data(0, DataHiddenRole).toBool();
  const bool is_exe       = real_path.endsWith(".exe", Qt::CaseInsensitive) ||
                            QFileInfo(real_path).isExecutable();

  // Open/Execute, Preview, Add as Executable. The first enabled one of the
  // first three is bolded (MO2). VFS is not a separate menu entry: the plain
  // Execute (executables) and Add-as-Executable both carry the merged
  // DataVfsPathRole so the receiver launches through the overlay (merged
  // view) - exactly what MO2's plain Execute does when a mod is active.
  // Non-executables open by their physical path (Open carries no VFS role).
  auto *open_action =
      menu.addAction(is_exe ? tr("&Execute") : tr("&Open"), this, [this, item]() {
        open_item(item);
      });
  set_menu_tip(open_action, is_exe
                                ? tr("Launches this program (in the merged mod view)")
                                : tr("Opens this file with its default handler"));

  auto *preview_action = menu.addAction(tr("&Preview"), this, [this, item]() {
    preview_item(item);
  });
  preview_action->setEnabled(can_preview(real_path));
  set_menu_tip(preview_action, tr("Previews this file within GameModManager"),
               tr("This file has no preview handler associated with it"));

  // MO2 FileTree parity (Workspace-co2 row 411): bold the default
  // (first-enabled) menu entry - the action a plain double-click runs.
  // Executables always execute, so Execute stays the default regardless
  // of the setting; otherwise the previews setting picks Preview vs Open
  // (Preview only when a handler exists).
  const bool preview_default = !is_exe &&
                               Settings::instance().double_clicks_open_previews() &&
                               can_preview(real_path);
  auto *default_action       = preview_default ? preview_action : open_action;
  QFont default_font         = default_action->font();
  default_font.setBold(true);
  default_action->setFont(default_font);

  menu.addSeparator();

  auto *add_exe_action = menu.addAction(tr("&Add as Executable"), this, [this, item]() {
    // Carry the merged-view (deploy-relative) path: it is what the
    // launch overlay resolves, never the on-disk mods-folder path. The
    // physical winning copy rides along so the receiver can extract
    // the exe's icon even before any deploy makes the merged path
    // reachable.
    emit add_executable_requested(item->data(0, DataVfsPathRole).toString(),
                                  item->text(0),
                                  item->data(0, DataRealPathRole).toString());
  });
  add_exe_action->setEnabled(is_exe);
  set_menu_tip(add_exe_action, tr("Add this file to the executables list"),
               tr("This file is not executable"));

  auto *reveal_action = menu.addAction(tr("Reveal in E&xplorer"), this, [this, item]() {
    reveal_item(item);
  });
  set_menu_tip(reveal_action, tr("Opens the file in the file manager"));

  const QString origin_mod_id = item->data(0, DataOriginModRole).toString();
  const bool game_native      = origin_mod_id == QLatin1String(kGameRootNativeId);
  auto *mod_info_action =
      menu.addAction(tr("Open &Mod Info"), this, [this, origin_mod_id]() {
        emit open_mod_info_requested(origin_mod_id);
      });
  const bool managed = !origin_mod_id.isEmpty() &&
                       origin_mod_id != QLatin1String(kOverwriteModId) &&
                       origin_mod_id != QLatin1String(kMergedModId) && !game_native;
  mod_info_action->setEnabled(managed);
  set_menu_tip(mod_info_action, tr("Opens the Mod Info Window"),
               tr("This file is not in a managed mod"));

  auto *hide_action = menu.addAction(
      hidden ? tr("&Un-Hide") : tr("&Hide"), this, [this, item, hidden]() {
        emit hide_requested(item->data(0, DataRealPathRole).toString(),
                            item->data(0, DataOriginModRole).toString(), !hidden);
      });
  hide_action->setEnabled(!game_native);
  set_menu_tip(hide_action, hidden ? tr("Un-hides the file") : tr("Hides the file"),
               tr("This file belongs to the game"));
}

void DataTab::add_common_menus(QMenu &menu) {
  menu.addSeparator();

  auto *save_action = menu.addAction(tr("&Save Tree to Text File..."), this, [this]() {
    dump_tree_to_file();
  });
  set_menu_tip(save_action, tr("Writes the list of files to a text file"));

  auto *refresh_action = menu.addAction(tr("&Refresh"), this, [this]() {
    emit refresh_requested();
  });
  set_menu_tip(refresh_action, tr("Refreshes the list"));

  auto *expand_action = menu.addAction(tr("Ex&pand All"), this, [this]() {
    tree_->expandAll();
  });
  set_menu_tip(expand_action, tr("Opens every folder in the list"));

  auto *collapse_action = menu.addAction(tr("&Collapse All"), this, [this]() {
    tree_->collapseAll();
  });
  set_menu_tip(collapse_action, tr("Closes every folder in the list"));
}

void DataTab::dump_tree_to_file() {
  const QString file_path = FileDialogMemory::get_save_file_name(
      "data-tab-save-tree", this, tr("Save Tree to Text File"), QString(),
      tr("Text files (*.txt);;All files (*)"));
  if (file_path.isEmpty())
    return;

  QFile file(file_path);
  if (!file.open(QIODevice::WriteOnly | QIODevice::Text))
    return;

  QTextStream out(&file);
  std::function<void(QTreeWidgetItem *, int)> write = [&](QTreeWidgetItem *parent,
                                                          int depth) {
    for (int i = 0; i < parent->childCount(); ++i) {
      auto *child = parent->child(i);
      out << QString(depth * 2, ' ') << child->text(0);
      if (child->childCount() == 0) {
        if (!child->text(1).isEmpty())
          out << "  (" << child->text(1) << ')';
        if (!child->text(2).isEmpty())
          out << "  " << child->text(2);
      }
      out << '\n';
      write(child, depth + 1);
    }
  };
  write(tree_->invisibleRootItem(), 0);
}

}  // namespace ui
