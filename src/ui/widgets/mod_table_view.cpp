#include "ui/widgets/mod_table_view.h"
#include "engine/mod/archive/archive_extractor.h"
#include "ui/widgets/mod_list_model.h"
#include "ui/settings/settings.h"

#include <QAbstractItemModel>
#include <QAbstractProxyModel>
#include <QAbstractItemView>
#include <QApplication>
#include <QDragEnterEvent>
#include <QDropEvent>
#include <QFileInfo>
#include <QHeaderView>
#include <QHelpEvent>
#include <QMimeData>
#include <QMouseEvent>
#include <QPainter>
#include <QPen>
#include <QStyle>
#include <QStyleOptionButton>
#include <QStyleOptionSlider>
#include <QToolTip>
#include <QUrl>

#include <algorithm>

namespace ui {

static QList<QIcon> flags_for_index(const QModelIndex &index, int role) {
  return index.data(role).value<QList<QIcon>>();
}

FlagsDelegate::FlagsDelegate(int flag_icons_role, int flag_tooltips_role,
                             QWidget *parent)
    : QStyledItemDelegate(parent), flag_icons_role_(flag_icons_role),
      flag_tooltips_role_(flag_tooltips_role) {}

void FlagsDelegate::paint(QPainter *painter, const QStyleOptionViewItem &option,
                          const QModelIndex &index) const {
  // Background / selection / focus via the default path. The model answers no
  // DecorationRole for a cell this delegate owns (Flags, Conflicts, Source),
  // so nothing extra is drawn here and the badges below are the only paint.
  QStyledItemDelegate::paint(painter, option, index);

  const QList<QIcon> icons = flags_for_index(index, flag_icons_role_);
  if (icons.isEmpty())
    return;

  const QSize cell = flags_cell_size(icons);
  const int per_line =
      flags_icons_per_line(option.rect.width(), cell.width(), kFlagsSpacing);
  const int lines = flags_icon_lines(icons.size(), per_line);
  if (lines <= 0)
    return;

  const QIcon::Mode mode =
      (option.state & QStyle::State_Selected)
          ? QIcon::Selected
          : ((option.state & QStyle::State_Enabled) ? QIcon::Normal : QIcon::Disabled);

  const int step_x  = cell.width() + kFlagsSpacing;
  const int block_h = lines * cell.height();
  const int y0 = option.rect.top() + std::max(0, (option.rect.height() - block_h) / 2);
  for (int i = 0; i < icons.size(); ++i) {
    const QRect target(option.rect.left() + (i % per_line) * step_x,
                       y0 + (i / per_line) * cell.height(), cell.width(),
                       cell.height());
    icons[i].paint(painter, target, Qt::AlignCenter, mode, QIcon::Off);
  }
}

QSize FlagsDelegate::sizeHint(const QStyleOptionViewItem &option,
                              const QModelIndex &index) const {
  const QList<QIcon> icons = flags_for_index(index, flag_icons_role_);
  if (icons.isEmpty())
    return QStyledItemDelegate::sizeHint(option, index);

  // A hidden Flags column must not inflate row heights.
  if (const auto *view = qobject_cast<const QTreeView *>(option.widget)) {
    if (view->isColumnHidden(index.column()))
      return QStyledItemDelegate::sizeHint(option, index);
  }

  int cell_width = -1;
  if (const auto *view = qobject_cast<const QTreeView *>(option.widget))
    cell_width = view->columnWidth(index.column());
  if (cell_width <= 0)
    cell_width = 80;  // default Flags column width

  // Width -1 = no preference; QTreeView only uses the height for row layout.
  return flags_wrapped_size(icons, cell_width);
}

bool FlagsDelegate::helpEvent(QHelpEvent *event, QAbstractItemView *view,
                              const QStyleOptionViewItem &option,
                              const QModelIndex &index) {
  if (event->type() == QEvent::ToolTip && flag_tooltips_role_ != 0) {
    const QStringList tips = index.data(flag_tooltips_role_).value<QStringList>();
    if (!tips.isEmpty()) {
      const QList<QIcon> icons = flags_for_index(index, flag_icons_role_);
      const int i              = flag_icon_at(icons, option.rect, event->pos());
      if (i >= 0 && i < tips.size()) {
        QToolTip::showText(event->globalPos(), tips[i], view);
        return true;
      }
      // Over the Flags cell but not on an emblem: no tooltip at all.
      return true;
    }
  }
  return QStyledItemDelegate::helpEvent(event, view, option, index);
}

static bool is_supported_archive(const QString &path) {
  return engine::ArchiveExtractor::drop_candidate(path.toStdString());
}

IndentDelegate::IndentDelegate(int indent_depth_role, int is_last_child_role,
                               int is_separator_role, int separator_number_role,
                               QWidget *parent)
    : QStyledItemDelegate(parent), indent_depth_role_(indent_depth_role),
      is_last_child_role_(is_last_child_role), is_separator_role_(is_separator_role),
      separator_number_role_(separator_number_role) {}

QRect IndentDelegate::check_indicator_rect(const QStyle *style, const QRect &cell,
                                           const QWidget *widget, int indent_shift) {
  const int w = style->pixelMetric(QStyle::PM_IndicatorWidth, nullptr, widget);
  const int h = style->pixelMetric(QStyle::PM_IndicatorHeight, nullptr, widget);
  return QRect(cell.left() + indent_shift, cell.top() + (cell.height() - h) / 2, w, h);
}

void IndentDelegate::paint(QPainter *painter, const QStyleOptionViewItem &option,
                           const QModelIndex &index) const {
  const int depth = index.data(indent_depth_role_).toInt();
  const QString sep_number =
      separator_number_role_ != 0 ? index.data(separator_number_role_).toString()
                                  : QString();

  // Resolve the full option exactly like QStyledItemDelegate::paint would,
  // but ONCE, so each pass below controls which pieces it draws. (Calling
  // QStyledItemDelegate::paint re-runs initStyleOption per call and re-reads
  // CheckStateRole from the model, so clearing HasCheckIndicator on a pass
  // did NOT suppress its checkbox - the nested rows drew two checkboxes.)
  QStyleOptionViewItem opt = option;
  initStyleOption(&opt, index);
  const QWidget *widget = opt.widget ? opt.widget : nullptr;
  QStyle *style         = widget ? widget->style() : QApplication::style();

  if (depth <= 0 && sep_number.isEmpty()) {
    style->drawControl(QStyle::CE_ItemViewItem, &opt, painter, widget);
    return;
  }

  // Dedicated left-edge slot for automatic separator numbering (right after
  // the Fold arrow column). Sized from the widest digit times the zero-padded
  // length so all rows align and centered separator text never enters it.
  int num_w = 0;
  if (!sep_number.isEmpty()) {
    constexpr int kNumPadX = 6;
    const QFontMetrics fm(opt.font);
    int digit_w = 0;
    for (char d = '0'; d <= '9'; ++d)
      digit_w = std::max(digit_w, fm.horizontalAdvance(QLatin1Char(d)));
    num_w = digit_w * sep_number.size() + kNumPadX * 2;
  }

  // indentShift is the pure gutter width (depth * kIndentStep). The checkbox
  // and connector lines use this. Centered text (separators with "Center text
  // on separators" on, the default) doubles so a centered row indents the
  // same full kIndentStep per level a left-aligned row does.
  int indentShift = depth * kIndentStep;
  int shift       = indentShift;
  if (opt.displayAlignment & Qt::AlignHCenter)
    shift *= 2;

  // Measure checkbox width if present (needed for text offset past the
  // shifted checkbox): the indicator's own width plus the label spacing a
  // real checkbox row leaves between indicator and text - the same layout
  // the parent rows get from the style's item layout.
  int checkboxWidth = 0;
  if (opt.features & QStyleOptionViewItem::HasCheckIndicator) {
    checkboxWidth =
        style->pixelMetric(QStyle::PM_IndicatorWidth, nullptr, widget) +
        style->pixelMetric(QStyle::PM_CheckBoxLabelSpacing, nullptr, widget);
  }

  // Pass 1: background only (no checkbox, no text, no focus) in the indent
  // gutter. The content pass below paints the panel for its own rect, so the
  // full cell must NOT be washed here: the model's conflict/highlight tints
  // and the selection color are alpha-blended, and a second panel fill over
  // the content area doubles them (the doubled band on nested rows).
  QStyleOptionViewItem bg = opt;
  bg.text.clear();
  bg.icon = QIcon();
  bg.features &= ~QStyleOptionViewItem::HasDisplay;
  bg.features &= ~QStyleOptionViewItem::HasCheckIndicator;
  bg.state &= ~QStyle::State_HasFocus;
  bg.rect.setWidth(std::min(num_w + shift + checkboxWidth, opt.rect.width()));
  style->drawControl(QStyle::CE_ItemViewItem, &bg, painter, widget);

  if (num_w > 0) {
    painter->save();
    painter->setFont(opt.font);
    const QPalette::ColorRole fg_role =
        (opt.state & QStyle::State_Selected) ? QPalette::HighlightedText
                                             : QPalette::Text;
    painter->setPen(opt.palette.color(fg_role));
    const QRect num_rect(opt.rect.left(), opt.rect.top(),
                         std::min(num_w, opt.rect.width()), opt.rect.height());
    painter->drawText(num_rect, Qt::AlignCenter, sep_number);
    painter->restore();
  }

  // Pass 2: the theme's native checkbox indicator, shifted right by the indent
  // gutter width. The checkbox moves WITH the name text so nested rows look
  // properly indented under their parent. PE_IndicatorCheckBox is the same
  // primitive a QCheckBox draws, and the rect is sized from the style's own
  // indicator metrics - never from a subElementRect probe, which several
  // themes (KDE especially) answer with a tiny/empty rect and which drew the
  // nested checkbox as a dot.
  if (checkboxWidth > 0) {
    QStyleOptionButton checkOpt;
    checkOpt.rect =
        check_indicator_rect(style, opt.rect, widget, num_w + indentShift);
    checkOpt.state       = opt.state & ~QStyle::State_HasFocus;
    checkOpt.palette     = opt.palette;
    checkOpt.direction   = opt.direction;
    checkOpt.fontMetrics = opt.fontMetrics;
    checkOpt.styleObject = opt.styleObject;
    // The indicator reads State_On/State_Off/State_NoChange from state, not
    // from checkState - initStyleOption only sets checkState.
    checkOpt.state &= ~(QStyle::State_On | QStyle::State_Off | QStyle::State_NoChange);
    if (opt.checkState == Qt::Checked)
      checkOpt.state |= QStyle::State_On;
    else if (opt.checkState == Qt::PartiallyChecked)
      checkOpt.state |= QStyle::State_NoChange;
    else
      checkOpt.state |= QStyle::State_Off;
    style->drawPrimitive(QStyle::PE_IndicatorCheckBox, &checkOpt, painter, widget);
  }

  // Pass 3: panel + text + icon shifted right past the shifted checkbox (right
  // edge stays put, so nothing bleeds into the next column). This pass paints
  // the background for the content area - pass 1 covered only the gutter, so
  // every pixel of the cell is washed exactly once. Checkbox suppressed -
  // Pass 2 already drew it at the shifted position.
  QStyleOptionViewItem content = opt;
  content.rect.setLeft(content.rect.left() + num_w + shift + checkboxWidth);
  if (content.rect.width() > 0) {
    content.features &= ~QStyleOptionViewItem::HasCheckIndicator;
    style->drawControl(QStyle::CE_ItemViewItem, &content, painter, widget);
  }

  // Pass 4: KDE-style tree connector lines in the indent gutter. Separators
  // are structural parents and never get connectors on their own rows; only
  // mod rows (non-separator children) get the visual nesting lines.
  const bool is_separator = index.data(is_separator_role_).toBool();
  if (!is_separator) {
    const int checkbox_left  = opt.rect.left() + indentShift;
    const int row_top        = opt.rect.top();
    const int row_bottom     = opt.rect.bottom();
    const int row_mid        = (row_top + row_bottom) / 2;
    const bool is_last_child = index.data(is_last_child_role_).toBool();

    const QPalette pal = widget ? widget->palette() : QApplication::palette();
    // ponytail: PlaceholderText is mid-gray on both light and dark themes;
    // QPalette::Mid is nearly invisible on dark backgrounds.
    painter->setPen(QPen(pal.color(QPalette::PlaceholderText), 1));

    for (int i = 0; i < depth; ++i) {
      const int x = opt.rect.left() + kIndentStep * i + kCenterOffset;
      if (i < depth - 1) {
        // Ancestor level: continuous vertical line through the row.
        painter->drawLine(x, row_top, x, row_bottom);
      } else {
        // Immediate parent level: horizontal from the vertical line
        // to the shifted checkbox (start of content area).
        if (is_last_child) {
          // L-connector: vertical from top to center, then horizontal.
          painter->drawLine(x, row_top, x, row_mid);
          painter->drawLine(x, row_mid, checkbox_left, row_mid);
        } else {
          // T-connector: vertical full height, horizontal at center.
          painter->drawLine(x, row_top, x, row_bottom);
          painter->drawLine(x, row_mid, checkbox_left, row_mid);
        }
      }
    }
  }
}

bool IndentDelegate::editorEvent(QEvent *event, QAbstractItemModel *model,
                                 const QStyleOptionViewItem &option,
                                 const QModelIndex &index) {
  const int depth = index.data(indent_depth_role_).toInt();
  if (depth <= 0)
    return QStyledItemDelegate::editorEvent(event, model, option, index);

  switch (event->type()) {
  case QEvent::MouseButtonPress:
  case QEvent::MouseButtonRelease:
  case QEvent::MouseButtonDblClick: {
    auto *me = static_cast<QMouseEvent *>(event);
    if (me->button() != Qt::LeftButton)
      return QStyledItemDelegate::editorEvent(event, model, option, index);

    // Mirror the paint-side rect exactly (shared helper), so the drawn
    // checkbox and the clickable area are the same rect by construction on
    // every theme. No subElementRect probe: several themes (KDE especially)
    // answer it with a tiny/empty rect, which drew the checkbox as a dot and
    // would miss clicks on it.
    const int indentShift = depth * kIndentStep;
    const QWidget *widget = option.widget;
    QStyle *style         = widget ? widget->style() : QApplication::style();
    const QRect checkRect =
        check_indicator_rect(style, option.rect, widget, indentShift);
    if (!checkRect.contains(me->position().toPoint()))
      return QStyledItemDelegate::editorEvent(event, model, option, index);

    // Same guards and toggle semantics as QStyledItemDelegate::editorEvent,
    // which is bypassed here: it would hit-test the UNSHIFTED rect through
    // the same fragile subElementRect probe.
    const Qt::ItemFlags flags = model->flags(index);
    const QVariant value      = index.data(Qt::CheckStateRole);
    if (!(flags & Qt::ItemIsUserCheckable) || !(option.state & QStyle::State_Enabled) ||
        !(flags & Qt::ItemIsEnabled) || !value.isValid())
      return QStyledItemDelegate::editorEvent(event, model, option, index);

    // Press/double-click on the checkbox: consumed, no toggle (the base
    // class does the same); only the release flips the state.
    if (event->type() != QEvent::MouseButtonRelease)
      return true;

    Qt::CheckState state = static_cast<Qt::CheckState>(value.toInt());
    if (flags & Qt::ItemIsUserTristate)
      state = static_cast<Qt::CheckState>((state + 1) % 3);
    else
      state = (state == Qt::Checked) ? Qt::Unchecked : Qt::Checked;
    return model->setData(index, state, Qt::CheckStateRole);
  }
  default:
    return QStyledItemDelegate::editorEvent(event, model, option, index);
  }
}

ModMarkingScrollBar::ModMarkingScrollBar(QTreeView *view)
    : QScrollBar(view), view_(view) {}

void ModMarkingScrollBar::set_model(QAbstractItemModel *model) {
  // Repaint the marks whenever row data/visibility changes.
  if (model) {
    connect(model, &QAbstractItemModel::dataChanged, this, [this]() {
      update();
    });
    connect(model, &QAbstractItemModel::layoutChanged, this, [this]() {
      update();
    });
  }
}

void ModMarkingScrollBar::paintEvent(QPaintEvent *event) {
  QScrollBar::paintEvent(event);

  if (!view_ || !view_->model())
    return;

  QStyleOptionSlider style_option;
  initStyleOption(&style_option);
  const QRect groove = style()->subControlRect(QStyle::CC_ScrollBar, &style_option,
                                               QStyle::SC_ScrollBarGroove, this);
  if (groove.height() <= 0)
    return;

  // Visible rows in model order (folded separator rows are hidden).
  QVector<int> visible_rows;
  const int row_count = view_->model()->rowCount();
  visible_rows.reserve(row_count);
  for (int r = 0; r < row_count; ++r) {
    if (!view_->isRowHidden(r, QModelIndex()))
      visible_rows.append(r);
  }
  if (visible_rows.isEmpty())
    return;

  const qreal scale = static_cast<qreal>(groove.height()) / visible_rows.size();
  const auto &settings = Settings::instance();
  const bool on_top    = settings.scrollbar_markers_on_top();
  const int thickness  = std::clamp(settings.scrollbar_marker_thickness(), 1, 8);
  const int width_mode = std::clamp(settings.scrollbar_marker_width_mode(), 0, 4);
  const qreal opacity  = std::clamp(settings.scrollbar_marker_opacity(), 15, 100) / 100.0;

  const QRect handle = style()->subControlRect(QStyle::CC_ScrollBar, &style_option,
                                               QStyle::SC_ScrollBarSlider, this);
  int mark_x = groove.left() + 3;
  int mark_w = std::max(1, groove.width() - 6);
  switch (width_mode) {
  case 1:  // Left edge
    mark_w = std::clamp(groove.width() / 3, 3, std::max(3, groove.width() - 2));
    mark_x = groove.left() + 1;
    break;
  case 2:  // Right edge
    mark_w = std::clamp(groove.width() / 3, 3, std::max(3, groove.width() - 2));
    mark_x = groove.right() - mark_w;
    break;
  case 3:  // Centered
    mark_w = std::clamp(groove.width() / 2, 4, std::max(4, groove.width() - 4));
    mark_x = groove.left() + (groove.width() - mark_w) / 2;
    break;
  case 4:  // MO2 handle width
    mark_x = groove.left() + 2;
    mark_w = std::max(1, handle.width() - 5);
    break;
  default:  // Full groove
    break;
  }

  // The model gates separator marks behind color_separator_scrollbar(); this
  // pass draws whatever valid marks it reports (separators and/or
  // plugin-selected highlights), so highlights are navigable in huge lists
  // even with separator coloring off.
  QPainter painter(this);
  painter.save();
  painter.setClipRect(groove);
  for (int i = 0; i < visible_rows.size(); ++i) {
    const QVariant color_variant =
        view_->model()->index(visible_rows[i], 0).data(ModList::kScrollMarkRole);
    if (!color_variant.canConvert<QColor>())
      continue;
    QColor color = color_variant.value<QColor>();
    if (!color.isValid())
      continue;
    if (opacity < 1.0)
      color.setAlphaF(color.alphaF() * opacity);
    const int y = groove.top() + static_cast<int>(i * scale);
    painter.fillRect(QRect(mark_x, y, mark_w, thickness), color);
  }
  painter.restore();

  if (!on_top) {
    QStyleOptionSlider slider_option = style_option;
    slider_option.subControls        = QStyle::SC_ScrollBarSlider;
    slider_option.activeSubControls =
        style_option.activeSubControls & QStyle::SC_ScrollBarSlider;
    style()->drawComplexControl(QStyle::CC_ScrollBar, &slider_option, &painter, this);
  }
}

ModView::ModView(QWidget *parent) : QTreeView(parent) {
  setWhatsThis(tr("This is a list of installed mods. Use the checkboxes to "
                  "activate/deactivate mods and drag & drop mods to change their "
                  "\"installation\" orders."));
  setRootIsDecorated(false);
  setIndentation(0);
  setAlternatingRowColors(true);
  setSelectionBehavior(QAbstractItemView::SelectRows);
  setSelectionMode(QAbstractItemView::ExtendedSelection);
  setDragDropMode(QAbstractItemView::InternalMove);
  setDefaultDropAction(Qt::MoveAction);
  setDragEnabled(true);
  setAcceptDrops(true);
  setDropIndicatorShown(true);
  // Double-click opens the Mod Info popup (see ModListController), never
  // rename: the default QTreeView triggers include DoubleClicked, which
  // would open the inline rename editor on the Name column after the modal
  // info dialog closes (QAbstractItemView::mouseDoubleClickEvent emits
  // doubleClicked first and only runs the edit trigger once the slot
  // returns, i.e. after dlg.exec() unwinds). Rename stays reachable via
  // EditKeyPressed (F2) and the context menu's "Rename Mod..." entry.
  setEditTriggers(QAbstractItemView::EditKeyPressed);
  setVerticalScrollBar(new ModMarkingScrollBar(this));
  apply_scrollbar_policy();
  // Conflicts + Flags columns: render stacked flag icons at native size (see
  // FlagsDelegate). MO2 splits these into COL_CONFLICTFLAGS (win/loss badge)
  // and COL_FLAGS (hidden/FOMOD/root-override badges); both come through the
  // same kFlagIconsRole, filtered per column by the model. No tooltips role
  // (second arg 0): mod rows keep the delegate's default helpEvent so
  // per-row descriptions still come from the item's tooltip.
  setItemDelegateForColumn(ModList::Conflicts,
                           new FlagsDelegate(ModList::kFlagIconsRole, 0, this));
  setItemDelegateForColumn(ModList::Flags,
                           new FlagsDelegate(ModList::kFlagIconsRole, 0, this));
  // Content column: icons + per-icon tooltips via the existing FlagsDelegate.
  setItemDelegateForColumn(ModList::Content,
                           new FlagsDelegate(ModList::kContentIconsRole,
                                             ModList::kContentTooltipsRole, this));
  // Source column: a mod can carry more than one badge (a Nexus download AND
  // a git upstream), and Qt renders exactly one DecorationRole icon per cell,
  // so the badges arrive as a QList under kSourceIconsRole and this delegate
  // paints them one at a time - the same mechanism as Conflicts/Flags.
  setItemDelegateForColumn(ModList::Source,
                           new FlagsDelegate(ModList::kSourceIconsRole, 0, this));
  // Name column: nesting indentation (shifts the name right under its parent,
  // purely visual). Depth 0 renders exactly like the default cell. Tree
  // connector lines are drawn in the indent gutter for depth > 0.
  setItemDelegateForColumn(
      ModList::Name,
      new IndentDelegate(ModList::kIndentDepthRole, ModList::kIsLastChildRole,
                         ModList::kIsSeparatorRole, ModList::kSeparatorNumberRole,
                         this));
}

void ModView::apply_scrollbar_policy() {
  setVerticalScrollBarPolicy(Settings::instance().color_separator_scrollbar()
                                 ? Qt::ScrollBarAlwaysOn
                                 : Qt::ScrollBarAsNeeded);
  if (auto *sb = verticalScrollBar())
    sb->update();
  if (viewport())
    viewport()->update();
}

void ModView::setModel(QAbstractItemModel *model) {
  QTreeView::setModel(model);
  if (auto *marking = qobject_cast<ModMarkingScrollBar *>(verticalScrollBar()))
    marking->set_model(model);
}

void ModView::setHeader(QHeaderView *header) {
  QTreeView::setHeader(header);
  if (!header)
    return;
  // Flag icons wrap based on the Conflicts/Flags column width (growing the
  // row), so the cached row heights must follow the section while the user
  // drags it.
  connect(header, &QHeaderView::sectionResized, this, [this](int logical, int, int) {
    if (logical == ModList::Conflicts || logical == ModList::Flags ||
        logical == ModList::Content)
      scheduleDelayedItemsLayout();
  });
}

void ModView::mouseDoubleClickEvent(QMouseEvent *event) {
  // MO2 parity (modlistview.cpp): Ctrl+Double-Click opens the OS file
  // explorer at the mod's folder. The controller resolves the folder and
  // opens it; the event is consumed so the plain double-click behavior
  // (Mod Info popup) does not also fire.
  if (event->modifiers() & Qt::ControlModifier) {
    const QModelIndex index = indexAt(event->pos());
    if (index.isValid()) {
      emit ctrl_double_clicked(index);
      return;
    }
  }
  QTreeView::mouseDoubleClickEvent(event);
}

void ModView::mouseReleaseEvent(QMouseEvent *event) {
  // Anti-bounce bookkeeping (Workspace-8fy): if this release toggles a
  // Name checkbox, note the time so the controller can swallow a
  // double-click landing within doubleClickInterval() (the second half of
  // a checkbox aim, not an open request). Comparing the check state
  // before/after keeps programmatic toggles (profile sync, bulk enable)
  // out of the guard - only real mouse toggles arm it.
  const QModelIndex idx = indexAt(event->pos());
  const bool watching = event->button() == Qt::LeftButton && idx.isValid() &&
                        idx.column() == ModList::Name;
  // Persistent copy: the toggle emits mod_list_changed, and the handlers
  // behind that signal are free to reshape the model, which would leave the
  // plain QModelIndex dangling (reading it after a reset is UB). A reset
  // instead just skips arming the guard - the conservative outcome.
  const QPersistentModelIndex watched_idx(watching ? idx : QModelIndex());
  const QVariant before = watching ? idx.data(Qt::CheckStateRole) : QVariant();
  QTreeView::mouseReleaseEvent(event);
  if (before.isValid() && watched_idx.isValid()) {
    const QVariant after = watched_idx.data(Qt::CheckStateRole);
    if (after.isValid() && after != before)
      bounce_guard_.arm();
  }
}

bool ModView::checkbox_toggle_recent() const {
  return bounce_guard_.recent();
}

void ModView::dragEnterEvent(QDragEnterEvent *event) {
  if (event->mimeData()->hasUrls()) {
    for (const auto &url : event->mimeData()->urls()) {
      if (!url.isLocalFile())
        continue;
      const auto path = url.toLocalFile();
      if (is_supported_archive(path) || is_under_overwrite(path)) {
        event->acceptProposedAction();
        return;
      }
    }
  }
  QTreeView::dragEnterEvent(event);
}

void ModView::dragMoveEvent(QDragMoveEvent *event) {
  // Settings > Mod List > "Auto-collapse separators on hover": while a drag is
  // in flight the separator band under the cursor opens so it can be aimed at,
  // and closes again as soon as the cursor leaves. The model ignores the call
  // when the setting is off.
  if (mod_list_) {
    const QModelIndex idx = indexAt(event->position().toPoint());
    int src_row = idx.row();
    if (auto *proxy = qobject_cast<QAbstractProxyModel *>(model()))
      src_row = proxy->mapToSource(idx).row();
    mod_list_->hover_expand_separator(src_row);
  }

  if (event->mimeData()->hasUrls()) {
    for (const auto &url : event->mimeData()->urls()) {
      if (!url.isLocalFile())
        continue;
      const auto path = url.toLocalFile();
      if (is_supported_archive(path) || is_under_overwrite(path)) {
        event->acceptProposedAction();
        return;
      }
    }
  }
  QTreeView::dragMoveEvent(event);
}

void ModView::dropEvent(QDropEvent *event) {
  if (event->mimeData()->hasUrls()) {
    QStringList archives;
    QStringList overwrite_paths;
    for (const auto &url : event->mimeData()->urls()) {
      if (!url.isLocalFile())
        continue;
      const auto path = url.toLocalFile();
      if (is_supported_archive(path))
        archives.append(path);
      else if (is_under_overwrite(path))
        overwrite_paths.append(path);
    }

    // Never acknowledge a source-side move for archives we only copy.
    if (!archives.isEmpty() && !event->possibleActions().testFlag(Qt::CopyAction)) {
      event->ignore();
      return;
    }
    if (!overwrite_paths.isEmpty()) {
      const QModelIndex idx = indexAt(event->position().toPoint());
      int row = idx.row();
      if (auto *proxy = qobject_cast<QAbstractProxyModel *>(model()))
        row = proxy->mapToSource(idx).row();
      if (row >= 0) {
        emit overwrite_files_dropped(overwrite_paths, row);
        if (!archives.isEmpty()) {
          event->setDropAction(Qt::CopyAction);
          event->accept();
          emit files_dropped(archives);
        } else {
          event->acceptProposedAction();
        }
        return;
      }
    }
    if (!archives.isEmpty()) {
      event->setDropAction(Qt::CopyAction);
      event->accept();
      emit files_dropped(archives);
      return;
    }
  }
  QTreeView::dropEvent(event);
}

void ModView::dragLeaveEvent(QDragLeaveEvent *event) {
  // The band opened by dragMoveEvent() closes the moment the drag leaves the
  // view, so a cancelled drag never leaves a separator expanded.
  if (mod_list_)
    mod_list_->hover_expand_separator(-1);
  QTreeView::dragLeaveEvent(event);
}

bool ModView::is_under_overwrite(const QString &path) const {
  if (!mod_list_)
    return false;
  const auto ow = mod_list_->overwrite_path();
  if (ow.isEmpty())
    return false;

  QFileInfo info(path);
  const auto canon = info.canonicalFilePath();
  const QFileInfo ow_info(ow);
  const auto ow_canon = ow_info.canonicalFilePath();
  if (canon.isEmpty() || ow_canon.isEmpty())
    return false;

  // Equal to or strictly inside the overwrite dir.
  return canon == ow_canon || canon.startsWith(ow_canon + QLatin1Char('/'));
}

}  // namespace ui
