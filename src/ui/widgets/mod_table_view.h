#pragma once

#include <QApplication>
#include <QElapsedTimer>
#include <QHelpEvent>
#include <QIcon>
#include <QLCDNumber>
#include <QList>
#include <QPalette>
#include <QPoint>
#include <QRect>
#include <QScrollBar>
#include <QSize>
#include <QStyledItemDelegate>
#include <QTreeView>
#include <QStringList>

#include <algorithm>

class QAbstractItemModel;
class QAbstractItemView;
class QMouseEvent;
class QStyle;

namespace ui {

class ModList;

// MO2-style digital counter, built once here so the mod-list counter and the
// plugins-tab counter can never drift apart: same object name, digit count and
// flat segments, and colours read from the widget's own QPalette so the
// counter follows whatever theme is active.
inline QLCDNumber *make_lcd_counter(QWidget *parent) {
  auto *lcd = new QLCDNumber(parent);
  lcd->setObjectName("mo2CounterLabel");
  lcd->setDigitCount(4);
  lcd->setSegmentStyle(QLCDNumber::Flat);
  // Flat segments using QPalette text color for clear contrast on any theme.
  QPalette pal = lcd->palette();
  pal.setColor(QPalette::WindowText, pal.color(QPalette::Text));
  lcd->setPalette(pal);
  return lcd;
}

// Flag-icon wrap math, shared by FlagsDelegate::paint and ::sizeHint so the
// two can never disagree and the logic is unit-testable without a widget.
// Number of icons that fit on one line of `cell_width` px (icon width +
// spacing between them), at least 1.
inline int flags_icons_per_line(int cell_width, int icon_width, int spacing) {
  const int step = icon_width + spacing;
  return step > 0 ? std::max(1, cell_width / step) : 1;
}
// Number of lines needed to lay out `count` icons at `per_line` per line.
inline int flags_icon_lines(int count, int per_line) {
  return per_line > 0 ? (count + per_line - 1) / per_line : 0;
}

constexpr int kFlagsSpacing = 2;  // px between adjacent flag icons

// Native cell size for a set of flag icons (all 16x16 today, but take the max
// so a larger icon anywhere in the list keeps every flag legible).
inline QSize flags_cell_size(const QList<QIcon> &icons) {
  QSize cell(16, 16);
  for (const auto &icon : icons)
    cell = cell.expandedTo(icon.actualSize(QSize(16, 16)));
  return cell;
}

// Height a `cell_width`-wide Flags cell needs for `icons`, growing by one icon
// line per wrap. Height 0 = no icons. FlagsDelegate::sizeHint and the plugins
// table (QTableWidget rows need explicit heights) both use this so the two
// layouts can never disagree.
inline QSize flags_wrapped_size(const QList<QIcon> &icons, int cell_width,
                                int spacing = kFlagsSpacing) {
  if (icons.isEmpty())
    return QSize(0, 0);
  const QSize cell   = flags_cell_size(icons);
  const int per_line = flags_icons_per_line(cell_width, cell.width(), spacing);
  const int lines    = flags_icon_lines(icons.size(), per_line);
  return QSize(-1, lines * cell.height());
}

// Index of the flag icon under `local` (a point inside `cell_rect`) or -1.
// Shares the wrap math with FlagsDelegate::paint so the hover hit-test can
// never disagree with what is actually drawn.
inline int flag_icon_at(const QList<QIcon> &icons, const QRect &cell_rect,
                        const QPoint &local) {
  if (icons.isEmpty() || !cell_rect.contains(local))
    return -1;
  const QSize cell = flags_cell_size(icons);
  const int per_line =
      flags_icons_per_line(cell_rect.width(), cell.width(), kFlagsSpacing);
  const int lines   = flags_icon_lines(icons.size(), per_line);
  const int block_h = lines * cell.height();
  const int y0      = cell_rect.top() + std::max(0, (cell_rect.height() - block_h) / 2);
  const int step_x  = cell.width() + kFlagsSpacing;
  const int col     = (local.x() - cell_rect.left()) / step_x;
  const int row     = (local.y() - y0) / cell.height();
  const int idx     = row * per_line + col;
  if (idx < 0 || idx >= icons.size())
    return -1;
  const QRect icon_rect(cell_rect.left() + (idx % per_line) * step_x,
                        y0 + (idx / per_line) * cell.height(), cell.width(),
                        cell.height());
  return icon_rect.contains(local) ? idx : -1;
}

// Delegate for the Flags column. The model returns each flag as an individual
// QIcon under `flag_icons_role`; this delegate paints them one by one at
// native size and, when the column is too narrow for all of them, wraps to
// extra lines and grows the row height (sizeHint). Qt's default single-
// DecorationRole rendering would have squeezed the stack down to one icon slot.
class FlagsDelegate : public QStyledItemDelegate {
  Q_OBJECT
public:
  // `flag_icons_role` is the model/user role carrying the QList<QIcon>.
  // When `flag_tooltips_role` is non-zero it carries a parallel QStringList
  // of per-icon hover text; helpEvent() shows ONLY the entry of the emblem
  // under the cursor (and nothing over empty cell space).
  explicit FlagsDelegate(int flag_icons_role, int flag_tooltips_role = 0,
                         QWidget *parent = nullptr);

protected:
  void paint(QPainter *painter, const QStyleOptionViewItem &option,
             const QModelIndex &index) const override;
  QSize sizeHint(const QStyleOptionViewItem &option,
                 const QModelIndex &index) const override;
  bool helpEvent(QHelpEvent *event, QAbstractItemView *view,
                 const QStyleOptionViewItem &option, const QModelIndex &index) override;

private:
  int flag_icons_role_    = Qt::UserRole;
  int flag_tooltips_role_ = 0;
};

// Vertical scrollbar that paints a small colored mark at each separator row,
// ported from MO2's ViewMarkingScrollBar. Marks are drawn only while the
// "Color the scrollbar at separators" setting is enabled.
class ModMarkingScrollBar : public QScrollBar {
  Q_OBJECT
public:
  explicit ModMarkingScrollBar(QTreeView *view);
  void set_model(QAbstractItemModel *model);

protected:
  void paintEvent(QPaintEvent *event) override;

private:
  QTreeView *view_ = nullptr;
};

// Delegate for the Name column: shifts the checkbox, text, and vendor glyph
// right by the nesting depth (kIndentDepthRole) so nested mods read as
// indented under their parent. Purely visual - load order / priorities are
// untouched. The row background (selection / alternate / model tint) is
// painted exactly once - the indent gutter first, then the content pass - so
// alpha-blended tints are never washed twice. The checkbox is the theme's
// native PE_IndicatorCheckBox drawn at check_indicator_rect(), the same rect
// editorEvent hit-tests. When the row has a nesting depth > 0, KDE-style
// tree connector lines are painted in the indent gutter: the horizontal
// connector runs from the fold arrow area (left edge) to the shifted checkbox.
class IndentDelegate : public QStyledItemDelegate {
  Q_OBJECT
public:
  explicit IndentDelegate(int indent_depth_role, int is_last_child_role,
                          int is_separator_role, int separator_number_role = 0,
                          QWidget *parent = nullptr);

  // The nested row's checkbox rect: sized from the style's own indicator
  // metrics (PM_IndicatorWidth / PM_IndicatorHeight), placed at the cell's
  // left edge plus the indent shift, vertically centered. Shared by paint()
  // and editorEvent() so the drawn checkbox and the clickable area are the
  // same rect by construction - and by the tests. Never derived from
  // SE_ItemViewItemCheckIndicator: several themes (KDE especially) answer
  // that probe with a tiny/empty rect, which drew the nested checkbox as a
  // dot.
  static QRect check_indicator_rect(const QStyle *style, const QRect &cell,
                                    const QWidget *widget, int indent_shift);

protected:
  void paint(QPainter *painter, const QStyleOptionViewItem &option,
             const QModelIndex &index) const override;
  bool editorEvent(QEvent *event, QAbstractItemModel *model,
                   const QStyleOptionViewItem &option,
                   const QModelIndex &index) override;

private:
  int indent_depth_role_           = Qt::UserRole;
  int is_last_child_role_          = Qt::UserRole;
  int is_separator_role_           = Qt::UserRole;
  int separator_number_role_       = 0;
  static constexpr int kIndentStep = 20;  // px per nesting level (visible at depth 1)
  static constexpr int kCenterOffset =
      kIndentStep / 2;  // center of each indentation zone
};

// Anti-bounce guard (Workspace-8fy), shared by every checkable list view:
// true when a checkbox toggle from a real mouse release landed within
// QApplication::doubleClickInterval(), so a double-click in that window is
// the second half of a checkbox aim rather than an open request. Only mouse
// toggles arm it (each view compares the check state across its own
// mouseReleaseEvent); programmatic toggles (profile sync, bulk enable,
// set_plugins) never do, so loads cannot swallow legitimate double-clicks.
class CheckboxBounceGuard {
public:
  void arm() { timer_.start(); }
  [[nodiscard]] bool recent() const {
    return timer_.isValid() &&
           timer_.elapsed() < QApplication::doubleClickInterval();
  }

private:
  QElapsedTimer timer_;
};

class ModView : public QTreeView {
  Q_OBJECT
public:
  explicit ModView(QWidget *parent = nullptr);

  // Re-apply the always-on / as-needed policy for the separator scrollbar
  // coloring setting (called after the Settings dialog closes).
  void apply_scrollbar_policy();

  void setModel(QAbstractItemModel *model) override;
  void set_mod_list(ModList *mod_list) { mod_list_ = mod_list; }
  // Re-layout rows whenever the Flags column is resized: the flag icons wrap
  // to extra lines (growing the row) based on the column width, and the
  // cached row heights must follow the drag. Hides the (non-virtual)
  // QTreeView::setHeader; main_window calls it through ModView*.
  void setHeader(QHeaderView *header);

  // Anti-bounce guard (Workspace-8fy): true when a Name-checkbox toggle
  // from a real mouse release landed within
  // QApplication::doubleClickInterval(). Only mouse toggles arm it (see
  // mouseReleaseEvent) - programmatic toggles (profile sync, bulk enable)
  // never do, so loads cannot swallow legitimate double-clicks.
  [[nodiscard]] bool checkbox_toggle_recent() const;

signals:
  void files_dropped(const QStringList &paths);
  // Files/folders dragged out of the Overwrite info dialog onto mod row
  // `mod_row` (0-based into ModList). The view only reports drops it
  // recognized as living under the Overwrite directory.
  void overwrite_files_dropped(const QStringList &paths, int mod_row);
  // Ctrl+Double-Click on a mod row (MO2 parity): the controller opens the
  // OS file explorer at the mod's folder. Emitted only while the Ctrl
  // modifier is held; the plain double-click (Mod Info popup) is untouched.
  void ctrl_double_clicked(const QModelIndex &index);

protected:
  void dragEnterEvent(QDragEnterEvent *event) override;
  void dragMoveEvent(QDragMoveEvent *event) override;
  void dragLeaveEvent(QDragLeaveEvent *event) override;
  void dropEvent(QDropEvent *event) override;
  void mouseDoubleClickEvent(QMouseEvent *event) override;
  void mouseReleaseEvent(QMouseEvent *event) override;

private:
  bool is_under_overwrite(const QString &path) const;
  ModList *mod_list_ = nullptr;
  // Last Name-checkbox toggle from a real mouse release (see above).
  CheckboxBounceGuard bounce_guard_;
};

// Backward-compat alias
using ModTableView = ModView;

}  // namespace ui
