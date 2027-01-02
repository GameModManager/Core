#include "ui/widgets/mod_list_model.h"
#include "ui/settings/settings.h"

#include "engine/source/git/git_info.h"
#include "engine/source/nexus/update_check.h"
#include "ui/theme/icon_manager.h"

#include <algorithm>

#include <QBrush>
#include <QColor>
#include <QCoreApplication>
#include <QDateTime>
#include <QDir>
#include <QFont>
#include <QIcon>
#include <QMimeData>
#include <QPixmap>
#include <QTreeView>

namespace ui {

// Epoch seconds -> "yyyy-MM-dd HH:mm:ss" for the Installation/Changed columns.
static QString format_epoch_ts(qint64 ts) {
  return QDateTime::fromSecsSinceEpoch(ts).toString("yyyy-MM-dd HH:mm:ss");
}

// MO2 ModInfoRegular::canBeUpdated (modinforegular.cpp:675-682) is "this mod
// carries a Nexus mod id", i.e. the source could be re-queried for a newer
// version. The source-agnostic form of the same question: a mod that records
// which site it came from AND an id on that site.
static bool can_be_updated(const ModEntry &mod) {
  return !mod.source_type.isEmpty() && !mod.source_id.isEmpty();
}

ModList::ModList(QObject *parent) : QAbstractTableModel(parent) {
  ensure_overwrite_present();
  ensure_merged_present();

  // Conflict-status icons resolve through IconManager so a theme or icon
  // pack can override them (the "mo2" pack ships MO2-style badges).
  auto &icons         = engine::IconManager::instance();
  overwrite_icon_     = icons.resolve_icon("conflict-overwrite");
  overwritten_icon_   = icons.resolve_icon("conflict-overwritten");
  mixed_icon_         = icons.resolve_icon("conflict-mixed");
  redundant_icon_     = icons.resolve_icon("conflict-redundant");
  hidden_icon_        = icons.resolve_icon("conflict-hidden");
  fomod_icon_         = icons.resolve_icon("save");
  root_override_icon_ = icons.resolve_icon("root-dir");
  invalid_icon_       = icons.resolve_icon("mod-invalid");
  empty_icon_         = icons.resolve_icon("plugin-dummy");
  // Mirror/backup badges (Workspace-0pi5): both keys are in ACTIVE_ICONS.txt
  // (merge resolves via the Fugue pack fallback, plugin-warning is bundled).
  mirror_icon_         = icons.resolve_icon("merge");
  mirror_missing_icon_ = icons.resolve_icon("plugin-warning");
  // A toggle whose on-disk write failed. Same key as the missing-source
  // warning on purpose: both mean "this row does not describe what the game
  // will see", and neither is a reason to raise a modal over the list.
  toggle_error_icon_ = icons.resolve_icon("plugin-warning");
  // Version-column badge for an available Nexus update. MO2 paints
  // :/MO/gui/update_available in the same column
  // (modlistversiondelegate.cpp:44); the same artwork ships in both bundled
  // packs under this key. It is deliberately NOT in ACTIVE_ICONS.txt - the
  // registry lives in the Resources submodule, which this change cannot
  // touch - so the key resolves through the base-pack tier instead.
  update_icon_ = icons.resolve_icon("update-available");
  // Vendor icons for the Source column (MO2 COL_GAME analogue): resolved
  // through the same vendor_icon_key() mapping the Source tab uses. "github",
  // "gitlab", "gitea" and "git" are git_icon_key() outputs - git's source_type
  // is always "git", so the platform only ever picks WHICH of these the badge
  // is.
  for (const char *key : {"nexusmods", "loverslab", "steam", "moddb", "github",
                          "gitlab", "gitea", "git"}) {
    QIcon icon = icons.resolve_icon(QString::fromLatin1(key));
    if (!icon.isNull())
      vendor_icons_[QString::fromLatin1(key)] = icon;
  }

  // Keep the fold-hidden cache honest across structural mutations that do not
  // route through apply_fold_state().
  const auto invalidate_tree = [this]() {
    fold_hidden_cache_dirty_ = true;
    parent_ids_dirty_ = true;
  };
  connect(this, &ModList::mod_list_changed, this, invalidate_tree);
  connect(this, &ModList::modelReset, this, invalidate_tree);
  connect(this, &ModList::rowsInserted, this, invalidate_tree);
  connect(this, &ModList::rowsRemoved, this, invalidate_tree);
  connect(this, &ModList::rowsMoved, this, invalidate_tree);
  connect(this, &ModList::layoutChanged, this, invalidate_tree);
}

int ModList::rowCount(const QModelIndex &parent) const {
  return parent.isValid() ? 0 : mods_.size();
}

int ModList::columnCount(const QModelIndex &parent) const {
  return parent.isValid() ? 0 : ColumnCount;
}

QVariant ModList::data(const QModelIndex &index, int role) const {
  if (!index.isValid() || index.row() >= mods_.size())
    return {};

  // ── Flag icons for the Conflicts/Flags columns ────────────────────────
  // MO2 keeps these as two columns: COL_CONFLICTFLAGS carries the win/loss
  // state badge (and a separator's +/-/± merge-state icon), COL_FLAGS the
  // hidden-files/FOMOD/root-override/invalid badges. Each is an individual
  // QIcon under kFlagIconsRole; the FlagsDelegate paints them one-by-one at
  // native size and wraps to extra lines (growing the row) when they exceed
  // the column width - never stacked into one icon.
  if (role == kFlagIconsRole &&
      (index.column() == Conflicts || index.column() == Flags)) {
    const auto &m = mods_[index.row()];
    QList<QIcon> icons;
    if (index.column() == Conflicts) {
      if (m.is_separator) {
        // Settings > Mod List > Collapsible Separators > "conflicts": the
        // aggregate of the band's own conflict state, off means the separator
        // row shows no icon even when its band has wins or losses.
        if (!Settings::instance().collapsible_separators_icons_conflicts())
          return QVariant::fromValue(icons);
        auto flag = compute_separator_flags(index.row());
        if (flag == "+")
          icons << overwrite_icon_;
        else if (flag == "-")
          icons << overwritten_icon_;
        else if (flag == QString("\u00B1"))
          icons << mixed_icon_;
        return QVariant::fromValue(icons);
      }
      if (m.redundant) {
        icons << redundant_icon_;
      } else if (m.conflict_wins > 0 && m.conflict_losses > 0) {
        icons << mixed_icon_;
      } else if (m.conflict_wins > 0) {
        icons << overwrite_icon_;
      } else if (m.conflict_losses > 0) {
        icons << overwritten_icon_;
      }
      return QVariant::fromValue(icons);
    }
    if (m.is_separator) {
      // Settings > Mod List > Collapsible Separators > "flags": a separator row
      // wears the union of its band's badges, so a folded band still says what
      // is inside it. The band's rows are the only rows that can hold these
      // badges, so a separator would otherwise show an empty Flags cell always.
      if (Settings::instance().collapsible_separators_icons_flags())
        band_flag_badges(index.row(), icons);
      return QVariant::fromValue(icons);
    }
    if (m.has_hidden_files)
      icons << hidden_icon_;
    if (m.is_empty)
      icons << empty_icon_;
    if (m.is_fomod)
      icons << fomod_icon_;
    if (m.root_override)
      icons << root_override_icon_;
    // Mirror/backup badges (Workspace-0pi5): merge while the source is
    // present (no behavior change), plugin-warning once it is gone.
    if (m.is_mirrored && !m.mirror_source_missing)
      icons << mirror_icon_;
    if (m.is_mirrored && m.mirror_source_missing)
      icons << mirror_missing_icon_;
    // The toggle could not be written to disk, so the row is describing a
    // state the game will not see. Only reachable for a game with its own
    // sentinel (see toggle_badge_reason); the reason is in the Flags tooltip.
    if (!m.toggle_error.isEmpty())
      icons << toggle_error_icon_;
    if (m.invalid_data || m.no_metadata)
      icons << invalid_icon_;
    return QVariant::fromValue(icons);
  }

  // Content column icons and parallel per-icon hover text (FlagsDelegate).
  if ((role == kContentIconsRole || role == kContentTooltipsRole) &&
      index.column() == Content) {
    QList<QIcon> icons;
    QStringList tips;
    content_icons_and_tips(index.row(), icons, tips);
    if (role == kContentIconsRole)
      return QVariant::fromValue(icons);
    return QVariant::fromValue(tips);
  }

  const auto &mod = mods_[index.row()];

  // --- Scroll mark color for the separator-marking scrollbar ---
  if (role == kScrollMarkRole) {
    if (mod.is_separator) {
      // Separator marks are gated by the "color separator scrollbar"
      // setting here (the scrollbar itself always draws marks); highlight
      // marks below are independent of it.
      if (!Settings::instance().color_separator_scrollbar())
        return {};
      QColor bg(mod.separator_color.isEmpty() ? "#888888" : mod.separator_color);
      return bg;
    }
    // Plugin-selected highlight (MO2 "mod contains selected file") - feeds
    // the scrollbar mark so highlights are navigable in huge mod lists.
    if (highlighted_mods_.contains(mod.id))
      return Settings::instance().modlist_contains_file();
    // Conflict partners of the selected mod(s): MO2 markerColor drives the
    // same colors in the row tint (BackgroundRole) and the scrollbar marks
    // (ModListViewMarkingScrollBar falls back to the model's mark role).
    if (const QColor cc = conflict_highlight_color(mod.id); cc.isValid())
      return cc;
    return {};
  }

  // Fold arrow column (pinned left of Name): separators always render when
  // their band has content (flat rule); with nesting enabled, mods with
  // children render too (their fold hides the subtree). Overwrite/MERGED and
  // game-native rows never render an arrow.
  if (role == Qt::DisplayRole && index.column() == Fold) {
    const bool nestable_mod =
        !mod.is_separator && !mod.is_overwrite && !mod.is_merged && !mod.is_game_native;
    if (mod.is_separator || (nesting_enabled_ && nestable_mod))
      return has_content(index.row())
                 ? (mod.folded ? QString("\u25B6") : QString("\u25BC"))
                 : QString();
    return QString();
  }

  // Nesting indentation depth for the Name column (IndentDelegate consumes
  // this to shift the text right). Always 0 while nesting is disabled, even
  // if parent_id links persist.
  if (role == kIndentDepthRole && index.column() == Name)
    return nesting_depth(index.row());

  // Whether this row is the last child of its parent (for tree connector
  // lines in IndentDelegate). False for top-level, pseudo-rows, and
  // separators. A separator boundary ends the visual subtree: a row below a
  // separator is never the same subtree as rows above it, even when stale
  // parent_id links say otherwise (nesting_depth() resets there too).
  if (role == kIsLastChildRole && index.column() == Name) {
    if (mod.parent_id.isEmpty() || mod.is_separator || mod.is_overwrite ||
        mod.is_merged || mod.is_game_native)
      return false;
    for (int i = index.row() + 1; i < mods_.size(); ++i) {
      if (mods_[i].is_separator)
        return true;
      if (mods_[i].parent_id == mod.parent_id)
        return false;
    }
    return true;
  }

  // Whether this row is a separator (connectors are not drawn on separator
  // rows - they are structural parents).
  if (role == kIsSeparatorRole && index.column() == Name)
    return mod.is_separator;

  // Automatic zero-padded separator number (0..N-1), padded to the digit width
  // of the highest separator index. Rendered in a dedicated left-edge slot so
  // centered separator names never shift or overlap it.
  if (role == kSeparatorNumberRole && index.column() == Name) {
    if (!mod.is_separator || !Settings::instance().auto_number_separators())
      return {};
    int ordinal = 0;
    int total   = 0;
    for (int i = 0; i < mods_.size(); ++i) {
      if (!mods_[i].is_separator)
        continue;
      if (i < index.row())
        ++ordinal;
      ++total;
    }
    int max_num = std::max(0, total - 1);
    int digits  = 1;
    while (max_num >= 10) {
      max_num /= 10;
      ++digits;
    }
    return QString::number(ordinal).rightJustified(digits, QLatin1Char('0'));
  }

  // --- Separator: colored background spans all columns ---
  if (mod.is_separator) {
    if (role == Qt::BackgroundRole) {
      // Conflict highlight takes precedence if this separator is referenced
      if (const QColor cc = conflict_highlight_color(mod.id); cc.isValid())
        return QBrush(cc);
      QColor bg(mod.separator_color.isEmpty() ? "#888888" : mod.separator_color);
      return QBrush(bg);
    }
    if (role == Qt::ToolTipRole) {
      // MO2 ModInfoSeparator::getDescription() on the Name cell and
      // getFlagText(FLAG_SEPARATOR) on the Flags cell. The other cells keep
      // the separator name, which is the only thing they hold.
      if (index.column() == Name)
        return tr("This is a Separator");
      if (index.column() == Flags)
        return tr("Separator");
      return mod.name;
    }
    if (role == Qt::ForegroundRole) {
      // Use conflict colors for the Flags column on separators.
      // Settings > Mod List > Collapsible Separators > "on separators": this is
      // the band-derived highlight, i.e. the row is marked because of the
      // conflicts among the mods it contains. Off leaves the separator with
      // the plain black/white contrast its own colour implies. The Conflicts
      // column icon for the same band is a separate key ("conflicts").
      if (index.column() == Flags &&
          Settings::instance().collapsible_separators_highlight_to()) {
        auto flag = compute_separator_flags(index.row());
        if (flag == "+")
          return QColor(80, 200, 80);
        if (flag == "-")
          return QColor(255, 80, 80);
        if (flag == QString("\u00B1"))
          return QColor(255, 180, 0);
      }
      QColor bg(mod.separator_color.isEmpty() ? "#888888" : mod.separator_color);
      int l =
          static_cast<int>(0.299 * bg.red() + 0.587 * bg.green() + 0.114 * bg.blue());
      return QBrush(l > 128 ? QColor(0, 0, 0) : QColor(255, 255, 255));
    }
    if (role == Qt::FontRole && (index.column() == Name || index.column() == Fold)) {
      QFont f;
      f.setBold(true);
      return f;
    }
    // The update badge on the Version cell. MO2 paints it with a dedicated
    // delegate; Qt's default item painting already lays a DecorationRole icon
    // out beside the cell text, so the same picture costs no delegate here.
    if (role == Qt::DisplayRole) {
      switch (index.column()) {
      case Name:
        return mod.name;
      case Version:
        return QString();
      case Flags:
        return QString();  // icons come via kFlagIconsRole
      case Content:
        return QString();  // icons come via kContentIconsRole
      case Priority:
        return QVariant();  // separators have a fixed priority
      }
    }
    // EditRole carries the raw separator name so name-based lookups keep
    // working (the fold arrow never enters the name in any role).
    if (role == Qt::EditRole && index.column() == Name)
      return mod.name;
    if (role == Qt::TextAlignmentRole) {
      // The Fold column is always centered (arrow pinned to the edge,
      // centered within its cell) regardless of the center-separators
      // setting.
      if (index.column() == Fold)
        return static_cast<int>(Qt::AlignCenter);
      // "Center text on separators" (Settings > Theme > Design, default
      // on) centers every separator cell; the Priority cell stays
      // centered regardless (MO2 parity).
      if (Settings::instance().center_separator_text())
        return static_cast<int>(Qt::AlignCenter);
      if (index.column() == Priority)
        return static_cast<int>(Qt::AlignCenter);
    }
    return {};
  }

  // --- Game-native: italic gray name with "Unmanaged: " prefix ---
  if (mod.is_game_native) {
    if (role == Qt::FontRole && index.column() == Name) {
      QFont f;
      f.setItalic(true);
      return f;
    }
    if (role == Qt::ForegroundRole && index.column() == Name) {
      return QColor(140, 140, 140);
    }
    if (role == Qt::DisplayRole && index.column() == Name) {
      return tr("Unmanaged: %1").arg(mod.name);
    }
  }

  // --- MO2 FLAG_INVALID: italic dark-gray name ("No valid game data") ---
  if (mod.invalid_data) {
    if (role == Qt::FontRole && index.column() == Name) {
      QFont f;
      f.setItalic(true);
      return f;
    }
    if (role == Qt::ForegroundRole && index.column() == Name) {
      return QColor(140, 140, 140);
    }
  }

  // --- Overwrite: italic gray name, centered text ---
  if (mod.is_overwrite) {
    if (role == Qt::TextAlignmentRole)
      return static_cast<int>(Qt::AlignCenter);
    if (role == Qt::FontRole && index.column() == Name) {
      QFont f;
      f.setItalic(true);
      return f;
    }
    if (role == Qt::ForegroundRole && index.column() == Name) {
      if (!overwrite_path_.isEmpty()) {
        QDir dir(overwrite_path_);
        if (dir.exists() && !dir.isEmpty())
          return QColor(220, 50, 50);  // red = has captured files
      }
      return QColor(160, 160, 160);  // gray = empty
    }
  }

  // --- MERGED: italic blue name ---
  if (mod.is_merged) {
    if (role == Qt::FontRole && index.column() == Name) {
      QFont f;
      f.setItalic(true);
      return f;
    }
    if (role == Qt::ForegroundRole && index.column() == Name) {
      return QColor(80, 180, 255);  // blue
    }
  }

  // --- Regular mod + Overwrite shared ---
  if (role == Qt::CheckStateRole && index.column() == Name) {
    if (mod.is_overwrite || mod.is_merged || mod.is_game_native)
      return {};  // never-disableable rows carry no checkbox (MO2 parity)
    return mod.enabled ? Qt::Checked : Qt::Unchecked;
  }
  if (role == Qt::DisplayRole || role == Qt::EditRole) {
    switch (index.column()) {
    case Name:
      return mod.name;
    case Conflicts:
      return QString();  // icon via kFlagIconsRole
    case Flags:
      return QString();  // icon via kFlagIconsRole
    case Content:
      return QString();  // icon via kContentIconsRole
    case Category:
      return mod.category;
    case Source:
      return QString();  // vendor icon via kSourceIconsRole
    case SourceId:
      return mod.source_id;
    case Version:
      // MO2 ModList::data (modlist.cpp:198-206): an empty version reads "?"
      // when the mod can still be updated, so "no version yet" is visibly
      // distinct from "no remote version to track". MO2's canBeUpdated is a
      // Nexus mod id (modinforegular.cpp:675-682); the source-agnostic
      // equivalent is a mod that came from a source we can re-query, i.e. a
      // non-empty source_type with a source id behind it. A mod with no
      // recorded version and no remote source has nothing to wait for, so the
      // cell stays empty. The Edit role keeps the raw value so an inline edit
      // never starts from a "?".
      if (mod.version.isEmpty() && role != Qt::EditRole && can_be_updated(mod))
        return QStringLiteral("?");
      return mod.version;
    case Installation:
      return mod.installation_ts > 0 ? format_epoch_ts(mod.installation_ts) : QString();
    case Changed:
      return mod.changed_ts > 0 ? format_epoch_ts(mod.changed_ts) : QString();
    case Priority:
      // MO2 ModList::data (modlist.cpp:207-210): a mod whose priority is
      // fixed returns an invalid QVariant, so the cell renders blank. The
      // number is not editable there (flags() below drops ItemIsEditable for
      // exactly these rows), so printing it only advertises a number the user
      // cannot change.
      if (mod.is_overwrite || mod.is_merged || mod.is_game_native)
        return QVariant();
      return mod.priority;
    }
  }
  // Vendor icons for the Source column (MO2 COL_GAME analogue): the badge of
  // the site the download came from (Nexus/LoversLab/Steam/ModDB). A mod can
  // also be a git working copy, in which case it wears a SECOND badge, and Qt
  // renders only one DecorationRole icon per cell - so the badges arrive as a
  // QList under kSourceIconsRole, which the FlagsDelegate paints one at a time,
  // the same mechanism Conflicts/Flags already use.
  //
  // This role is the cell's ONLY painter. The delegate's first act is
  // QStyledItemDelegate::paint, which draws whatever DecorationRole holds, so
  // answering both roles drew the vendor badge twice and left the git-only mod
  // with a cell the default painter had an opinion about. The Flags column
  // already answers no DecorationRole for the same reason.
  if (role == kSourceIconsRole && index.column() == Source && !mod.is_separator)
    return QVariant::fromValue(source_icons(mod));
  // Name cell (MO2 ModInfoRegular::getDescription). MO2's "description" is
  // not a text description: an invalid mod reports what it lacks, and a
  // valid one lists its categories - the same list the Category cell shows.
  // The scan flags invalid_data for a mod with no validated data and nothing
  // recognizable in the folder (no top-level esp/esm/esl - or bsa/ba2, which
  // MO2 also counts as a plugin here - and no known data subdirectory), so
  // MO2's sentence is true for every row that reaches this branch.
  if (role == Qt::ToolTipRole && index.column() == Name) {
    if (mod.invalid_data) {
      return tr("%1 contains no esp/esm/esl and no asset (textures, meshes, "
                "interface, ...) directory")
          .arg(mod.name);
    }
    return category_tooltip(mod);
  }
  // Category cell (MO2 ModList::data COL_CATEGORY).
  if (role == Qt::ToolTipRole && index.column() == Category)
    return category_tooltip(mod);
  // Conflicts cell. MO2 ModList::getConflictFlagText names the state
  // ("Overwrites loose files", "Overwritten loose files", "Loose files
  // Overwrites & Overwritten", "Redundant") and we add the count it drops:
  // the conflict engine counts colliding LOOSE FILES, so the number is
  // exact. The archive/loose-archive variants have no counterpart because no
  // archive is ever unpacked here. MO2's switch is exclusive, and a redundant
  // mod is beaten on every file it provides, so the order below is the order
  // the flags are pushed in.
  if (role == Qt::ToolTipRole && index.column() == Conflicts && !mod.is_separator &&
      (mod.conflict_wins > 0 || mod.conflict_losses > 0 || mod.redundant)) {
    if (mod.redundant)
      return tr("Redundant");
    // Wins are active ("Overwrites 3 loose files": this mod is the one
    // doing the overwriting) and losses passive ("2 loose files
    // overwritten": this mod's own files are the ones beaten), which is the
    // voice MO2's own two strings use. A mod that does both gets one line
    // per fact instead of MO2's single "Overwrites & Overwritten".
    QStringList lines;
    if (mod.conflict_wins > 0)
      lines << tr("Overwrites %1").arg(loose_files(mod.conflict_wins));
    if (mod.conflict_losses > 0)
      lines << tr("%1 overwritten").arg(loose_files(mod.conflict_losses));
    return lines.join("\n");
  }
  // Source tooltip: the download source name.
  if (role == Qt::ToolTipRole && index.column() == Source && !mod.source_type.isEmpty())
    return mod.source_type;
  // The update badge on the Version cell. MO2 paints it with a dedicated
  // delegate (ModListVersionDelegate::paint, modlistversiondelegate.cpp:44);
  // Qt's default item painting already lays a DecorationRole icon out beside
  // the cell text, so the same picture costs no delegate here.
  //
  // This has to sit on the NORMAL-row path, after the separator block's
  // `return {}`. Inside that block it answered only for separator rows, which
  // by definition never carry a Nexus verdict - so the badge could never be
  // seen on the rows that earn it.
  if (index.column() == Version && shows_update(mod)) {
    if (role == Qt::DecorationRole)
      return update_icon_;
    // MO2 does not stop at the icon. ModList::data answers two more roles for
    // COL_VERSION (modlist.cpp:327-370): Qt::FontRole returns
    // setWeight(QFont::Bold) when updateAvailable() || downgradeAvailable(),
    // and Qt::ForegroundRole returns QBrush(Qt::red) on the same predicate
    // (darkGreen once the mod is current, no brush at all when there is no
    // valid newest version). The icon does not replace either - it sits on top
    // of them in the same cell - so the badge alone was MO2's look replaced by
    // one of MO2's signals, which is exactly the substitution this must not
    // ship. Only the update branch is taken here: colouring every current
    // version darkGreen would repaint the whole column, and the report is about
    // the row that HAS an update.
    if (role == Qt::FontRole) {
      QFont font;
      font.setWeight(QFont::Bold);
      return font;
    }
    if (role == Qt::ForegroundRole)
      return QBrush(Qt::red);
  }
  // Version cell: MO2 has no tooltip here beyond the installed version, but
  // it does draw an update badge in this column (modlistversiondelegate.cpp
  // :44), so a mod with a newer file at its source says which one is waiting.
  if (role == Qt::ToolTipRole && index.column() == Version && shows_update(mod))
    return mod.newest_version.isEmpty()
               ? tr("An update is available")
               : tr("Newest version: %1").arg(mod.newest_version);
  if (role == Qt::ToolTipRole && index.column() == Flags &&
      (!mod.tags.isEmpty() || mod.is_fomod || mod.root_override || mod.invalid_data ||
       mod.no_metadata || mod.is_empty || mod.has_hidden_files || mod.is_mirrored ||
       !mod.toggle_error.isEmpty())) {
    QStringList lines;
    // MO2 flag texts, in ModInfo::getFlags() order. "Not endorsed yet",
    // "Mod is being tracked on the website" and the alternate-game warning
    // have no state behind them here and are not emitted.
    if (mod.has_hidden_files) {
      lines << tr("Contains hidden files");
    }
    // A mirrored mod carries a backup of its source (MO2 FLAG_BACKUP). A
    // mirror whose source is still there changes nothing on its own, so the
    // source-gone case adds the only extra line there is to add.
    if (mod.is_mirrored) {
      lines << tr("Backup");
    }
    if (mod.is_mirrored && mod.mirror_source_missing) {
      lines << tr("Source location for this mod is no longer on disk. Backup "
                  "files still on disk.");
    }
    if (mod.invalid_data) {
      lines << tr("No valid game data");
    }
    if (mod.no_metadata) {
      lines << tr("Not installed by the manager (no metadata file)");
    }
    if (mod.is_empty) {
      lines << tr("Empty mod: this mod contains no files");
    }
    if (mod.is_fomod) {
      lines << tr("FOMOD options saved");
    }
    if (mod.root_override) {
      lines << tr("Deploys to the game root directory");
    }
    // The on-disk write for the last toggle failed. The engine's reason is
    // reproduced verbatim (it names the sentinel, the path and what the OS
    // said), with the consequence stated first so the user does not have to
    // infer which of the two states is lying.
    if (!mod.toggle_error.isEmpty()) {
      lines << tr("This mod's enabled state is NOT what the game will see: %1")
                    .arg(mod.toggle_error);
    }
    for (const auto &tag : mod.tags)
      lines << tr("%1: %2").arg(tag.type.toUpper(), tag.message);
    return lines.join("\n");
  }
  if (role == Qt::ForegroundRole && index.column() == Flags) {
    if (!mod.tags.isEmpty()) {
      const auto &firstTag = mod.tags.first();
      if (firstTag.type == "deprecated" || firstTag.type == "incompatible" ||
          firstTag.type == "dirty") {
        return QColor(255, 80, 80);  // Red
      } else if (firstTag.type == "warning") {
        return QColor(255, 180, 0);  // Orange/Yellow
      } else if (firstTag.type == "note") {
        return QColor(80, 180, 255);  // Blue
      } else if (firstTag.type == "clean") {
        return QColor(80, 200, 80);  // Green
      }
    }
    if (mod.conflict_wins > 0 && mod.conflict_losses > 0)
      return QColor(255, 180, 0);  // Orange - mixed
    if (mod.conflict_wins > 0)
      return QColor(80, 200, 80);  // Green - wins
    if (mod.conflict_losses > 0)
      return QColor(255, 80, 80);  // Red - loses
    return QColor(160, 160, 160);  // Gray - no conflicts
  }
  // Centered text/icon columns (MO2 centers everything but Name/Version).
  // Fold is always centered (arrow cell); every other Fold cell is empty.
  if (role == Qt::TextAlignmentRole &&
      (index.column() == Fold || index.column() == Conflicts ||
       index.column() == Category || index.column() == SourceId ||
       index.column() == Installation || index.column() == Changed ||
       index.column() == Priority)) {
    return Qt::AlignCenter;
  }

  // Conflict highlight background (mod + overwrite)
  if (role == Qt::BackgroundRole && !mod.is_separator) {
    // Plugin-selected highlight takes precedence over conflict colors
    // (MO2's markerColor beats overwrite markers).
    if (highlighted_mods_.contains(mod.id))
      return QBrush(Settings::instance().modlist_contains_file());
    if (const QColor cc = conflict_highlight_color(mod.id); cc.isValid())
      return QBrush(cc);
  }

  // Subtle background tint for overwrite row (visual separator)
  if (role == Qt::BackgroundRole && mod.is_overwrite)
    return QBrush(QColor(80, 80, 80, 20));

  return {};
}

bool ModList::setData(const QModelIndex &index, const QVariant &value, int role) {
  if (!index.isValid() || index.row() >= mods_.size())
    return false;

  auto &m = mods_[index.row()];
  if (m.is_overwrite || m.is_merged || m.is_game_native)
    return false;

  if (role == Qt::CheckStateRole && index.column() == Name) {
    const bool enabled = value.toInt() == Qt::Checked;
    if (m.is_separator || m.enabled == enabled || (toggle_guard_ && !toggle_guard_()))
      return false;
    const QString id = m.id;
    m.enabled = enabled;
    emit dataChanged(index, index, {Qt::CheckStateRole});
    // A failed sentinel write restores the previous state synchronously.
    const int row = row_of(id);
    if (row < 0 || mods_[row].enabled != enabled)
      return false;
    emit mod_list_changed();
    return true;
  }

  // Inline rename (MO2 renameMod): the window handler does the disk rename
  // synchronously and updates the row; it reverts via dataChanged on failure.
  if (role == Qt::EditRole && index.column() == Name) {
    emit rename_requested(index.row(), value.toString().trimmed());
    return true;
  }

  // MO2 ModList::setData COL_PRIORITY (modlist.cpp:552-561): typing a number
  // in the Priority cell moves the mod to that priority. Renumbering keeps
  // priority == row index, but look the target row up by its stored priority
  // so the edit cannot land one row off if the two ever diverge. Out-of-range
  // and non-numeric input are refused, as MO2's value.toInt(&ok) guard does.
  if (role == Qt::EditRole && index.column() == Priority) {
    bool ok          = false;
    const int wanted = value.toInt(&ok);
    if (!ok || m.is_separator)
      return false;
    int target_row = -1;
    for (int i = 0; i < mods_.size(); ++i) {
      if (mods_[i].priority == wanted) {
        target_row = i;
        break;
      }
    }
    if (target_row < 0 || target_row == index.row())
      return target_row == index.row();
    move_mod(m.id, target_row);
    return true;
  }
  return false;
}

QString ModList::column_name(int column) {
  switch (column) {
  case Name:
    return QStringLiteral("Name");
  case Conflicts:
    return QStringLiteral("Conflicts");
  case Flags:
    return QStringLiteral("Flags");
  case Content:
    return QStringLiteral("Content");
  case Category:
    return QStringLiteral("Category");
  case Source:
    return QStringLiteral("Source");
  case SourceId:
    return QStringLiteral("Source ID");
  case Version:
    return QStringLiteral("Version");
  case Installation:
    return QStringLiteral("Installation");
  case Changed:
    return QStringLiteral("Changed");
  case Priority:
    return QStringLiteral("Priority");
  }
  return {};
}

QString ModList::loose_files(int count) {
  // "1 loose file" / "3 loose files". Qt's %n plural form only renders right
  // from a translated catalog entry, so the singular is spelled out instead.
  if (count == 1)
    return tr("1 loose file");
  return tr("%1 loose files").arg(count);
}

QString ModList::category_tooltip(const ModEntry &mod) {
  if (mod.category_names.isEmpty())
    return {};
  // MO2 writes the names in a <span style="white-space: nowrap;"><i>...
  // </font></span> wrapper; only the separator and the header are load-bearing
  // here, and plain text keeps the " , " spacing literal.
  return tr("Categories: ") + mod.category_names.join(QStringLiteral(" , "));
}

QStringList ModList::header_tooltips() {
  return {
      // Columns MO2 also has use its wording verbatim (modlist.cpp
      // ModList::getColumnToolTip). The four below have no MO2 counterpart and
      // keep text describing what this build actually shows. Source ID
      // deliberately does NOT take MO2's "as used on Nexus" - it is the id on
      // whichever site the mod came from, and saying Nexus would be wrong for
      // every non-Nexus mod.
      tr("Fold or unfold a separator (hides or shows its contents)"),
      tr("Name of your mods"),
      tr("Indicators of file conflicts between mods."),
      tr("Emblems to highlight things that might require attention."),
      tr("Depicts the content of the mod."),
      tr("Primary category of the mod."),
      tr("Site the mod was downloaded from"),
      tr("Mod/file ID on the source site"),
      tr("Version of the mod (if available)"),
      tr("Time this mod was installed"),
      tr("Last time the mod folder was modified"),
      tr("Installation priority of your mod. The higher, the more \"important\" "
         "it is and thus overwrites files from mods with lower priority."),
  };
}

QStringList ModList::default_hidden_column_names() {
  // MO2 hides Content, Nexus ID, Uploader, Source Game, Installation and
  // Notes on a fresh profile (modlistview.cpp:817-824). Of the ones we carry
  // that is Source ID and Installation, both below. Source and Changed are
  // ours and stay hidden as they always were. Category is deliberately NOT
  // here: MO2 shows it and we have the data for it.
  return {QStringLiteral("Content"), QStringLiteral("Source"),
          QStringLiteral("Source ID"), QStringLiteral("Installation"),
          QStringLiteral("Changed")};
}

QVariant ModList::headerData(int section, Qt::Orientation, int role) const {
  if (role != Qt::DisplayRole)
    return {};
  switch (section) {
  case Name:
    return tr("Name");
  case Conflicts:
    return tr("Conflicts");
  case Flags:
    return tr("Flags");
  case Content:
    return tr("Content");
  case Category:
    return tr("Category");
  case Source:
    return tr("Source");
  case SourceId:
    return tr("Source ID");
  case Version:
    return tr("Version");
  case Installation:
    return tr("Installation");
  case Changed:
    return tr("Changed");
  case Priority:
    return tr("Priority");
  }
  return {};
}

Qt::ItemFlags ModList::flags(const QModelIndex &index) const {
  auto f = QAbstractTableModel::flags(index);
  if (!index.isValid())
    return f | Qt::ItemIsDropEnabled;

  const auto &mod = mods_[index.row()];

  if (mod.is_separator) {
    f &= ~Qt::ItemIsUserCheckable;
    f |= Qt::ItemIsDragEnabled | Qt::ItemIsDropEnabled;
    if (index.column() == Name)
      f |= Qt::ItemIsEditable;
    return f;
  }

  if (index.column() == Name) {
    if (!mod.is_overwrite && !mod.is_merged && !mod.is_game_native) {
      f |= Qt::ItemIsUserCheckable;
      f |= Qt::ItemIsEditable;
    }
  }

  // MO2 ModList::flags (modlist.cpp:632-635): the Priority cell is editable
  // for any regular mod. Typing a number there is the direct route to a load
  // order - the same destination Send to Highest/Lowest Priority reaches, so
  // it takes the same guards: the pseudo rows (Overwrite, MERGED, the
  // game-native band) are not draggable and must not be repositioned here.
  if (index.column() == Priority && !mod.is_overwrite && !mod.is_merged &&
      !mod.is_game_native && !mod.is_separator)
    f |= Qt::ItemIsEditable;

  if (mod.is_overwrite || mod.is_merged || mod.is_game_native) {
    f &= ~(Qt::ItemIsDragEnabled | Qt::ItemIsDropEnabled);
  } else {
    f |= Qt::ItemIsDragEnabled | Qt::ItemIsDropEnabled;
  }
  return f;
}

Qt::DropActions ModList::supportedDropActions() const {
  return Qt::MoveAction;
}

Qt::DropActions ModList::supportedDragActions() const {
  return Qt::MoveAction;
}

QStringList ModList::mimeTypes() const {
  return {kModListMimeType};
}

QMimeData *ModList::mimeData(const QModelIndexList &indexes) const {
  auto *mime = new QMimeData;

  QList<int> rows;
  for (const auto &idx : indexes) {
    if (idx.isValid() && !rows.contains(idx.row())) {
      int r = idx.row();
      if (r < mods_.size() && !mods_[r].is_overwrite && !mods_[r].is_merged &&
          !mods_[r].is_game_native) {
        rows.append(r);
      }
    }
  }
  std::sort(rows.begin(), rows.end());

  QByteArray encoded;
  for (int i = 0; i < rows.size(); ++i) {
    if (i > 0)
      encoded += ',';
    encoded += QByteArray::number(rows[i]);
  }

  mime->setData(kModListMimeType, encoded);
  return mime;
}

bool ModList::dropMimeData(const QMimeData *data, Qt::DropAction action, int row,
                           int column, const QModelIndex &parent) {
  Q_UNUSED(column);

  // QTreeView passes parent=valid, row=-1 when dropping ON an item. Convert
  // to between-row semantics (like IsaacMM's FlatDropModel): an OnItem drop
  // lands just below the item (and, with nesting, may link to it).
  const bool on_item        = parent.isValid();
  const int drop_parent_row = on_item ? parent.row() : -1;
  if (on_item) {
    row = drop_parent_row + 1;
  } else if (row < 0) {
    // Drop onto empty viewport space (OnViewport): append at the end.
    // The Overwrite / game-native clamps below still apply.
    row = rowCount({});
  }

  if (action != Qt::MoveAction)
    return false;
  if (!data->hasFormat(kModListMimeType))
    return false;

  QByteArray encoded = data->data(kModListMimeType);
  QList<int> sourceRows;
  for (const auto &token : encoded.split(',')) {
    if (!token.isEmpty()) {
      bool ok = false;
      int r   = token.toInt(&ok);
      if (ok)
        sourceRows.append(r);
    }
  }

  if (sourceRows.isEmpty())
    return false;

  // Expand each valid source to its whole subtree (nesting ride-along):
  // dragging a parent mod/separator moves its children with it so the block
  // stays contiguous. Only when nesting is enabled - when the feature is off
  // the links are inert and drops behave exactly like the flat list.
  QVector<int> validSources;
  for (int r : sourceRows) {
    if (r < 0 || r >= mods_.size())
      continue;
    if (mods_[r].is_overwrite || mods_[r].is_merged || mods_[r].is_game_native)
      continue;
    if (validSources.contains(r))
      continue;
    validSources.append(r);
    if (nesting_enabled_) {
      for (int j = 0; j < mods_.size(); ++j)
        if (j != r && !validSources.contains(j) && is_descendant_of(j, mods_[r].id))
          validSources.append(j);
    }
  }
  if (validSources.isEmpty())
    return false;
  std::sort(validSources.begin(), validSources.end());

  bool all_separators = true;
  for (int r : validSources) {
    if (!mods_[r].is_separator) {
      all_separators = false;
      break;
    }
  }

  // Nest link decision: an on-item drop nests the dragged top-level rows
  // (a single row OR a multi-row selection, each possibly carrying its whole
  // subtree) under the target when they are all the same kind as it
  // (mod->mod, separator->separator). A mixed mod+separator drag never nests
  // - it stays a flat move. The target must be nestable (not
  // Overwrite/MERGED/game-native) and must not be part of the dragged block
  // or a descendant of it (cycle guard).
  QString new_parent_id;
  if (on_item && nesting_enabled_ && drop_parent_row >= 0 &&
      drop_parent_row < mods_.size() && !validSources.isEmpty()) {
    const auto &tgt = mods_[drop_parent_row];
    const bool tgt_nestable =
        !tgt.is_overwrite && !tgt.is_merged && !tgt.is_game_native;
    if (tgt_nestable) {
      // Top-level sources of the drag: dragged rows that are not
      // themselves descendants of another dragged row (their subtrees
      // ride along and keep their internal parent links).
      QVector<int> topSources;
      for (int r : sourceRows) {
        if (r < 0 || r >= mods_.size())
          continue;
        if (mods_[r].is_overwrite || mods_[r].is_merged || mods_[r].is_game_native)
          continue;
        bool inside = false;
        for (int o : sourceRows) {
          if (o != r && o >= 0 && o < mods_.size() &&
              is_descendant_of(r, mods_[o].id)) {
            inside = true;
            break;
          }
        }
        if (!inside)
          topSources.append(r);
      }
      bool all_same_kind = !topSources.isEmpty();
      for (int r : topSources) {
        if (mods_[r].is_separator != tgt.is_separator) {
          all_same_kind = false;
          break;
        }
      }
      // Cycle guard: the target may be a dragged row or a descendant of
      // a dragged row (a parent can never nest under its own child).
      bool target_in_block = false;
      for (int r : validSources) {
        if (r == drop_parent_row || is_descendant_of(drop_parent_row, mods_[r].id)) {
          target_in_block = true;
          break;
        }
      }
      if (all_same_kind && !target_in_block)
        new_parent_id = tgt.id;
    }
  }

  // A nest-drop appends to the parent's subtree instead of landing directly
  // below the parent: the new child goes AFTER the last current descendant,
  // so repeated drops keep natural (not reversed) child order. With no
  // children yet this is exactly the old "just below parent" position. In
  // pre-removal coordinates; the removal-adjustment below shifts it for
  // sources that were part of the subtree.
  //
  // For a separator target the append position extends past its fold band:
  // mods following a nested separator are NOT parent-linked (nesting is
  // same-kind only - mods never link under separators), but the separator
  // visually owns them via its fold scope (rows below until the next
  // non-descendant separator or Overwrite, same scope as compute_fold_hidden
  // and has_content). Inserting a new child between the separator and its
  // band mods would hand those mods to the new child's fold - the "new
  // separator steals the bottom separator's mods" bug.
  if (!new_parent_id.isEmpty()) {
    int last_desc   = drop_parent_row;
    const auto &tgt = mods_[drop_parent_row];
    if (tgt.is_separator) {
      for (int j = drop_parent_row + 1; j < mods_.size(); ++j) {
        if (mods_[j].is_overwrite || mods_[j].is_merged)
          break;
        if (mods_[j].is_separator && !is_descendant_of(j, new_parent_id))
          break;
        last_desc = j;
      }
    } else {
      for (int j = 0; j < mods_.size(); ++j)
        if (j != drop_parent_row && is_descendant_of(j, new_parent_id))
          last_desc = std::max(last_desc, j);
    }
    row = last_desc + 1;
  }

  QList<ModEntry> toMove;
  for (int r : validSources) {
    toMove.append(mods_[r]);
  }

  // Remove source rows (reverse order to keep indices valid)
  for (int i = validSources.size() - 1; i >= 0; --i) {
    beginRemoveRows({}, validSources[i], validSources[i]);
    mods_.removeAt(validSources[i]);
    endRemoveRows();
  }

  // Adjust target row: each source row before the target shifts it down
  int targetRow = row;
  for (int src : validSources) {
    if (src < targetRow)
      targetRow--;
  }
  if (targetRow < 0)
    targetRow = 0;
  if (targetRow > mods_.size())
    targetRow = mods_.size();

  // Prevent dropping onto or past the pinned Overwrite/MERGED block. The
  // block sits at the dominant end: bottom normally, top for reversed games.
  int ow_row = overwrite_row();
  int mg_row = merged_row();
  if (pinned_at_top()) {
    int pin_end = (mg_row >= 0) ? mg_row : ow_row;
    if (pin_end >= 0 && targetRow <= pin_end)
      targetRow = pin_end + 1;  // drop below the pinned block
  } else {
    if (ow_row >= 0 && targetRow > ow_row)
      targetRow = ow_row;
    if (mg_row >= 0 && targetRow > mg_row)
      targetRow = mg_row;
  }

  // Game-native (unmanaged) mods stay on top. Only a separator may enter
  // the band region (so its fold can hide the native mods); an in-band
  // separator drop snaps to just above the band to keep it contiguous. Any
  // non-separator in the drag forces the whole drop below the band.
  if (all_separators) {
    int nb_first = native_band_first();
    int nb_last  = native_band_last();
    if (nb_first >= 0 && targetRow > nb_first && targetRow <= nb_last)
      targetRow = nb_first;
  } else {
    int nb_last = native_band_last();
    if (nb_last >= 0 && targetRow <= nb_last)
      targetRow = nb_last + 1;
  }

  // Stamp the new parent link on every top-level source of the drag (a
  // single row, or each row of a multi-row selection). Rows whose parent is
  // inside the moved block keep their existing parent_id - the subtree
  // block rides along as one unit.
  if (!new_parent_id.isEmpty()) {
    QSet<QString> moved_ids;
    for (const auto &e : toMove)
      moved_ids.insert(e.id);
    for (auto &e : toMove) {
      if (e.parent_id.isEmpty() || !moved_ids.contains(e.parent_id))
        e.parent_id = new_parent_id;
    }
  } else if (!on_item) {
    // Genuine between-row drop.  Parenting is ONLY granted by:
    //   1) dropping ON a parent (handled above), or
    //   2) dropping between a parent separator and its first child.
    // Reordering within the same parent's band preserves the link.
    // Everything else unparents.
    QSet<QString> moved_ids;
    for (const auto &e : toMove)
      moved_ids.insert(e.id);

    // Probe the row above the drop position.
    // If it's a parent (separator or item whose child follows below),
    // the dropped mod nests under it.  If it's a non-parent item and
    // the dragged mod shares its parent, the link is preserved.
    // Everything else unparents.
    // Same-kind only (mod->mod, separator->separator): a mod dropped below
    // a separator stays top-level in the band - it never parent-links under
    // the separator (sanitize_parent_links() treats those as invalid).
    QString above_parent_id;     // non-empty if row above is a parent
    QString above_child_parent;  // non-empty if row above is a non-parent child
    bool above_is_separator = false;
    if (targetRow > 0 && targetRow <= mods_.size()) {
      const auto &above = mods_[targetRow - 1];
      if (!moved_ids.contains(above.id)) {
        if (above.is_separator) {
          above_parent_id    = above.id;
          above_is_separator = true;
        } else if (targetRow < mods_.size() &&
                   !moved_ids.contains(mods_[targetRow].id) &&
                   mods_[targetRow].parent_id == above.id) {
          // Row above has its child immediately below -> it's a parent
          above_parent_id = above.id;
        } else if (!above.parent_id.isEmpty()) {
          // Row above is a non-parent child; remember its parent for
          // same-parent reorder detection.
          above_child_parent = above.parent_id;
        }
      }
    }

    for (auto &e : toMove) {
      if (moved_ids.contains(e.parent_id))
        continue;  // internal subtree link - keep as-is
      if (!above_parent_id.isEmpty() && e.is_separator == above_is_separator) {
        // Between a parent and its child -> nest under that parent
        e.parent_id = above_parent_id;
      } else if (!above_child_parent.isEmpty() && above_child_parent == e.parent_id) {
        // Reordering within same parent's band -> preserve
      } else {
        e.parent_id.clear();
      }
    }
  } else {
    // ON-item drop where nesting was rejected (mixed drag, cycle guard,
    // non-nestable target).  Preserve existing parent links for internal
    // subtree entries; clear external ones for a flat move.
    QSet<QString> moved_ids;
    for (const auto &e : toMove)
      moved_ids.insert(e.id);
    for (auto &e : toMove) {
      if (!e.parent_id.isEmpty() && !moved_ids.contains(e.parent_id))
        e.parent_id.clear();
    }
  }

  for (int i = 0; i < toMove.size(); ++i) {
    beginInsertRows({}, targetRow + i, targetRow + i);
    mods_.insert(targetRow + i, toMove[i]);
    endInsertRows();
  }

  renumber_priorities();
  emit mod_list_changed();
  return true;
}

bool ModList::moveRows(const QModelIndex &srcParent, int srcRow, int count,
                       const QModelIndex &dstParent, int dstRow) {
  if (srcParent.isValid() || dstParent.isValid())
    return false;
  if (srcRow < 0 || srcRow + count > mods_.size())
    return false;
  if (dstRow < 0 || dstRow > mods_.size())
    return false;
  if (count != 1)
    return false;

  if (mods_[srcRow].is_overwrite || mods_[srcRow].is_merged ||
      mods_[srcRow].is_game_native)
    return false;

  int dest = dstRow > srcRow ? dstRow - 1 : dstRow;
  // Prevent moving onto or past the pinned Overwrite/MERGED block. The block
  // sits at the dominant end: bottom normally, top for reversed games.
  int ow_row = overwrite_row();
  int mg_row = merged_row();
  if (pinned_at_top()) {
    int pin_end = (mg_row >= 0) ? mg_row : ow_row;
    if (pin_end >= 0 && dest <= pin_end)
      dest = pin_end + 1;
  } else {
    if (ow_row >= 0 && dest >= ow_row)
      dest = ow_row - 1;
    if (mg_row >= 0 && dest >= mg_row)
      dest = mg_row - 1;
  }
  // Game-native (unmanaged) mods stay on top. Only a separator may enter
  // the band region (so its fold can hide the native mods); an in-band
  // separator move snaps to just above the band to keep it contiguous.
  // dest is in post-removal coordinates, so the band bounds shift up by one
  // when the moved row sat at or above the band.
  int nb_first = native_band_first();
  int nb_last  = native_band_last();
  if (srcRow <= nb_first) {
    nb_first -= 1;
    nb_last -= 1;
  }
  if (mods_[srcRow].is_separator) {
    if (nb_first >= 0 && dest > nb_first && dest <= nb_last)
      dest = nb_first;
  } else if (nb_last >= 0 && dest <= nb_last) {
    dest = nb_last + 1;
  }
  if (dest < 0)
    dest = 0;
  // The clamps above can pull dest back onto srcRow (a no-op move); report
  // it as such - Qt's movePersistentIndexes crashes on a self-move.
  if (dest == srcRow)
    return false;

  beginMoveRows(srcParent, srcRow, srcRow, srcParent, dest + (dest >= srcRow ? 1 : 0));
  auto item = mods_.takeAt(srcRow);
  mods_.insert(dest, std::move(item));
  endMoveRows();

  renumber_priorities();
  emit mod_list_changed();
  return true;
}

void ModList::add_mod(const QString &id, const QString &name, const QString &version,
                      int priority, bool is_game_native, qint64 install_ts,
                      qint64 changed_ts) {
  int insert_pos = mods_.size();
  // A new mod with no persisted priority takes the HIGHEST priority number,
  // which is the bottom of the user band. Under normal order the pinned
  // MERGED/Overwrite block sits at the bottom too, so the bottom of the user
  // band is just above it. Under conflict-reversed order (Isaac) the pinned
  // block sits at the TOP, so the bottom of the user band is the last row -
  // the plain append position, which is where insert_pos already starts.
  // Game-native mods and explicit-priority adds append at the end;
  // load_order() is the final arbiter of display order.
  if (!is_game_native && priority < 0 && !pinned_at_top()) {
    int mg_row = merged_row();
    int ow_row = overwrite_row();
    if (mg_row >= 0)
      insert_pos = mg_row;
    else if (ow_row >= 0)
      insert_pos = ow_row;
  }
  beginInsertRows({}, insert_pos, insert_pos);
  ModEntry entry;
  entry.id              = id;
  entry.name            = name;
  entry.version         = version;
  entry.enabled         = true;
  entry.priority        = priority >= 0 ? priority : insert_pos;
  entry.is_game_native  = is_game_native;
  entry.installation_ts = install_ts;
  entry.changed_ts      = changed_ts;
  mods_.insert(insert_pos, entry);
  row_index_.insert(id, insert_pos);
  endInsertRows();
  if (priority < 0) {
    renumber_priorities();
    // The fresh mod's priority field equals its row index, so the renumber
    // pass above won't flag it - but there is no persisted priority on disk
    // yet. Mark it dirty so sync_priorities() writes meta.ini and the order
    // survives restarts (MO2 bottom-of-band rule).
    dirty_priority_ids_.insert(id);
  }
  emit mod_list_changed();
}

void ModList::add_separator(const QString &id, const QString &name,
                            const QString &color) {
  int insert_pos = mods_.size();
  beginInsertRows({}, insert_pos, insert_pos);
  ModEntry entry;
  entry.id              = id;
  entry.name            = name;
  entry.separator_color = color;
  entry.is_separator    = true;
  entry.enabled         = true;
  mods_.insert(insert_pos, entry);
  row_index_.insert(id, insert_pos);
  endInsertRows();
  renumber_priorities();
  emit mod_list_changed();
}

void ModList::rename_mod_in_place(int row, const QString &new_id,
                                  const QString &new_name) {
  if (row < 0 || row >= mods_.size())
    return;
  if (mods_[row].is_overwrite || mods_[row].is_merged)
    return;
  const QString old_id = mods_[row].id;
  mods_[row].id        = new_id;
  mods_[row].name      = new_name;
  // Children that pointed at the old id follow the rename: nesting links are
  // id-based, so the persisted sidecar parent_id stays valid after a rename
  // (sync_mod_ui_state rewrites the children's sidecars on mod_list_changed).
  for (auto &m : mods_) {
    if (m.parent_id == old_id)
      m.parent_id = new_id;
  }
  emit dataChanged(index(row, Name), index(row, Version),
                   {Qt::DisplayRole, Qt::EditRole});
  emit mod_list_changed();
}

void ModList::set_mod_color(const QString &id, const QColor &color) {
  for (int i = 0; i < mods_.size(); ++i) {
    if (mods_[i].id == id) {
      mods_[i].separator_color =
          color.isValid() ? color.name(QColor::HexArgb) : QString();
      emit dataChanged(index(i, Name), index(i, Priority));
      emit mod_list_changed();
      return;
    }
  }
}

void ModList::clear_mod_color(const QString &id) {
  set_mod_color(id, QColor());
}

void ModList::remove_mod(const QString &id) {
  if (id == kOverwriteModId || id == kMergedModId)
    return;

  for (int i = 0; i < mods_.size(); ++i) {
    if (mods_[i].id == id && !mods_[i].is_overwrite && !mods_[i].is_merged &&
        !mods_[i].is_game_native) {
      // Detach the subtree instead of cascade-deleting: children of the
      // removed row go back to top-level so no orphaned indentation is
      // left behind (save_order would otherwise persist a dangling link).
      bool detached = false;
      for (auto &m : mods_) {
        if (m.parent_id == id) {
          m.parent_id.clear();
          detached = true;
        }
      }
      beginRemoveRows({}, i, i);
      mods_.removeAt(i);
      endRemoveRows();
      renumber_priorities();
      if (detached) {
        apply_fold_state();
        if (!mods_.isEmpty())
          emit dataChanged(index(0, Fold), index(mods_.size() - 1, Name),
                           {Qt::DisplayRole, kIndentDepthRole});
      }
      emit mod_list_changed();
      return;
    }
  }
}

void ModList::remove_all_mods() {
  row_index_.clear();
  // Remove everything except Overwrite (including game-native mods)
  bool changed = false;
  for (int i = mods_.size() - 1; i >= 0; --i) {
    if (!mods_[i].is_overwrite && !mods_[i].is_merged) {
      beginRemoveRows({}, i, i);
      mods_.removeAt(i);
      endRemoveRows();
      changed = true;
    }
  }
  if (changed) {
    renumber_priorities();
    emit mod_list_changed();
  }
}

void ModList::step_priorities(const QStringList &ids, int step) {
  if (ids.isEmpty() || (step != -1 && step != 1))
    return;
  const QSet<QString> selected(ids.cbegin(), ids.cend());
  const auto movable = [](const ModEntry &m) {
    return !m.is_separator && !m.is_overwrite && !m.is_merged && !m.is_game_native;
  };
  // Include children of selected parents exactly once, in source order.
  QSet<QString> moving;
  for (const auto &m : mods_) {
    if (!movable(m))
      continue;
    if (selected.contains(m.id) || (nesting_enabled_ && moving.contains(m.parent_id)))
      moving.insert(m.id);
  }

  // Visit the leading edge first. A blocked run stays put, and disjoint
  // runs cannot overtake one another or cross a separator or pinned row.
  bool changed = false;
  const int count = rowCount();
  for (int i = step < 0 ? 0 : count - 1; i >= 0 && i < count; i -= step) {
    if (!moving.contains(mods_[i].id))
      continue;
    const int next = i + step;
    if (next < 0 || next >= count || !movable(mods_[next]) ||
        moving.contains(mods_[next].id))
      continue;
    int first = i, last = i;
    while (first > 0 && moving.contains(mods_[first - 1].id))
      --first;
    while (last + 1 < count && moving.contains(mods_[last + 1].id))
      ++last;
    i = step < 0 ? last : first;
    int dest = next;
    if (nesting_enabled_) {
      // Swap with a whole neighboring sibling subtree, never split it.
      const QString parent = mods_[first].parent_id;
      if (step < 0) {
        while (dest > 0 && !mods_[dest].parent_id.isEmpty() &&
               mods_[dest].parent_id != parent && movable(mods_[dest - 1]) &&
               !moving.contains(mods_[dest - 1].id))
          --dest;
      } else {
        while (dest + 1 < count && movable(mods_[dest + 1]) &&
               !moving.contains(mods_[dest + 1].id) &&
               is_descendant_of(dest + 1, mods_[next].id))
          ++dest;
      }
      if (mods_[step < 0 ? dest : next].parent_id != parent)
        continue;
    }
    const int before = step < 0 ? dest : dest + 1;
    if (!beginMoveRows({}, first, last, {}, before))
      continue;
    auto base = mods_.begin();
    if (step < 0)
      std::rotate(base + before, base + first, base + last + 1);
    else
      std::rotate(base + first, base + last + 1, base + before);
    endMoveRows();
    changed = true;
  }
  if (changed) {
    renumber_priorities();
    emit mod_list_changed();
  }
}

void ModList::move_mod(const QString &id, int new_row) {
  int src = -1;
  for (int i = 0; i < mods_.size(); ++i) {
    if (mods_[i].id == id) {
      src = i;
      break;
    }
  }
  if (src < 0 || src == new_row)
    return;
  if (mods_[src].is_game_native || mods_[src].is_merged || mods_[src].is_overwrite)
    return;

  // Subtree ride-along: with nesting on, the move block is the row plus all
  // its descendants (current order), so a priority-arrow/keyboard move keeps
  // the visual tree intact - same block semantics as dropMimeData. With the
  // feature off (or a childless row) this degrades to the flat single-row
  // move below.
  QVector<int> block;
  block.append(src);
  if (nesting_enabled_) {
    for (int i = 0; i < mods_.size(); ++i)
      if (i != src && !block.contains(i) && is_descendant_of(i, mods_[src].id))
        block.append(i);
    std::sort(block.begin(), block.end());
  }

  if (block.size() == 1) {
    int ow_row = overwrite_row();
    int mg_row = merged_row();
    // Clamp to just within the user band on the pinned block's side - after
    // takeAt(src) the block shifts left by 1. Bottom-pinned (normal): mods
    // stay above Overwrite/MERGED. Top-pinned (reversed, Isaac): mods stay
    // below the block, which itself sits at rows 0..n.
    if (pinned_at_top()) {
      int pin_end = (mg_row >= 0) ? mg_row : ow_row;
      if (pin_end >= 0 && new_row <= pin_end)
        new_row = pin_end + 1;
    } else {
      if (mg_row >= 0 && new_row >= mg_row)
        new_row = mg_row - 1;
      if (ow_row >= 0 && new_row >= ow_row)
        new_row = ow_row - 1;
    }
    // Game-native (unmanaged) mods stay on top. Only a separator may enter
    // the band region (so its fold can hide the native mods); an in-band
    // separator move snaps to just above the band to keep it contiguous.
    // new_row is in post-removal coordinates, so the band bounds shift up by
    // one when the moved row sat at or above the band.
    int nb_first = native_band_first();
    int nb_last  = native_band_last();
    if (src <= nb_first) {
      nb_first -= 1;
      nb_last -= 1;
    }
    if (mods_[src].is_separator) {
      if (nb_first >= 0 && new_row > nb_first && new_row <= nb_last)
        new_row = nb_first;
    } else if (nb_last >= 0 && new_row <= nb_last) {
      new_row = nb_last + 1;
    }
    if (new_row < 0)
      new_row = 0;
    // The clamps above can pull new_row back onto src (a no-op move); report
    // it as such - Qt's movePersistentIndexes crashes on a self-move.
    if (new_row == src)
      return;

    beginMoveRows({}, src, src, {}, new_row + (new_row >= src ? 1 : 0));
    auto item = mods_.takeAt(src);
    // Context-aware parent resolution: rules match dropMimeData. Same-kind
    // only: a mod moved below a separator stays top-level in the band, and a
    // separator moved below a mod never links under it.
    {
      QString above_parent_id;
      QString above_child_parent;
      bool above_is_separator = false;
      if (new_row > 0 && new_row <= mods_.size()) {
        const auto &above = mods_[new_row - 1];
        if (above.is_separator) {
          above_parent_id    = above.id;
          above_is_separator = true;
        } else if (new_row < mods_.size() && mods_[new_row].parent_id == above.id) {
          above_parent_id = above.id;
        } else if (!above.parent_id.isEmpty()) {
          above_child_parent = above.parent_id;
        }
      }
      if (!above_parent_id.isEmpty() && item.is_separator == above_is_separator) {
        item.parent_id = above_parent_id;
      } else if (!above_child_parent.isEmpty() &&
                 above_child_parent == item.parent_id) {
        // Reordering within same parent's band -> preserve
      } else {
        item.parent_id.clear();
      }
    }
    mods_.insert(new_row, std::move(item));
    endMoveRows();

    renumber_priorities();
    emit mod_list_changed();
    return;
  }

  // Multi-row subtree: extract the whole block, then reinsert it contiguously
  // at the target. new_row is a pre-removal "insert before this row" position
  // (same convention as dropMimeData's row), converted post-removal below.
  // Unrelated rows interleaved inside the subtree keep their relative order
  // and close up around the block.
  QList<ModEntry> blockEntries;
  for (int r : block)
    blockEntries.append(mods_[r]);
  for (int i = block.size() - 1; i >= 0; --i) {
    beginRemoveRows({}, block[i], block[i]);
    mods_.removeAt(block[i]);
    endRemoveRows();
  }
  // Adjust target row: each removed block row before the target shifts it down.
  int targetRow = new_row;
  for (int r : block) {
    if (r < targetRow)
      targetRow--;
  }
  if (targetRow < 0)
    targetRow = 0;
  if (targetRow > mods_.size())
    targetRow = mods_.size();
  // Bounds are post-removal. The old src index may now be past the end.
  for (const int pin : {overwrite_row(), merged_row()}) {
    if (pin >= 0)
      targetRow = pinned_at_top() ? std::max(targetRow, pin + 1)
                                  : std::min(targetRow, pin);
  }
  if (blockEntries.front().is_separator) {
    int nb_first = native_band_first();
    int nb_last  = native_band_last();
    if (nb_first >= 0 && targetRow > nb_first && targetRow <= nb_last)
      targetRow = nb_first;
  } else {
    int nb_last = native_band_last();
    if (nb_last >= 0 && targetRow <= nb_last)
      targetRow = nb_last + 1;
  }
  // Determine the correct parent for block entries from context: look at the
  // row above the insertion point to figure out which nesting level they
  // should belong to. Internal subtree links (parent_id pointing to another
  // entry in the moved block) are preserved.
  QSet<QString> block_ids;
  for (const auto &e : blockEntries)
    block_ids.insert(e.id);

  // Context-aware parent resolution for the block.  Rules match dropMimeData.
  // Same-kind only: entries never adopt a cross-kind parent from context.
  QString above_parent_id;
  QString above_child_parent;
  bool above_is_separator = false;
  if (targetRow > 0 && targetRow <= mods_.size()) {
    const auto &above = mods_[targetRow - 1];
    if (!block_ids.contains(above.id)) {
      if (above.is_separator) {
        above_parent_id    = above.id;
        above_is_separator = true;
      } else if (targetRow < mods_.size() && !block_ids.contains(mods_[targetRow].id) &&
                 mods_[targetRow].parent_id == above.id) {
        above_parent_id = above.id;
      } else if (!above.parent_id.isEmpty()) {
        above_child_parent = above.parent_id;
      }
    }
  }

  for (auto &e : blockEntries) {
    if (block_ids.contains(e.parent_id))
      continue;  // internal subtree link - keep as-is
    if (!above_parent_id.isEmpty() && e.is_separator == above_is_separator) {
      e.parent_id = above_parent_id;
    } else if (!above_child_parent.isEmpty() && above_child_parent == e.parent_id) {
      // Reordering within same parent -> preserve
    } else {
      e.parent_id.clear();
    }
  }

  for (int i = 0; i < blockEntries.size(); ++i) {
    beginInsertRows({}, targetRow + i, targetRow + i);
    mods_.insert(targetRow + i, blockEntries[i]);
    endInsertRows();
  }

  renumber_priorities();
  emit mod_list_changed();
}

void ModList::toggle_mod(const QString &id) {
  for (int i = 0; i < mods_.size(); ++i) {
    if (mods_[i].id == id) {
      mods_[i].enabled = !mods_[i].enabled;
      emit dataChanged(index(i, Name), index(i, Name), {Qt::CheckStateRole});
      emit mod_list_changed();
      return;
    }
  }
}

void ModList::set_mods_enabled(
    const QStringList &ids, bool enabled,
    const std::function<void(const QStringList &, bool)> &sync) {
  QStringList changed;
  int first = rowCount(), last = -1;
  for (const auto &id : ids) {
    const int row = row_of(id);
    if (row < 0)
      continue;
    auto &m = mods_[row];
    if (m.is_overwrite || m.is_merged || m.is_game_native || m.is_separator ||
        m.enabled == enabled)
      continue;
    m.enabled = enabled;
    changed.append(id);
    first = std::min(first, row);
    last = std::max(last, row);
  }
  if (changed.isEmpty())
    return;
  if (sync)
    sync(changed, enabled);
  // All roles refresh the span without triggering the single-checkbox
  // CheckStateRole handler a second time for the first row.
  emit dataChanged(index(first, Name), index(last, Name));
  emit mod_list_changed();
}

void ModList::set_mod_enabled(const QString &id, bool enabled) {
  const int i = row_of(id);
  if (i < 0)
    return;
  auto &m = mods_[i];
  if (m.is_overwrite || m.is_merged || m.is_game_native || m.is_separator ||
      m.enabled == enabled)
    return;
  m.enabled = enabled;
  emit dataChanged(index(i, Name), index(i, Name), {Qt::CheckStateRole});
  emit mod_list_changed();
}

void ModList::apply_conflict_summary(const QVector<ConflictSummary> &by_row) {
  if (by_row.size() != mods_.size())
    return;
  int first = rowCount(), last = -1;
  for (int i = 0; i < mods_.size(); ++i) {
    const auto &next = by_row.at(i);
    auto &mod = mods_[i];
    if (mod.conflict_wins == next.wins && mod.conflict_losses == next.losses &&
        mod.redundant == next.redundant)
      continue;
    mod.conflict_wins = next.wins;
    mod.conflict_losses = next.losses;
    mod.redundant = next.redundant;
    first = std::min(first, i);
    last = i;
  }
  if (last >= 0)
    emit dataChanged(index(first, Conflicts), index(last, Flags),
                     {Qt::SizeHintRole, kFlagIconsRole, Qt::ToolTipRole, Qt::DisplayRole});
}

void ModList::set_conflict_stats(const QString &id, int wins, int losses) {
  for (int i = 0; i < mods_.size(); ++i) {
    if (mods_[i].id == id) {
      mods_[i].conflict_wins   = wins;
      mods_[i].conflict_losses = losses;
      emit dataChanged(index(i, Flags), index(i, Flags),
                       {Qt::SizeHintRole, kFlagIconsRole, Qt::ToolTipRole});
      return;
    }
  }
}

void ModList::set_conflict_redundant(const QString &id, bool redundant) {
  for (int i = 0; i < mods_.size(); ++i) {
    if (mods_[i].id == id && mods_[i].redundant != redundant) {
      mods_[i].redundant = redundant;
      emit dataChanged(index(i, Flags), index(i, Flags),
                       {Qt::SizeHintRole, kFlagIconsRole});
      return;
    }
  }
}

void ModList::set_hidden_files(const QString &id, bool has_hidden) {
  const int i = row_of(id);
  if (i >= 0 && mods_[i].has_hidden_files != has_hidden) {
    mods_[i].has_hidden_files = has_hidden;
    emit dataChanged(index(i, Flags), index(i, Flags),
                     {Qt::SizeHintRole, kFlagIconsRole});
  }
}

void ModList::set_empty(const QString &id, bool on) {
  const int i = row_of(id);
  if (i >= 0 && mods_[i].is_empty != on) {
    mods_[i].is_empty = on;
    emit dataChanged(index(i, Flags), index(i, Flags),
                     {Qt::SizeHintRole, kFlagIconsRole});
  }
}

void ModList::set_version(const QString &id, const QString &version) {
  for (int i = 0; i < mods_.size(); ++i) {
    if (mods_[i].id == id && mods_[i].version != version) {
      mods_[i].version = version;
      // The update badge rides on the version column (modlistversiondelegate),
      // so both roles have to be re-read.
      emit dataChanged(index(i, Version), index(i, Version),
                       {Qt::DisplayRole, Qt::ToolTipRole});
      return;
    }
  }
}

void ModList::set_fomod(const QString &id, bool on) {
  const int i = row_of(id);
  if (i >= 0 && mods_[i].is_fomod != on) {
    mods_[i].is_fomod = on;
    emit dataChanged(index(i, Flags), index(i, Flags),
                     {Qt::SizeHintRole, kFlagIconsRole, Qt::ToolTipRole});
  }
}

void ModList::set_root_override(const QString &id, bool on) {
  const int i = row_of(id);
  if (i >= 0 && mods_[i].root_override != on) {
    mods_[i].root_override = on;
    emit dataChanged(index(i, Flags), index(i, Flags),
                     {Qt::SizeHintRole, kFlagIconsRole, Qt::ToolTipRole});
  }
}

void ModList::set_invalid_data(const QString &id, bool on) {
  const int i = row_of(id);
  if (i >= 0 && mods_[i].invalid_data != on) {
    mods_[i].invalid_data = on;
    // Name styling (italic gray) + Flags icon/tooltip both change.
    emit dataChanged(index(i, Name), index(i, Flags),
                     {Qt::FontRole, Qt::ForegroundRole, Qt::SizeHintRole,
                      kFlagIconsRole, Qt::ToolTipRole});
  }
}

void ModList::set_no_metadata(const QString &id, bool on) {
  const int i = row_of(id);
  if (i >= 0 && mods_[i].no_metadata != on) {
    mods_[i].no_metadata = on;
    emit dataChanged(index(i, Flags), index(i, Flags),
                     {Qt::SizeHintRole, kFlagIconsRole, Qt::ToolTipRole});
  }
}

void ModList::set_content_dir(const QString &id, const QString &dir) {
  const int i = row_of(id);
  if (i >= 0)
    mods_[i].content_dir = dir;
}

void ModList::set_mirror_info(const QString &id, bool mirrored, bool source_missing,
                              const QString &source_path) {
  const int i = row_of(id);
  if (i >= 0) {
    auto &m = mods_[i];
    if (m.is_mirrored == mirrored && m.mirror_source_missing == source_missing &&
        m.mirror_source_path == source_path)
      return;
    m.is_mirrored           = mirrored;
    m.mirror_source_missing = source_missing;
    m.mirror_source_path    = source_path;
    emit dataChanged(index(i, Flags), index(i, Flags),
                     {Qt::SizeHintRole, kFlagIconsRole, Qt::ToolTipRole});
  }
}

QString toggle_badge_reason(bool game_native, const std::string &reason) {
  return game_native ? QString::fromStdString(reason) : QString();
}

int conflict_send_target(const ConflictPairs &pairs,
                         const std::function<int(const QString &)> &row_of,
                         bool first) {
  // First conflict = the mod this one wins against with the LOWEST priority;
  // last conflict = the mod that wins against this one with the HIGHEST. A
  // partner the model does not list (row_of returns -1) cannot be the target,
  // so it is skipped rather than treated as row -1 and winning the min.
  const auto &partners = first ? pairs.wins_against : pairs.loses_to;
  int target           = -1;
  for (const auto &id : partners) {
    const int row = row_of(id);
    if (row < 0)
      continue;
    if (target < 0)
      target = row;
    else if (first)
      target = std::min(target, row);
    else
      target = std::max(target, row);
  }
  return target;
}

void ModList::set_toggle_error(const QString &id, const QString &reason) {
  for (int i = 0; i < mods_.size(); ++i) {
    if (mods_[i].id == id) {
      if (mods_[i].toggle_error == reason)
        return;
      mods_[i].toggle_error = reason;
      emit dataChanged(index(i, Flags), index(i, Flags),
                       {Qt::SizeHintRole, kFlagIconsRole, Qt::ToolTipRole});
      return;
    }
  }
}

void ModList::set_tags(const QString &id, const QVector<ModTag> &tags) {
  for (int i = 0; i < mods_.size(); ++i) {
    if (mods_[i].id == id) {
      mods_[i].tags = tags;
      emit dataChanged(index(i, Flags), index(i, Flags),
                       {Qt::SizeHintRole, kFlagIconsRole, Qt::ToolTipRole});
      return;
    }
  }
}

void ModList::set_source_info(const QString &id, const QString &source_type,
                              const QString &source_id, const QString &page_url) {
  for (int i = 0; i < mods_.size(); ++i) {
    if (mods_[i].id == id) {
      if (mods_[i].source_type != source_type || mods_[i].source_id != source_id ||
          mods_[i].source_page_url != page_url) {
        mods_[i].source_type     = source_type;
        mods_[i].source_id       = source_id;
        mods_[i].source_page_url = page_url;
        // Source badges + Source ID text + tooltip all derive from this.
        // kSourceIconsRole is the role the Source cell is painted from, so a
        // changed download source must repaint it.
        emit dataChanged(index(i, Source), index(i, SourceId),
                         {Qt::DisplayRole, kSourceIconsRole, Qt::ToolTipRole});
      }
      return;
    }
  }
}

void ModList::set_git_info(const QString &id, bool is_git, const QString &remote_url) {
  for (int i = 0; i < mods_.size(); ++i) {
    if (mods_[i].id == id) {
      if (mods_[i].is_git == is_git && mods_[i].git_remote_url == remote_url)
        return;
      mods_[i].is_git         = is_git;
      mods_[i].git_remote_url = remote_url;
      // Only the Source column derives from these; Source ID and the tooltip
      // describe the download source and stay untouched.
      emit dataChanged(index(i, Source), index(i, Source), {kSourceIconsRole});
      return;
    }
  }
}

void ModList::set_update_state(const QString &id, bool available, const QString &newest,
                               const QString &ignored) {
  for (int i = 0; i < mods_.size(); ++i) {
    if (mods_[i].id != id)
      continue;
    if (mods_[i].update_available == available &&
        mods_[i].newest_version == newest && mods_[i].ignored_version == ignored)
      return;
    mods_[i].update_available = available;
    mods_[i].newest_version         = newest;
    mods_[i].ignored_version        = ignored;
    // The Version cell wears the badge (DecorationRole), goes bold red
    // (FontRole / ForegroundRole) and names the newest version in its tooltip,
    // so every role it answers has to repaint when the verdict flips - clearing
    // the flag has to take the red and the bold with it, not just the icon.
    emit dataChanged(index(i, Version), index(i, Version),
                     {Qt::DisplayRole, Qt::DecorationRole, Qt::ToolTipRole,
                      Qt::FontRole, Qt::ForegroundRole});
    return;
  }
}

bool ModList::shows_update(const ModEntry &mod) const {
  // The engine owns the ignore rule: it records the version the user turned
  // away from and suppresses only while the newest version is STILL that one.
  return engine::Source::Nexus::UpdateCheck::update_visible(
      mod.update_available, mod.newest_version.toStdString(),
      mod.ignored_version.toStdString());
}

void ModList::set_category(const QString &id, const QString &category) {
  for (int i = 0; i < mods_.size(); ++i) {
    if (mods_[i].id == id && mods_[i].category != category) {
      mods_[i].category = category;
      emit dataChanged(index(i, Category), index(i, Category));
      return;
    }
  }
}

void ModList::set_category_names(const QString &id, const QStringList &names) {
  for (int i = 0; i < mods_.size(); ++i) {
    if (mods_[i].id == id && mods_[i].category_names != names) {
      mods_[i].category_names = names;
      // The list is cell-tooltip text on Name and Category only; the cell
      // text the column shows is untouched.
      emit dataChanged(index(i, Name), index(i, Category), {Qt::ToolTipRole});
      return;
    }
  }
}

void ModList::set_category_ids(const QString &id, const QVector<int> &ids) {
  for (int i = 0; i < mods_.size(); ++i) {
    if (mods_[i].id == id && mods_[i].category_ids != ids) {
      mods_[i].category_ids = ids;
      emit dataChanged(index(i, Category), index(i, Category));
      return;
    }
  }
}

void ModList::set_timestamps(const QString &id, qint64 install_ts, qint64 changed_ts) {
  for (int i = 0; i < mods_.size(); ++i) {
    if (mods_[i].id == id &&
        (mods_[i].installation_ts != install_ts || mods_[i].changed_ts != changed_ts)) {
      mods_[i].installation_ts = install_ts;
      mods_[i].changed_ts      = changed_ts;
      emit dataChanged(index(i, Installation), index(i, Changed));
      return;
    }
  }
}

void ModList::set_separator_id(const QString &id, const QString &separator_id) {
  const int row = row_of(id);
  if (row >= 0)
    mods_[row].separator_id = separator_id;
}

int ModList::separator_band_end(int sep_row) const {
  if (sep_row < 0 || sep_row >= mods_.size() || !mods_[sep_row].is_separator)
    return mods_.size();
  int end = sep_row + 1;
  while (end < mods_.size() && !mods_[end].is_separator && !mods_[end].is_overwrite &&
         !mods_[end].is_merged)
    ++end;
  return end;
}

void ModList::move_to_separator(const QString &mod_id, const QString &sep_id) {
  int src     = -1;
  int sep_row = -1;
  for (int i = 0; i < mods_.size(); ++i) {
    if (mods_[i].id == mod_id)
      src = i;
    if (mods_[i].is_separator && mods_[i].id == sep_id)
      sep_row = i;
  }
  if (src < 0 || sep_row < 0)
    return;
  if (mods_[src].is_separator || mods_[src].is_overwrite || mods_[src].is_merged ||
      mods_[src].is_game_native)
    return;
  mods_[src].separator_id = sep_id;
  // LAST slot inside the band: insert just before the band-ender. move_mod()
  // takes post-removal coordinates for a single row but pre-removal
  // "insert before" coordinates for a subtree block, so aim each convention.
  const int end  = separator_band_end(sep_row);
  bool has_child = false;
  if (nesting_enabled_) {
    for (int i = 0; i < mods_.size(); ++i) {
      if (i != src && is_descendant_of(i, mods_[src].id)) {
        has_child = true;
        break;
      }
    }
  }
  int new_row;
  if (has_child) {
    new_row = end;
  } else {
    new_row             = end - (src < end ? 1 : 0);
    const int sep_prime = sep_row - (src < sep_row ? 1 : 0);
    if (new_row <= sep_prime)
      new_row = sep_prime + 1;
  }
  move_mod(mod_id, new_row);
}

void ModList::set_priority(const QString &id, int priority) {
  const int row = row_of(id);
  if (row >= 0 && mods_[row].priority != priority) {
    mods_[row].priority = priority;
    emit dataChanged(index(row, Priority), index(row, Priority));
  }
}

void ModList::renumber_priorities() {
  int first = -1, last = -1;
  for (int i = 0; i < mods_.size(); ++i) {
    if (mods_[i].priority != i) {
      mods_[i].priority = i;
      // The persisted priority for this row now lags its row index;
      // sync_priorities() will write meta.ini for exactly these rows.
      dirty_priority_ids_.insert(mods_[i].id);
      if (first < 0)
        first = i;
      last = i;
    }
  }
  // One signal for the changed span: a bottom-to-top move renumbers every
  // row in between, and a signal per row made each view/proxy re-evaluate
  // N times.
  if (first >= 0)
    emit dataChanged(index(first, Priority), index(last, Priority));
  // Structural changes (add/remove/move) can flip a separator's "has
  // content" band and therefore its arrow; the affected separator rows are
  // not repainted by the row insert/remove/move alone, so refresh the whole
  // Fold column.
  if (!mods_.isEmpty())
    emit dataChanged(index(0, Fold), index(mods_.size() - 1, Fold), {Qt::DisplayRole});
}

QStringList ModList::enabled_mod_ids() const {
  QStringList ids;
  for (const auto &m : mods_) {
    if (m.enabled && !m.is_separator && !m.is_overwrite && !m.is_merged)
      ids.append(m.id);
  }
  return ids;
}

int ModList::priority_of(const QString &id) const {
  for (int i = 0; i < mods_.size(); ++i) {
    if (mods_[i].id == id)
      return i;
  }
  return -1;
}

int ModList::overwrite_row() const {
  for (int i = 0; i < mods_.size(); ++i) {
    if (mods_[i].is_overwrite)
      return i;
  }
  return -1;
}

bool ModList::is_overwrite(int row) const {
  return row >= 0 && row < mods_.size() && mods_[row].is_overwrite;
}

void ModList::set_folded(int row, bool folded) {
  if (row < 0 || row >= mods_.size())
    return;
  const auto &m = mods_[row];
  if (m.is_overwrite || m.is_merged || m.is_game_native)
    return;
  // No nesting gate here: the flag is preserved-but-inert when the feature is
  // off (no arrow renders, has_content() is false, Pass B does not hide), so
  // the load-time restore path works regardless of the gate. The interaction
  // gate lives in the fold-click handler's has_content() guard.
  if (m.folded == folded)
    return;
  mods_[row].folded = folded;
  // Repaint both the Fold cell (glyph flips \u25BC <-> \u25B6) and the Name
  // cell it used to prefix.
  emit dataChanged(index(row, Fold), index(row, Name), {Qt::DisplayRole});
  apply_fold_state();
  // Persist the fold: the MainWindow mod_list_changed handler saves the
  // manager sidecar's [GameModManager] folded key. Without this a
  // fold/unfold never reached the disk and the state reset on every
  // reopen/relaunch.
  emit mod_list_changed();
}

void ModList::set_all_separators_folded(bool folded) {
  bool changed = false;
  for (int i = 0; i < mods_.size(); ++i) {
    if (!mods_[i].is_separator)
      continue;
    if (mods_[i].folded == folded)
      continue;  // already in target state
    mods_[i].folded = folded;
    emit dataChanged(index(i, Fold), index(i, Name), {Qt::DisplayRole});
    changed = true;
  }
  if (!changed)
    return;
  apply_fold_state();       // ONE repaint
  emit mod_list_changed();  // ONE persistence write
}

void ModList::set_all_separators_folded_except(bool folded, int except_row) {
  bool changed = false;
  for (int i = 0; i < mods_.size(); ++i) {
    if (!mods_[i].is_separator || i == except_row)
      continue;
    if (mods_[i].folded == folded)
      continue;  // already in target state
    mods_[i].folded = folded;
    emit dataChanged(index(i, Fold), index(i, Name), {Qt::DisplayRole});
    changed = true;
  }
  if (!changed)
    return;
  apply_fold_state();       // ONE repaint
  emit mod_list_changed();  // ONE persistence write
}

void ModList::hover_expand_separator(int row) {
  QString open;
  if (Settings::instance().auto_collapse_on_hover() && row >= 0 && row < mods_.size() &&
      mods_[row].is_separator)
    open = mods_[row].id;
  if (open == hover_expanded_separator_)
    return;
  hover_expanded_separator_ = open;
  // No mod_list_changed() emit: the persisted `folded` flag is untouched, so a
  // hover must never reach the separator's meta.ini.
  const QVector<bool> before_fold = fold_hidden_cache_;
  apply_fold_state();
  // Gate the full-range repaint on an actual fold-visibility change so mid-drag
  // hover churn does not trigger a redundant re-sort/repaint.
  if (before_fold != fold_hidden_cache_ && !open.isEmpty())
    emit dataChanged(index(0, Fold), index(mods_.size() - 1, Name), {Qt::DisplayRole});
}

void ModList::set_nesting_enabled(bool on) {
  if (nesting_enabled_ == on)
    return;
  nesting_enabled_ = on;
  // Links are preserved-but-inert when off; toggling re-derives indentation
  // and arrows. A full-column refresh covers both directions.
  apply_fold_state();
  emit dataChanged(index(0, Fold), index(mods_.size() - 1, Name),
                   {Qt::DisplayRole, kIndentDepthRole});
}

int ModList::row_of(const QString &id) const {
  auto it = row_index_.constFind(id);
  if (it != row_index_.constEnd()) {
    const int r = it.value();
    if (r >= 0 && r < mods_.size() && mods_[r].id == id)
      return r;
  }
  // Miss or stale entry: rebuild once, then answer from the fresh map.
  row_index_.clear();
  row_index_.reserve(mods_.size());
  for (int i = 0; i < mods_.size(); ++i)
    row_index_.insert(mods_[i].id, i);
  it = row_index_.constFind(id);
  return it == row_index_.constEnd() ? -1 : it.value();
}

bool ModList::is_descendant_of(int row, const QString &ancestor_id) const {
  if (row < 0 || row >= mods_.size())
    return false;
  if (ancestor_id.isEmpty())
    return false;
  // Walk the parent_id chain up; a cycle or a missing id terminates the walk
  // (a dangling link can never make a row a descendant of anyone).
  QString cur = mods_[row].parent_id;
  for (int hops = 0; hops <= mods_.size(); ++hops) {
    if (cur == ancestor_id)
      return true;
    if (cur.isEmpty())
      return false;
    const int idx = row_of(cur);
    if (idx < 0)
      return false;
    cur = mods_[idx].parent_id;
  }
  return false;  // cycle guard
}

int ModList::nesting_depth(int row) const {
  if (!nesting_enabled_)
    return 0;
  if (row < 0 || row >= mods_.size())
    return 0;
  // A separator boundary RESETS the indent level: a row is never visually
  // nested under an ancestor from another band (or from above the separator
  // that owns its band), even when a stale parent_id link says otherwise.
  // Cross-kind hops (mod under a separator id or vice versa) are invalid
  // links (see sanitize_parent_links) and end the chain too.
  QString cur = mods_[row].parent_id;
  int cur_row = row;
  int depth   = 0;
  for (int hops = 0; hops <= mods_.size(); ++hops) {
    if (cur.isEmpty())
      return depth;
    const int idx = row_of(cur);
    if (idx < 0)
      return depth;  // dangling link: not nested under anyone
    if (mods_[idx].is_separator != mods_[cur_row].is_separator)
      return depth;  // cross-kind link: invalid, ends the chain
    const int lo = idx < cur_row ? idx : cur_row;
    const int hi = idx < cur_row ? cur_row : idx;
    for (int i = lo + 1; i < hi; ++i) {
      if (!mods_[i].is_separator)
        continue;
      // A nested separator inside the SAME subtree is not a boundary: the
      // hop's parent owns it (it descends from the parent) or sits inside
      // its scope (the parent descends from it) - e.g. stacked children of
      // one separator parent. Anything else ends the chain here.
      if (is_descendant_of(i, mods_[idx].id))
        continue;
      if (is_descendant_of(idx, mods_[i].id))
        continue;
      return depth;  // separator boundary: indent resets here
    }
    ++depth;
    cur_row = idx;
    cur     = mods_[idx].parent_id;
  }
  return depth;
}

bool ModList::has_content(int row) const {
  if (row < 0 || row >= mods_.size())
    return false;
  const auto &m = mods_[row];
  if (m.is_overwrite || m.is_merged)
    return false;
  // Legacy flat rule (also the non-nesting behavior): only separators fold,
  // and only when the row directly below is a hideable non-separator.
  if (!nesting_enabled_) {
    if (!m.is_separator)
      return false;
    for (int i = row + 1; i < mods_.size(); ++i) {
      if (mods_[i].is_separator || mods_[i].is_overwrite)
        return false;
      return true;
    }
    return false;
  }
  // Nesting rule: any row whose fold hides something has content. A fold
  // hides its subtree (descendants) and, for separators, its flat band (any
  // hideable row below until the next non-descendant separator or Overwrite).
  if (parent_ids_dirty_) {
    parent_ids_.clear();
    for (const auto &child : mods_) {
      if (!child.parent_id.isEmpty() && child.id != child.parent_id)
        parent_ids_.insert(child.parent_id);
    }
    parent_ids_dirty_ = false;
  }
  if (parent_ids_.contains(m.id))
    return true;
  if (m.is_separator) {
    for (int i = row + 1; i < mods_.size(); ++i) {
      if (mods_[i].is_overwrite)
        return false;
      if (mods_[i].is_separator) {
        if (is_descendant_of(i, m.id))
          continue;    // inside the scope
        return false;  // scope ends here
      }
      return true;
    }
  }
  return false;
}

QVector<bool> ModList::compute_fold_hidden() const {
  QVector<bool> hidden(mods_.size(), false);
  // Pass A: folded separator band scopes. A folded separator hides everything
  // below it until the next separator that is NOT a descendant of it, or
  // Overwrite - so a folded parent swallows its nested separators' bands.
  bool hiding = false;
  QString hide_root;
  for (int i = 0; i < mods_.size(); ++i) {
    const auto &m = mods_[i];
    if (hiding) {
      if (m.is_overwrite) {
        hiding = false;
      } else if (m.is_separator && !is_descendant_of(i, hide_root)) {
        hiding = false;  // a non-descendant separator ends the scope
      } else {
        hidden[i] = true;
        continue;
      }
    }
    if (m.is_separator && m.folded && m.id != hover_expanded_separator_) {
      hiding    = true;
      hide_root = m.id;
    }
  }
  // Pass B: folded mod subtrees (a mod hidden by Pass A cannot start a scope,
  // so its fold never leaks outward past the band that hides it). Gated on
  // the nesting feature: while it is off, preserved folded mods are inert and
  // never hide their subtree (preserve-but-inert).
  if (nesting_enabled_) {
    for (int i = 0; i < mods_.size(); ++i) {
      const auto &m = mods_[i];
      if (m.is_separator || m.is_overwrite || m.is_merged || m.is_game_native)
        continue;
      if (!m.folded || hidden[i])
        continue;
      for (int j = 0; j < mods_.size(); ++j) {
        if (j != i && is_descendant_of(j, m.id))
          hidden[j] = true;
      }
    }
  }
  return hidden;
}

bool ModList::is_row_fold_hidden(int row) const {
  if (row < 0 || row >= mods_.size())
    return false;
  if (fold_hidden_cache_dirty_ || fold_hidden_cache_.size() != mods_.size()) {
    fold_hidden_cache_ = compute_fold_hidden();
    fold_hidden_cache_dirty_ = false;
  }
  return fold_hidden_cache_[row];
}

void ModList::set_filter_visible(const QVector<bool> &visible) {
  filter_visible_ = visible;
}

bool ModList::is_row_filter_visible(int row) const {
  if (row < 0 || row >= filter_visible_.size())
    return true;
  return filter_visible_[row];
}

void ModList::set_view_visible(const QVector<bool> &visible) {
  view_visible_ = visible;
}

bool ModList::is_row_view_visible(int row) const {
  if (view_visible_.isEmpty())
    return true;
  if (row < 0 || row >= view_visible_.size())
    return true;
  return view_visible_[row];
}

void ModList::sanitize_parent_links() {
  parent_ids_dirty_ = true;
  fold_hidden_cache_dirty_ = true;
  bool changed = false;
  for (int i = 0; i < mods_.size(); ++i) {
    const QString pid = mods_[i].parent_id;
    if (pid.isEmpty())
      continue;
    int pidx = -1;
    for (int j = 0; j < mods_.size(); ++j) {
      if (mods_[j].id == pid) {
        pidx = j;
        break;
      }
    }
    bool invalid = false;
    if (pidx < 0) {
      invalid = true;  // dangling
    } else if (pidx == i) {
      invalid = true;  // self-link
    } else {
      const auto &p = mods_[pidx];
      if (p.is_overwrite || p.is_merged || p.is_game_native) {
        invalid = true;  // unpinnable parent
      } else if (p.is_separator != mods_[i].is_separator) {
        invalid = true;  // kind mismatch (mod<->separator)
      }
    }
    // A cycle (i is an ancestor of its own parent) also invalidates.
    if (!invalid && is_descendant_of(pidx, mods_[i].id)) {
      invalid = true;
    }
    if (invalid) {
      mods_[i].parent_id.clear();
      changed = true;
    }
  }
  if (changed) {
    apply_fold_state();
    emit dataChanged(index(0, Fold), index(mods_.size() - 1, Name),
                     {Qt::DisplayRole, kIndentDepthRole});
  }
}

void ModList::restore_parent_links(const QHash<QString, QString> &links) {
  if (links.isEmpty())
    return;
  for (auto &m : mods_) {
    const auto it = links.constFind(m.id);
    m.parent_id   = (it != links.constEnd()) ? it.value() : QString();
  }
  sanitize_parent_links();
  if (!mods_.isEmpty())
    emit dataChanged(index(0, Fold), index(mods_.size() - 1, Name),
                     {Qt::DisplayRole, kIndentDepthRole});
}

bool ModList::has_visible_descendant(int row, const QVector<bool> &visible) const {
  if (row < 0 || row >= mods_.size() || !nesting_enabled_ || !has_content(row))
    return false;
  for (int j = 0; j < mods_.size(); ++j)
    if (j != row && visible.value(j, false) && is_descendant_of(j, mods_[row].id))
      return true;
  return false;
}

void ModList::apply_fold_state() {
  // Refresh the cached fold-hidden verdict once per change batch.
  const QVector<bool> before = fold_hidden_cache_;
  fold_hidden_cache_ = compute_fold_hidden();
  fold_hidden_cache_dirty_ = false;
  // Gate the downstream invalidate: only signal when fold visibility actually
  // changed, so mid-drag hover churn does not trigger a full re-sort.
  if (before != fold_hidden_cache_)
    emit fold_state_changed();
}

QIcon ModList::source_icon(const QString &source_type) const {
  if (source_type.isEmpty())
    return {};
  const QString key =
      QString::fromStdString(engine::vendor_icon_key(source_type.toStdString()));
  if (key.isEmpty())
    return {};
  return vendor_icons_.value(key);
}

QList<QIcon> ModList::source_icons(const ModEntry &mod) const {
  QList<QIcon> icons;
  // The download source first: it is what the Source ID column describes, so
  // the two stay in a stable left-to-right order regardless of git.
  const QIcon vendor = source_icon(mod.source_type);
  if (!vendor.isNull())
    icons << vendor;
  if (!mod.is_git)
    return icons;

  // git's source_type is the constant "git"; the remote's HOST is what picks
  // the branded badge (github.ico) over the generic one (git.ico). A repo with
  // no recorded remote has no host, so it gets the generic badge. When the
  // generic badge resolves to nothing (resources/icons/vendor/git.ico is not
  // present), the cell simply shows no git icon - never a broken pixmap.
  const std::string key =
      engine::git_icon_key(engine::Git::host_of(mod.git_remote_url.toStdString()));
  const QIcon git_icon = vendor_icons_.value(QString::fromStdString(key));
  if (!git_icon.isNull())
    icons << git_icon;
  return icons;
}

QStringList ModList::existing_separator_names() const {
  QStringList names;
  for (const auto &m : mods_) {
    if (m.is_separator)
      names.append(m.name);
  }
  return names;
}

void ModList::adopt_scan(ModList &incoming, bool same_target) {
  beginResetModel();
  mods_                    = std::move(incoming.mods_);
  uses_merged_             = incoming.uses_merged_;
  conflict_order_reversed_ = incoming.conflict_order_reversed_;
  nesting_enabled_         = incoming.nesting_enabled_;
  row_index_.clear();
  filter_visible_.clear();
  view_visible_.clear();
  fold_hidden_cache_.clear();
  fold_hidden_cache_dirty_ = true;
  hover_expanded_separator_.clear();
  selected_mod_ids_.clear();
  selected_winners_.clear();
  selected_losers_.clear();
  separator_partners_.clear();
  conflict_pairs_.clear();
  if (!same_target) {
    dirty_priority_ids_.clear();
    highlighted_mods_.clear();
    overwrite_path_.clear();
  }
  dirty_priority_ids_.unite(incoming.dirty_priority_ids_);
  endResetModel();
  emit mod_list_changed();
}

void ModList::reset_with_order(const QVector<ModEntry> &entries) {
  beginResetModel();
  mods_ = entries;
  endResetModel();
  sanitize_parent_links();
  // Every load/sort path ultimately rebuays the list here; pin the Overwrite
  // and MERGED pseudo-mods to the dominant end (callers may or may not place
  // them correctly). The dominant end is the bottom for normal priority and
  // the top for conflict-reversed games (Isaac).
  pin_pinned_rows();
  renumber_priorities();
  emit mod_list_changed();
}

void ModList::pin_pinned_rows() {
  // Locate the two pinned rows (if present) and hoist/lower them to the
  // dominant end, preserving the relative order of everything else.
  int ow = overwrite_row();
  int mg = merged_row();
  QVector<ModEntry> pinned;
  QVector<ModEntry> rest;
  for (int i = 0; i < mods_.size(); ++i) {
    if (i == ow || i == mg)
      pinned.append(mods_[i]);
    else
      rest.append(mods_[i]);
  }
  if (pinned.isEmpty())
    return;  // nothing to pin; keep caller order
  // Dominant order inside the pinned block: Overwrite is the always-winner,
  // so it must win under both conventions. Under reversed the winner is the
  // LOWEST row, so Overwrite goes first (index 0); under normal the winner
  // is the HIGHEST row, so Overwrite goes last.
  QVector<ModEntry> pinned_ordered;
  if (pinned_at_top()) {
    pinned_ordered.append(pinned);
    std::sort(pinned_ordered.begin(), pinned_ordered.end(),
              [](const ModEntry &a, const ModEntry &b) {
                return a.is_overwrite && !b.is_overwrite;
              });
  } else {
    pinned_ordered = pinned;
    std::sort(pinned_ordered.begin(), pinned_ordered.end(),
              [](const ModEntry &a, const ModEntry &b) {
                return !a.is_overwrite && b.is_overwrite;
              });
  }
  QVector<ModEntry> combined;
  if (pinned_at_top())
    combined = pinned_ordered + rest;
  else
    combined = rest + pinned_ordered;
  mods_ = combined;
}

void ModList::set_conflict_order_reversed(bool reversed) {
  if (conflict_order_reversed_ == reversed)
    return;
  conflict_order_reversed_ = reversed;
}

QString ModList::compute_separator_flags(int row) const {
  bool has_wins = false, has_losses = false;
  for (int i = row + 1; i < mods_.size(); ++i) {
    if (mods_[i].is_separator)
      break;
    if (mods_[i].conflict_wins > 0)
      has_wins = true;
    if (mods_[i].conflict_losses > 0)
      has_losses = true;
  }
  if (has_wins && has_losses)
    return QString("\u00B1");
  if (has_wins)
    return QString("+");
  if (has_losses)
    return QString("-");
  return QString();
}

void ModList::band_flag_badges(int row, QList<QIcon> &out) const {
  // One entry per badge, in the order a mod row draws them, and each badge at
  // most once however many mods in the band carry it.
  bool hidden = false, empty = false, fomod = false, root = false;
  bool mirror = false, mirror_missing = false, toggle_error = false;
  bool invalid = false;
  for (int i = row + 1; i < mods_.size(); ++i) {
    if (mods_[i].is_separator)
      break;
    const auto &m  = mods_[i];
    hidden         = hidden || m.has_hidden_files;
    empty          = empty || m.is_empty;
    fomod          = fomod || m.is_fomod;
    root           = root || m.root_override;
    mirror         = mirror || (m.is_mirrored && !m.mirror_source_missing);
    mirror_missing = mirror_missing || (m.is_mirrored && m.mirror_source_missing);
    toggle_error   = toggle_error || !m.toggle_error.isEmpty();
    invalid        = invalid || m.invalid_data || m.no_metadata;
  }
  if (hidden)
    out << hidden_icon_;
  if (empty)
    out << empty_icon_;
  if (fomod)
    out << fomod_icon_;
  if (root)
    out << root_override_icon_;
  if (mirror)
    out << mirror_icon_;
  if (mirror_missing)
    out << mirror_missing_icon_;
  if (toggle_error)
    out << toggle_error_icon_;
  if (invalid)
    out << invalid_icon_;
}

void ModList::set_content_catalog(
    const std::vector<engine::ModDataContentFeature::Content> &catalog) {
  content_catalog_.clear();
  content_catalog_.reserve(static_cast<int>(catalog.size()));
  auto &icons = engine::IconManager::instance();
  for (const auto &c : catalog) {
    ContentMeta meta;
    meta.id          = c.id;
    meta.name        = QString::fromStdString(c.name);
    meta.filter_only = c.filter_only;
    if (!c.filter_only && !c.icon.empty())
      meta.icon = icons.resolve_icon(QString::fromStdString(c.icon));
    content_catalog_.push_back(std::move(meta));
  }
  if (!mods_.isEmpty()) {
    emit dataChanged(index(0, Content), index(mods_.size() - 1, Content),
                     {Qt::SizeHintRole, kContentIconsRole, kContentTooltipsRole});
  }
}

quint64 ModList::content_sort_key(const ModEntry &mod) const {
  if (mod.content_ids.isEmpty() || content_catalog_.isEmpty())
    return 0;
  quint64 key = 0;
  for (const auto &c : content_catalog_) {
    if (c.filter_only || c.id < 0 || c.id >= 63)
      continue;
    if (mod.content_ids.contains(c.id))
      key |= (1ULL << static_cast<unsigned>(c.id));
  }
  return key;
}

void ModList::content_icons_and_tips(int row, QList<QIcon> &icons,
                                     QStringList &tips) const {
  if (row < 0 || row >= mods_.size() || content_catalog_.isEmpty())
    return;
  const auto &mod = mods_[row];
  if (mod.is_overwrite || mod.is_merged || mod.is_game_native)
    return;
  QSet<int> present;
  if (mod.is_separator) {
    if (!mod.folded)
      return;
    for (int i = row + 1; i < mods_.size(); ++i) {
      if (mods_[i].is_separator)
        break;
      for (int cid : mods_[i].content_ids)
        present.insert(cid);
    }
  } else {
    for (int cid : mod.content_ids)
      present.insert(cid);
  }
  if (present.isEmpty())
    return;
  for (const auto &c : content_catalog_) {
    if (c.filter_only || c.icon.isNull())
      continue;
    if (!present.contains(c.id))
      continue;
    icons << c.icon;
    tips << c.name;
  }
}

void ModList::set_conflict_pairs(const QMap<QString, ConflictPairs> &pairs) {
  conflict_pairs_ = pairs;
  if (!selected_mod_ids_.isEmpty())
    set_selected_mods(selected_mod_ids_);
}

bool ModList::has_conflicts_within_separator(const QString &mod_id) const {
  QString sep_id;
  for (const auto &m : mods_) {
    if (m.id == mod_id) {
      sep_id = m.separator_id;
      break;
    }
  }
  if (sep_id.isEmpty())
    return false;
  if (!conflict_pairs_.contains(mod_id))
    return false;

  const auto &pairs = conflict_pairs_[mod_id];
  for (const auto &other : pairs.wins_against) {
    int idx = priority_of(other);
    if (idx >= 0 && mods_[idx].separator_id == sep_id)
      return true;
  }
  for (const auto &other : pairs.loses_to) {
    int idx = priority_of(other);
    if (idx >= 0 && mods_[idx].separator_id == sep_id)
      return true;
  }
  return false;
}

void ModList::set_selected_mods(const QSet<QString> &ids) {
  // Settings > Mod List > Collapsible Separators > "from separators": a band
  // that is folded away still has to show what it touches, so selecting a
  // separator contributes its mods' conflict partners to the highlight. A mod
  // selection needs no seeding - it is itself a participant in every pair it
  // appears in. Off (the default, and the state an untouched install is in)
  // nothing is seeded, so a selected separator still highlights nothing.
  //
  // Seeded before the early-out, so flipping the setting while a separator is
  // already selected takes effect instead of waiting for the next click.
  QSet<QString> partners;
  if (Settings::instance().collapsible_separators_highlight_from()) {
    for (const auto &sel : ids) {
      const int sep_row = priority_of(sel);
      if (sep_row < 0 || !mods_[sep_row].is_separator)
        continue;
      for (int row = sep_row + 1; row < mods_.size(); ++row) {
        if (mods_[row].is_separator)
          break;
        const auto it = conflict_pairs_.constFind(mods_[row].id);
        if (it == conflict_pairs_.constEnd())
          continue;
        for (const auto &partner : it->wins_against)
          partners.insert(partner);
        for (const auto &partner : it->loses_to)
          partners.insert(partner);
      }
    }
  }

  // The scrollbar asks for a color for every visible row on every paint.
  // Resolve the selection once, including when a fresh conflict scan lands.
  QSet<QString> winners, losers;
  for (const auto &sel : ids) {
    const auto it = conflict_pairs_.constFind(sel);
    if (it == conflict_pairs_.constEnd())
      continue;
    for (const auto &other : it->loses_to)
      winners.insert(other);
    for (const auto &other : it->wins_against)
      losers.insert(other);
  }
  if (selected_mod_ids_ == ids && separator_partners_ == partners &&
      selected_winners_ == winners && selected_losers_ == losers)
    return;
  selected_mod_ids_   = ids;
  selected_winners_ = std::move(winners);
  selected_losers_ = std::move(losers);
  separator_partners_ = std::move(partners);

  // One dataChanged over the full range repaints the visible rows and the
  // scrollbar marks (ModMarkingScrollBar listens to dataChanged).
  emit dataChanged(index(0, 0), index(mods_.size() - 1, ColumnCount - 1),
                   {Qt::BackgroundRole, kScrollMarkRole});
}

QColor ModList::conflict_highlight_color(const QString &id) const {
  if (selected_mod_ids_.isEmpty())
    return {};
  // Red wins when a row both wins over and loses to different selections.
  if (selected_winners_.contains(id))
    return Settings::instance().modlist_overwriting_loose();
  if (selected_losers_.contains(id))
    return Settings::instance().modlist_overwritten_loose();
  // Mods a selected separator's band conflicts with, seeded by
  // set_selected_mods() under "from separators". Green first, then red: this
  // is a weaker signal than a direct pair, so it never displaces one.
  if (separator_partners_.contains(id))
    return Settings::instance().modlist_overwritten_loose();
  return {};
}

void ModList::set_highlighted_mods(const QSet<QString> &ids) {
  if (highlighted_mods_ == ids)
    return;
  highlighted_mods_ = ids;
  // One dataChanged over the full range repaints the visible rows and the
  // scrollbar marks (ModMarkingScrollBar listens to dataChanged).
  emit dataChanged(index(0, 0), index(mods_.size() - 1, ColumnCount - 1),
                   {Qt::BackgroundRole, kScrollMarkRole});
}

void ModList::set_overwrite_path(const QString &path) {
  if (overwrite_path_ == path)
    return;
  overwrite_path_ = path;
  // Refresh the Overwrite row's name color
  int ow_row = overwrite_row();
  if (ow_row >= 0)
    emit dataChanged(index(ow_row, Name), index(ow_row, Name), {Qt::ForegroundRole});
}

void ModList::ensure_overwrite_present() {
  for (const auto &m : mods_) {
    if (m.is_overwrite)
      return;
  }
  ModEntry entry;
  entry.id           = kOverwriteModId;
  entry.name         = kOverwriteModName;
  entry.version      = "";
  entry.enabled      = true;
  entry.priority     = 0;
  entry.is_overwrite = true;
  // Pin at the dominant end: bottom for normal (highest priority wins), top
  // for conflict_order_reversed games (Isaac convention, lowest wins).
  int pos = pinned_at_top() ? 0 : mods_.size();
  // When called from the constructor the model is not yet connected to any
  // view, so beginInsertRows/endInsertRows is unnecessary and can trigger a
  // segfault in the QList insert path (Qt6 QVector<QList> internals for
  // non-trivially-relocatable types).  Directly append to the backing
  // storage and let the view pick up the row when rowCount()/data() are
  // next queried after the model is set.
  if (mod_view_) {
    beginInsertRows({}, pos, pos);
    mods_.insert(pos, entry);
    endInsertRows();
  } else {
    mods_.insert(pos, entry);
  }
}

int ModList::merged_row() const {
  for (int i = 0; i < mods_.size(); ++i) {
    if (mods_[i].is_merged)
      return i;
  }
  return -1;
}

int ModList::native_band_first() const {
  for (int i = 0; i < mods_.size(); ++i) {
    if (mods_[i].is_game_native)
      return i;
  }
  return mods_.size();
}

int ModList::native_band_last() const {
  for (int i = mods_.size() - 1; i >= 0; --i) {
    if (mods_[i].is_game_native)
      return i;
  }
  return -1;
}

bool ModList::is_merged(int row) const {
  return row >= 0 && row < mods_.size() && mods_[row].is_merged;
}

void ModList::set_uses_merged(bool on) {
  if (uses_merged_ == on)
    return;
  uses_merged_ = on;
  if (on) {
    ensure_merged_present();
  } else {
    int row = merged_row();
    if (row >= 0) {
      beginRemoveRows({}, row, row);
      mods_.removeAt(row);
      endRemoveRows();
      renumber_priorities();
      emit mod_list_changed();
    }
  }
}

void ModList::ensure_merged_present() {
  // Only games that use the merged pseudo-mod (currently Isaac) pin it.
  if (!uses_merged_)
    return;
  for (const auto &m : mods_) {
    if (m.is_merged)
      return;
  }
  int overwrite_pos = overwrite_row();
  // MERGED sits just past Overwrite on the dominant end: below it normally,
  // above everything (row 1, after the pinned Overwrite at 0) for reversed.
  int pos =
      (overwrite_pos >= 0) ? overwrite_pos + 1 : (pinned_at_top() ? 0 : mods_.size());
  ModEntry entry;
  entry.id        = kMergedModId;
  entry.name      = kMergedModName;
  entry.version   = "";
  entry.enabled   = true;
  entry.priority  = 1;
  entry.is_merged = true;
  beginInsertRows({}, pos, pos);
  mods_.insert(pos, entry);
  endInsertRows();
}

}  // namespace ui
