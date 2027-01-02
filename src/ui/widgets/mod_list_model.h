#pragma once

#include <utility>

#include "engine/game/registry/game_features/game_feature.h"
#include "engine/mod/model/mod_info.h"
#include <QAbstractTableModel>
#include <QColor>
#include <QHash>
#include <QIcon>
#include <QSet>
#include <QVector>

#include <functional>
#include <string>

class QAbstractItemView;

namespace ui {

constexpr const char *kOverwriteModId   = "__overwrite__";
constexpr const char *kOverwriteModName = "overwrite";
constexpr const char *kMergedModId      = "__merged__";
constexpr const char *kMergedModName    = "MERGED";

constexpr const char *kModListMimeType = "application/x-gmm-modlist";

struct ModTag {
  QString type;     // "deprecated", "note", "warning", "incompatible", "clean", "dirty"
  QString message;  // The message to display
};

// The reason a failed on-disk toggle should put on the row, and the single
// place that decides it. A refused sentinel write only misleads the user where
// the sentinel is the game's own marker, so `game_native` (see
// engine::game_native_disable_for) carries that verdict: true keeps the reason
// for the badge and tooltip, false drops it so the row shows no warning. Every
// caller passes the engine's reason through here, so no path can surface a
// toggle failure for a game that has no sentinel to disagree with.
[[nodiscard]] QString toggle_badge_reason(bool game_native,
                                          const std::string &reason);

struct ModEntry {
  QString id;
  QString name;
  QString version;
  engine::ModType type = engine::ModType::Regular;
  QString separator_color;
  bool enabled        = true;
  int priority        = 0;
  int conflict_wins   = 0;
  int conflict_losses = 0;
  bool redundant =
      false;  // every file this mod provides is overridden by a higher-priority owner
  bool has_hidden_files = false;  // some files are hidden via .gmmhidden/.mohidden
  QVector<ModTag> tags;
  QString source_type;
  QString source_id;
  // Source page URL persisted in the mod's per-source meta section
  // (LoversLab: the page the download came from). Used by "Visit on ...".
  QString source_page_url;
  // Git provenance, INDEPENDENT of source_type: a mod can be downloaded from
  // Nexus AND be a git working copy, and then it wears both badges. `is_git`
  // is the authoritative signal - a `.git` inside the mod folder (or a
  // [Git] section in its sidecar); `git_remote_url` is what the icon picks
  // the branded badge from, and is empty for a repo with no recorded remote
  // (which still shows, as the generic git badge).
  bool is_git = false;
  QString git_remote_url;
  QString separator_id;
  bool is_separator   = false;
  bool is_overwrite   = false;
  bool is_merged      = false;
  bool is_game_native = false;
  bool is_fomod       = false;  // installed via the FOMOD wizard
  bool root_override  = false;  // deploys to the game root instead of the data dir
  bool invalid_data = false;  // MO2 FLAG_INVALID: folder holds no recognized game data
  bool no_metadata =
      false;  // no manager metadata file in the folder (not a managed install)
  bool is_empty = false;  // no real files outside meta.ini/metadata.xml
  bool folded   = false;
  // Visual nesting (the per-instance "Nested mod list" setting): id of the
  // parent mod/separator this row is indented under. Empty = top-level.
  // Load order / priorities / separator_id group membership are unaffected -
  // nesting is purely presentational. Allowed links only: mod->mod and
  // separator->separator (never mod->separator or separator->mod).
  QString parent_id;
  // Category name resolved from the instance's category DB (meta.ini
  // [General] category CSV primary, else [Nexusmods] nexuscategory). Empty
  // when unresolvable.
  QString category;
  // Every category NAME on the mod, resolved from the same CSV, primary
  // first. `category` is the single name the column shows; the list is what
  // the cell tooltip prints (a header saying "Categories:" followed by one
  // name would read as a truncated list). Empty when the mod has none.
  QStringList category_names;
  // Category ids from the mod's meta.ini [General] "category" CSV (primary
  // first), used by the category filter panel. Empty when the mod has no
  // categories assigned (or only a Nexus mapping, which contributes the
  // mapped internal id).
  // The directory where this mod's actual game content lives. For instance
  // mods this is empty (resolved via mods_dir_path()). For external mods
  // (Isaac game_dir/mods/) this points to the game dir path so file open,
  // mod info, and file manager resolve correctly.
  QString content_dir;
  // Mirror/backup state (Workspace-0pi5). is_mirrored: the mod's meta.ini
  // carries [Mirror]. mirror_source_missing: the recorded sourcePath is no
  // longer on disk (deleted by Steam etc.) - the row shows the warning
  // badge and starts unchecked; re-enabling uses the backup files.
  // mirror_source_path: the original external folder (for display).
  bool is_mirrored           = false;
  bool mirror_source_missing = false;
  QString mirror_source_path;
  // Why the last enable/disable of this mod did not reach disk, verbatim from
  // the engine. Empty when the on-disk state matches the row, which is the
  // overwhelmingly common case. Non-empty means the row is describing a state
  // the game will not see, so the Flags column carries a warning badge whose
  // tooltip is this string. Cleared as soon as a toggle succeeds, so the badge
  // tracks the current failure rather than every failure the mod ever had.
  QString toggle_error;
  QVector<int> category_ids;
  // Classified ModDataContent IDs (from ModScanner, sorted unique).
  QVector<int> content_ids;
  // Source update state, owned by the engine's update sweeps and read
  // straight out of the mod's meta.ini. `update_available` is the ENGINE's
  // verdict (a newer file exists at the source); `newest_version` is that
  // file's version string; `ignored_version` is the version the user asked
  // not to be told about again. The row shows a badge only when
  // update_visible(update_available, newest_version, ignored_version) says
  // so - one call into the engine, so the badge and the engine can never
  // disagree about what is being suppressed.
  bool update_available = false;
  QString newest_version;
  QString ignored_version;
  // Installation (folder birth time) and Changed (folder last-write time).
  // 0 = unavailable (separators, Overwrite/MERGED pseudo-rows).
  qint64 installation_ts = 0;
  qint64 changed_ts      = 0;
};

// Phantom rows (Workspace-pmrh H1/H2): Overwrite, +MERGED, and game-native
// rows have no folder under mods_dir. Writing per-mod meta.ini for them
// mkdirs mods/{id}/, which the next scan picks up as a real mod. Any path
// that persists meta must skip these rows. Separators are NOT phantoms:
// _separator folders are real and carry priority/folded state.
inline bool is_phantom_row(const ModEntry &e) {
  return e.is_overwrite || e.is_merged || e.is_game_native ||
         e.id == QLatin1String(kOverwriteModId) || e.id == QLatin1String(kMergedModId);
}

struct ConflictPairs {
  QStringList wins_against;
  QStringList loses_to;
};

// The row "Send to First/Last Conflict" moves a mod to (MO2
// ModListViewActions::sendModsToFirstConflict / sendModsToLastConflict,
// modlistviewactions.cpp:731-776).
//
// MO2 gathers every mod the selection conflicts with in that direction -
// getModOverwrite for First, getModOverwritten for Last - maps them to
// priorities, and moves the selection to the lowest (First) or highest (Last)
// of them. In this model the row index IS the priority and ConflictPairs
// already carries both directions, so First is the smallest row among the
// mods this one WINS against, Last the largest row among the mods that win
// against it.
//
// Returns -1 when the mod conflicts with nothing in that direction, or when
// no partner has a row (a partner the model does not list). The caller leaves
// the row where it is on -1. Free function so the mapping is testable without
// a live conflict scan.
[[nodiscard]] int
conflict_send_target(const ConflictPairs &pairs,
                     const std::function<int(const QString &)> &row_of, bool first);

class ModList : public QAbstractTableModel {
  Q_OBJECT
public:
  // Column order is the display order: Fold first (never hideable, pinned to
  // the left edge, carries the separator fold arrow), Name second, Priority
  // last.
  //
  // MO2 (references/modorganizer/src/modlist.h EColumn) shows 13 columns in
  // the order Name, Conflicts, Flags, Content, Category, Author, Uploader,
  // Nexus ID, Source Game, Version, Installation, Priority, Notes. This model
  // carries 11, chosen against that list:
  //
  //   MO2 column      here
  //   --------------  -------------------------------------------
  //   Mod Name        Name
  //   Conflicts       Conflicts
  //   Flags           Flags
  //   Content         - no per-mod content ids are built at scan time
  //   Category        Category
  //   Author          - not written to meta.ini by any GMM path
  //   Uploader        - ditto, and rarely differs from Author
  //   Nexus ID        SourceId (source-agnostic: Nexus / LoversLab / Steam)
  //   Source Game     - a GMM instance is single-game, so there is no origin
  //   Version         Version
  //   Installation    Installation
  //   Priority        Priority
  //   Notes           - no notes are stored or edited anywhere
  //
  // and three columns MO2 does not have: Fold (the separator arrow), Source
  // (which site a mod came from) and Changed (folder mtime).
  //
  // Nothing persists a column INDEX. Column visibility is stored by name
  // (Settings::modlist_hidden_columns) and the mod-list header state is
  // deliberately not restored, so inserting here cannot reinterpret a value
  // saved by an older build. Adding a column still means adding a case to
  // data(), headerData() and the two lists below.
  enum Column {
    Fold,
    Name,
    Conflicts,
    Flags,
    Content,
    Category,
    Source,
    SourceId,
    Version,
    Installation,
    Changed,
    Priority,
    ColumnCount
  };

  // Stable per-column name, used as the persistence key for the user's
  // visibility choice. Must never be renamed once released: a rename would
  // make every stored hidden-column list silently stop matching.
  // Empty for Fold, which is locked visible.
  [[nodiscard]] static QString column_name(int column);

  // Per-CELL hover text (Qt::ToolTipRole, data() below), MO2 verbatim where
  // the underlying data exists and absent where it does not:
  //
  //   Name       an invalid mod says so ("<name> contains no esp/esm/esl and
  //              no asset ... directory", MO2 ModInfoRegular::getDescription);
  //              a valid one lists its categories, because MO2's
  //              getDescription() returns the category list, not a text
  //              description. A separator says "This is a Separator".
  //   Conflicts  the four loose-file conflict flags MO2's conflict engine
  //              can reach (Redundant / overwrites / overwritten / mixed).
  //   Flags      "Contains hidden files", "Backup" (a mirrored mod), "No
  //              valid data", "Separator", plus the badge lines with no MO2
  //              counterpart (no-metadata, empty, FOMOD, root override, tags,
  //              mirror source gone).
  //   Category   "Categories: " followed by every category name, " , " apart.
  //
  // MO2 text this build cannot back is deliberately NOT emitted: MO2's version
  // tooltip also carries a Nexus file status and a next-check cooldown, which
  // this model has no state for - but it DOES name the newest Nexus version
  // when one is waiting, which is emitted below. No endorsement,
  // website-tracking, notes or alternate-game text is emitted either, because
  // there is no such state.
  //
  // Cell text and column text are separate mechanisms and both are live:
  // data() describes the CELL, the two functions below the COLUMN.

  // Per-column hover text, indexed by column and always ColumnCount long.
  // MO2's wording is used verbatim for every column MO2 has (modlist.cpp
  // ModList::getColumnToolTip); the two columns MO2 lacks keep our own.
  [[nodiscard]] static QStringList header_tooltips();

  // Column names hidden for a newly created instance.
  [[nodiscard]] static QStringList default_hidden_column_names();

  // Custom role for the separator-marking scrollbar; separator rows return
  // their background QColor, everything else returns an invalid variant.
  static constexpr int kScrollMarkRole = Qt::UserRole + 1;

  // Individual flag icons for the Flags column (conflict status, hidden-files,
  // FOMOD saved badge), as QList<QIcon>. The FlagsDelegate paints each at
  // native size and wraps to extra lines (growing the row) when they exceed the
  // column width, instead of stacking them into one squeezed icon.
  static constexpr int kFlagIconsRole = Qt::UserRole + 2;

  // Every icon the Source column should wear, as QList<QIcon>: the download
  // source's vendor badge (when it has one) followed by the git badge when the
  // mod is also a git working copy. A QList rather than a single QIcon because
  // Qt renders exactly one DecorationRole icon per cell - the FlagsDelegate
  // paints this list one icon at a time, the same mechanism the Flags column
  // already uses for multiple badges.
  //
  // This is the Source cell's ONLY icon role. The Source column deliberately
  // answers no Qt::DecorationRole: the delegate's first act is the default
  // QStyledItemDelegate::paint, which would draw a second badge on top of this
  // list. One role, one paint.
  static constexpr int kSourceIconsRole = Qt::UserRole + 6;

  // Visual-nesting indentation depth for the Name column (0 = top-level).
  // Always 0 while the "Nested mod list" setting is off, even if parent_id
  // links persist (preserved-but-inert so re-enabling restores the layout).
  // The IndentDelegate consumes this to shift the name text right.
  static constexpr int kIndentDepthRole = Qt::UserRole + 3;

  // Whether this row is the last child of its parent (for tree connector
  // painting in IndentDelegate). Returns true when the row has a non-empty
  // parent_id and no subsequent row shares the same parent_id. False for
  // top-level rows, pseudo-rows (Overwrite/MERGED/game-native), and
  // separators.
  static constexpr int kIsLastChildRole = Qt::UserRole + 4;

  // Whether this row is a separator (for tree connector painting).
  // Separators are structural parents; connectors are not drawn on their
  // own rows.
  static constexpr int kIsSeparatorRole = Qt::UserRole + 5;

  // Per-icon artwork and parallel hover labels for the Content column
  // (MO2 COL_CONTENT), rendered through the existing FlagsDelegate.
  // Numbered past +8 so merging with plugin-api-v3 does not collide.
  static constexpr int kContentIconsRole    = Qt::UserRole + 9;
  static constexpr int kContentTooltipsRole = Qt::UserRole + 10;

  // Zero-padded 0-based separator index shown in its own left-edge slot of
  // the Name cell (right after the Fold tick), outside the text alignment rect.
  // Empty when the setting is off or the row is not a separator.
  static constexpr int kSeparatorNumberRole = Qt::UserRole + 11;

  explicit ModList(QObject *parent = nullptr);

  int rowCount(const QModelIndex &parent = {}) const override;
  int columnCount(const QModelIndex &parent = {}) const override;
  QVariant data(const QModelIndex &index, int role = Qt::DisplayRole) const override;
  // Applies only to interactive edits. Scan and restore use set_mod_enabled.
  void set_toggle_guard(std::function<bool()> guard) {
    toggle_guard_ = std::move(guard);
  }
  bool setData(const QModelIndex &index, const QVariant &value, int role) override;
  QVariant headerData(int section, Qt::Orientation, int role) const override;
  Qt::ItemFlags flags(const QModelIndex &index) const override;

  Qt::DropActions supportedDropActions() const override;
  Qt::DropActions supportedDragActions() const override;
  QStringList mimeTypes() const override;
  QMimeData *mimeData(const QModelIndexList &indexes) const override;
  bool dropMimeData(const QMimeData *data, Qt::DropAction action, int row, int column,
                    const QModelIndex &parent) override;
  bool moveRows(const QModelIndex &srcParent, int srcRow, int count,
                const QModelIndex &dstParent, int dstRow) override;

  void add_mod(const QString &id, const QString &name, const QString &version,
               int priority = -1, bool is_game_native = false, qint64 install_ts = 0,
               qint64 changed_ts = 0);
  void add_separator(const QString &id, const QString &name, const QString &color);
  void remove_mod(const QString &id);
  void remove_all_mods();
  void move_mod(const QString &id, int new_row);
  void step_priorities(const QStringList &ids, int step);
  void set_mods_enabled(const QStringList &ids, bool enabled,
                        const std::function<void(const QStringList &, bool)> &sync);
  void toggle_mod(const QString &id);
  // Set a mod's enabled state directly (no toggle). Used when restoring a
  // profile's modlist.txt state after a scan. No-op for pseudo-rows
  // (Overwrite/MERGED/game-native) and separators.
  void set_mod_enabled(const QString &id, bool enabled);
  // In-place rename that keeps the row where it is (id/priority/position
  // unchanged except the id + display name). MO2 renames the folder on disk,
  // so the id (folder name) changes too - this just updates the row.
  void rename_mod_in_place(int row, const QString &new_id, const QString &new_name);
  // Separator row colors (full-row tint). Invalid QColor clears the color.
  void set_mod_color(const QString &id, const QColor &color);
  void clear_mod_color(const QString &id);
  void set_conflict_stats(const QString &id, int wins, int losses);
  void set_conflict_redundant(const QString &id, bool redundant);
  struct ConflictSummary {
    int wins = 0;
    int losses = 0;
    bool redundant = false;
  };
  void apply_conflict_summary(const QVector<ConflictSummary> &by_row);
  void set_hidden_files(const QString &id, bool has_hidden);
  void set_empty(const QString &id, bool on);
  void set_fomod(const QString &id, bool on);
  // Active game's ModDataContent catalog (resolves icons via IconManager).
  // Emits dataChanged on the Content column so rows repaint immediately.
  void set_content_catalog(
      const std::vector<engine::ModDataContentFeature::Content> &catalog);
  // Bitmask sort key matching MO2 ModListSortProxy::COL_CONTENT (non-filter-
  // only content IDs present on the mod).
  [[nodiscard]] quint64 content_sort_key(const ModEntry &mod) const;
  // Version string of an already-listed mod. A reinstall/overwrite rewrites
  // the mod's own meta.ini, so a row that was not re-added has to be told the
  // version the folder now carries. No-op for unknown ids and when unchanged.
  void set_version(const QString &id, const QString &version);
  void set_root_override(const QString &id, bool on);
  // MO2 FLAG_INVALID / missing-metadata markers (see ModEntry).
  void set_invalid_data(const QString &id, bool on);
  void set_no_metadata(const QString &id, bool on);
  void set_content_dir(const QString &id, const QString &dir);
  // Mirror/backup state (Workspace-0pi5). Refreshes the Flags badge and
  // tooltip; the caller drives the enable checkbox separately via
  // set_mod_enabled.
  void set_mirror_info(const QString &id, bool mirrored, bool source_missing,
                       const QString &source_path);
  // Record (or clear, with an empty string) why this mod's on-disk enable
  // state could not be brought in line with the row. Drives the warning badge
  // and its tooltip; the mod's enabled state is NOT changed here - the profile
  // stays the source of truth for what the user asked for, and the badge is
  // what tells them disk did not comply.
  void set_toggle_error(const QString &id, const QString &reason);
  void set_tags(const QString &id, const QVector<ModTag> &tags);
  void set_source_info(const QString &id, const QString &source_type,
                       const QString &source_id, const QString &page_url = {});
  // Git provenance (ModEntry::is_git / ::git_remote_url). Separate from
  // set_source_info because the two coexist: a Nexus mod that is also a git
  // working copy keeps its Nexus badge AND gains the git one. Only the Source
  // column is affected, so only Source is notified.
  void set_git_info(const QString &id, bool is_git, const QString &remote_url = {});
  // Source update state (ModEntry::update_available / ::newest_version /
  // ::ignored_version), read from the mod's meta.ini by the window layer. The
  // model stores the three verbatim and asks
  // engine::Source::Nexus::UpdateCheck::update_visible() whether the row
  // should wear the badge, so the ignore rule lives in exactly one place.
  // Only the Version column is affected, so only Version is notified.
  void set_update_state(const QString &id, bool available, const QString &newest,
                        const QString &ignored);
  // Category name for the Category column (resolved by the window layer from
  // the instance's category DB; the model just stores the display string).
  void set_category(const QString &id, const QString &category);
  // Every category name on the mod (primary first), resolved from the same
  // [General] "category" CSV against the instance's category DB. Drives the
  // cell tooltip only; the Category column still shows the single primary
  // name set by set_category().
  void set_category_names(const QString &id, const QStringList &names);
  // Category ids for the category filter panel (the full [General] "category"
  // CSV, primary first). The model stores them for the filter; the Category
  // column display is unaffected.
  void set_category_ids(const QString &id, const QVector<int> &ids);
  // Installation (folder birth time) + Changed (folder last-write time),
  // epoch seconds. 0 clears both cells.
  void set_timestamps(const QString &id, qint64 install_ts, qint64 changed_ts);
  void set_separator_id(const QString &id, const QString &separator_id);
  // Send a mod to a separator: stamps separator_id and moves the row to the
  // LAST slot inside the separator's band (just before separator_band_end).
  // No-op for unknown ids, separators, and pseudo/game-native rows.
  void move_to_separator(const QString &mod_id, const QString &sep_id);
  // First row index past sep_row that ends the separator's band: the next
  // separator, Overwrite/MERGED, or mods_.size(). mods_.size() when sep_row
  // is invalid or not a separator.
  [[nodiscard]] int separator_band_end(int sep_row) const;
  void set_priority(const QString &id, int priority);
  void renumber_priorities();
  void set_folded(int row, bool folded);
  // Set folded state for all separator rows.
  void set_all_separators_folded(bool folded);
  // Fold every separator except `except_row` (MO2 "Collapse others",
  // modlistcontextmenu.cpp:240-243: collapseAll() then setExpanded back on
  // the right-clicked row). Out-of-range or non-separator rows fold
  // everything, which is what collapseAll() alone does.
  void set_all_separators_folded_except(bool folded, int except_row);
  // Settings > Mod List > "Auto-collapse separators on hover". The view calls
  // this on every drag-move with the row under the cursor: with the setting on,
  // a folded separator row opens for as long as the drag is over it and
  // re-folds when the cursor leaves (-1 closes, also what a drop and a finished
  // drag pass). With the setting off every call closes instead, so a band
  // opened while it was on closes again. Transient: the persisted `folded`
  // flag is never written, so hovering leaves nothing on disk.
  void hover_expand_separator(int row);
  void apply_fold_state();
  // Visual nesting gate (per-instance "Nested mod list" setting). When off,
  // parent_id links are preserved but inert: no indentation, no fold arrows
  // on mods, and drops never create links - re-enabling restores the layout.
  void set_nesting_enabled(bool on);
  [[nodiscard]] bool nesting_enabled() const { return nesting_enabled_; }
  // Nesting depth for the Name column (kIndentDepthRole). 0 when the feature
  // is off. Cycle-guarded: never exceeds the row count.
  [[nodiscard]] int nesting_depth(int row) const;
  // Whether a row carries a fold arrow ("has content to hide"). For a
  // separator this is the flat band rule: there is at least one hideable row
  // (mod/native/merged) below it before the next non-descendant separator or
  // Overwrite. With nesting enabled, any row (mod or separator) with a
  // descendant that its fold would hide reports content too. Overwrite and
  // MERGED never report content.
  [[nodiscard]] bool has_content(int row) const;
  // Pure (view-free) version of apply_fold_state's decision: whether this row
  // is hidden by an active fold scope. Testable without a QTreeView.
  [[nodiscard]] bool is_row_fold_hidden(int row) const;
  // The pure filter verdict per row, recorded by
  // ModListController::apply_mod_filter BEFORE the fold override folds it
  // away: the bulk Enable/Disable All must reach mods inside folded
  // separators (MO2 setAllMatchingModsEnabled walks the model,
  // modlistviewactions.cpp:214), so it needs "does the filter match" without
  // "is the row folded shut" - the view's isRowHidden conflates the two.
  // Meaningful for mod rows; separator slots are unread (the toggle skips
  // them). No verdict recorded (empty or short array) counts every row as
  // matching, which is the no-filter semantics.
  void set_filter_visible(const QVector<bool> &visible);
  [[nodiscard]] bool is_row_filter_visible(int row) const;
  // Presentation visibility (final verdict published by apply_mod_filter).
  void set_view_visible(const QVector<bool> &visible);
  [[nodiscard]] bool is_row_view_visible(int row) const;
  [[nodiscard]] const QVector<bool> &view_visible() const { return view_visible_; }
  [[nodiscard]] bool has_view_visible() const { return !view_visible_.isEmpty(); }
  // Drop parent_id links that are dangling (parent id not present), point at
  // Overwrite/MERGED/game-native rows, link a mod under a separator or a
  // separator under a mod, or form a cycle. Runs at load time.
  void sanitize_parent_links();
  // Load-time restore of persisted nesting links ("child id" -> "parent id",
  // as read from the manager sidecar's parent_id / legacy instance.toml
  // mod_parents). Entries missing from the map get a cleared link.
  // Re-validates everything via sanitize_parent_links().
  void restore_parent_links(const QHash<QString, QString> &links);
  // Whether any row flagged visible in `visible` is a descendant of `row`
  // (nesting). Used by the mod filter so a filtered-out parent stays shown
  // while one of its subtree members matches. False when nesting is off.
  [[nodiscard]] bool has_visible_descendant(int row,
                                            const QVector<bool> &visible) const;
  QStringList existing_separator_names() const;

  [[nodiscard]] const QVector<ModEntry> &mods() const { return mods_; }
  // Row of the mod with this id, or -1. Ids are the identity of a mod; rows
  // shift whenever the list changes, so never keep a row across a mutation.
  // O(1) on the hot path: see row_index_ below.
  [[nodiscard]] int row_of(const QString &id) const;
  // The mod with this id, or nullptr. Valid only until the next mutation.
  [[nodiscard]] const ModEntry *find_mod(const QString &id) const {
    const int r = row_of(id);
    return r < 0 ? nullptr : &mods_[r];
  }
  [[nodiscard]] QStringList enabled_mod_ids() const;
  [[nodiscard]] int priority_of(const QString &id) const;
  // Rows whose persisted priority may have diverged from their row index
  // (marked by renumber_priorities for every row whose priority field changed).
  // sync_priorities() persists only these to meta.ini - a reorder writes the
  // moved rows instead of re-reading every mod's metadata (MO2 parity: the
  // profile is the in-memory source of truth, not per-move disk reads).
  [[nodiscard]] QSet<QString> dirty_priority_ids() const { return dirty_priority_ids_; }
  void clear_dirty_priority_ids() { dirty_priority_ids_.clear(); }
  // Hand the dirty set to the persister and empty it; ids whose write failed
  // go back with mark_priority_dirty so a later sync retries them.
  [[nodiscard]] QSet<QString> take_dirty_priority_ids() {
    return std::exchange(dirty_priority_ids_, {});
  }
  void mark_priority_dirty(const QString &id) { dirty_priority_ids_.insert(id); }
  [[nodiscard]] int overwrite_row() const;
  [[nodiscard]] bool is_overwrite(int row) const;
  [[nodiscard]] int merged_row() const;
  [[nodiscard]] bool is_merged(int row) const;
  // Game-native (unmanaged) band rows. The band is contiguous (clamps keep
  // it that way) but is NOT necessarily leading: a separator may sit above
  // it (so its fold can hide the native mods). native_band_first() is the
  // first native row (== mods_.size() when there is no native band);
  // native_band_last() is the last native row (-1 when none). Only
  // separators may be placed at or above the band.
  [[nodiscard]] int native_band_first() const;
  [[nodiscard]] int native_band_last() const;
  [[nodiscard]] bool uses_merged() const { return uses_merged_; }

  void set_view(QAbstractItemView *view) { mod_view_ = view; }
  void reset_with_order(const QVector<ModEntry> &entries);
  // Publish a fully ordered, enriched scan in one reset. Views and model
  // connections stay attached to this model for its entire lifetime.
  void adopt_scan(ModList &incoming, bool same_target);
  void set_conflict_order_reversed(bool reversed);
  void set_uses_merged(bool on);
  [[nodiscard]] bool is_conflict_order_reversed() const {
    return conflict_order_reversed_;
  }
  // The Overwrite/MERGED pinned state lives at the dominant rows. With
  // conflict_order_reversed (Isaac convention) the LOWEST priority wins, so
  // the pinned block sits at the TOP of the list; normally it sits at the
  // BOTTOM. Row index IS priority, so this is which end the winner is on.
  [[nodiscard]] bool pinned_at_top() const { return conflict_order_reversed_; }

  void set_conflict_pairs(const QMap<QString, ConflictPairs> &pairs);
  [[nodiscard]] const QMap<QString, ConflictPairs> &conflict_pairs() const {
    return conflict_pairs_;
  }
  [[nodiscard]] bool has_conflicts_within_separator(const QString &mod_id) const;
  // The mod ids whose conflicts are highlighted (row tint + scrollbar marks).
  // Multi-select: the union of conflict partners across ALL selected mods
  // (MO2 refreshMarkersAndPlugins parity). Empty set clears the highlight.
  void set_selected_mods(const QSet<QString> &ids);
  // Mark mods owning a plugin selected in the plugins list (MO2's
  // "Mod contains selected file" highlight). Rows render modlist_contains_file
  // and feed the scrollbar marks. Empty set clears.
  void set_highlighted_mods(const QSet<QString> &ids);
  void set_overwrite_path(const QString &path);
  [[nodiscard]] QString overwrite_path() const { return overwrite_path_; }
  void ensure_merged_present();

signals:
  void mod_list_changed();
  void fold_state_changed();
  // Emitted by setData(Qt::EditRole) on the Name column. The window handler
  // performs the disk rename (folder rename + metadata); on failure it must
  // restore the row and emit dataChanged so the editor is reverted.
  void rename_requested(int row, const QString &name);

private:
  std::function<bool()> toggle_guard_;
  void ensure_overwrite_present();
  // Reposition the Overwrite/MERGED pseudo-mods to the dominant end (bottom
  // for normal priority, top for conflict-reversed games). Called by
  // reset_with_order so every load/sort path inherits correct pinning even
  // when a caller inserted the rows themselves.
  void pin_pinned_rows();
  [[nodiscard]] QString compute_separator_flags(int row) const;
  // Appends to `out` the union of the badge icons carried by the mods in the
  // band that starts at `row` (every row up to the next separator). Backs
  // Settings > Mod List > Collapsible Separators > "flags": a folded separator
  // row shows what is inside it. The badges are the same ones a mod row draws
  // from its own entry, so the two never disagree.
  void band_flag_badges(int row, QList<QIcon> &out) const;
  void content_icons_and_tips(int row, QList<QIcon> &icons,
                              QStringList &tips) const;
  // "Categories: " + every category name, " , " apart (MO2's COL_CATEGORY
  // cell tooltip). Empty when the mod has no categories, which is what MO2
  // returns for an uncategorized mod.
  [[nodiscard]] static QString category_tooltip(const ModEntry &mod);
  // "1 loose file" / "3 loose files" - the conflict cell's counted noun, so
  // the singular and the "loose" qualifier are decided in one place.
  [[nodiscard]] static QString loose_files(int count);
  // Conflict-highlight color for a mod id: red (modlist_overwriting_loose)
  // when some selected mod loses to it, green (modlist_overwritten_loose)
  // when some selected mod wins over it, invalid otherwise. Red wins over
  // green (MO2 markerColor precedence: overwritten > overwrite).
  [[nodiscard]] QColor conflict_highlight_color(const QString &id) const;
  // Vendor badge for a mod's source_type (via engine::vendor_icon_key), or
  // null for unknown/empty sources.
  [[nodiscard]] QIcon source_icon(const QString &source_type) const;
  // Whether the Version cell shows the update badge: the engine's verdict
  // AND the user not having silenced that exact version. Delegates to the
  // engine's update_visible() rather than re-implementing the rule.
  [[nodiscard]] bool shows_update(const ModEntry &mod) const;
  // Every badge the Source column wears for a mod: the download source's
  // vendor icon (when one resolves) plus the git badge when the mod is a git
  // working copy. Order is download source first, then git. A null icon is
  // never added, so an unresolvable key (a GitLab remote before git.ico
  // exists) degrades to "no icon" rather than a broken one.
  [[nodiscard]] QList<QIcon> source_icons(const ModEntry &mod) const;
  // Whether row's parent_id chain reaches ancestor_id (row is in the
  // ancestor's subtree). Cycle-guarded. Used by fold scopes, nesting_depth,
  // the drop cycle guard and sanitize_parent_links.
  [[nodiscard]] bool is_descendant_of(int row, const QString &ancestor_id) const;
  // Full fold-hidden set: Pass A (folded separator band scopes, nesting-aware
  // scope end) + Pass B (folded mod subtrees). Shared by apply_fold_state and
  // is_row_fold_hidden so both see exactly the same decision.
  [[nodiscard]] QVector<bool> compute_fold_hidden() const;

  QVector<ModEntry> mods_;
  // Per-row filter verdict (see set_filter_visible). Refreshed by
  // apply_mod_filter, which runs on every mod_list_changed, so it never goes
  // stale across model mutations.
  QVector<bool> filter_visible_;
  QVector<bool> view_visible_;
  // Cached fold-hidden verdict (compute_fold_hidden is O(n^2)); refreshed
  // lazily. See is_row_fold_hidden / apply_fold_state.
  mutable QVector<bool> fold_hidden_cache_;
  mutable bool fold_hidden_cache_dirty_ = true;
  QIcon overwrite_icon_;
  QIcon overwritten_icon_;
  QIcon mixed_icon_;
  QIcon redundant_icon_;
  QIcon hidden_icon_;
  QIcon fomod_icon_;
  QIcon root_override_icon_;
  QIcon invalid_icon_;
  QIcon empty_icon_;
  // Mirror/backup badges (Workspace-0pi5): merge (mirrored, source present)
  // and plugin-warning (mirrored, source missing).
  QIcon mirror_icon_;
  QIcon mirror_missing_icon_;
  // plugin-warning, shown when this row's enable state could not be written
  // to disk. The tooltip carries the reason verbatim.
  QIcon toggle_error_icon_;
  // Version-column badge for a Nexus mod with an update waiting. MO2 draws
  // the same thing in the same column (ModListVersionDelegate::paint,
  // modlistversiondelegate.cpp:44, drawing :/MO/gui/update_available); the
  // asset already ships in both bundled icon packs under this key.
  QIcon update_icon_;
  // source icon-key ("nexusmods", "loverslab", "steam", "moddb") -> badge.
  QHash<QString, QIcon> vendor_icons_;
  struct ContentMeta {
    int id = 0;
    QString name;
    QIcon icon;
    bool filter_only = false;
  };
  QVector<ContentMeta> content_catalog_;
  QAbstractItemView *mod_view_  = nullptr;
  bool conflict_order_reversed_ = false;
  bool uses_merged_             = false;
  bool nesting_enabled_         = false;
  // A row has descendants iff at least one child points to it. Rebuild
  // once per structural change, not once for every fold icon Qt requests.
  mutable QSet<QString> parent_ids_;
  mutable bool parent_ids_dirty_ = true;
  QSet<QString> selected_mod_ids_;
  QSet<QString> selected_winners_;
  QSet<QString> selected_losers_;
  // Ids a selected separator's band conflicts with (Collapsible Separators >
  // "from separators"); empty when no separator is selected or the setting is
  // off. Rebuilt by set_selected_mods().
  QSet<QString> separator_partners_;
  // Separator id temporarily opened by a drag hover; empty when none. Consulted
  // by compute_fold_hidden() on top of the persisted `folded` flag.
  QString hover_expanded_separator_;
  QSet<QString> highlighted_mods_;
  QMap<QString, ConflictPairs> conflict_pairs_;
  QString overwrite_path_;
  QSet<QString> dirty_priority_ids_;
  // id -> row cache. Parent-chain walks (nesting_depth, is_descendant_of) and
  // every id-based mutator used to scan mods_ linearly per hop, which made
  // rebuild_ranks (nesting_depth for every row) and move_mod (is_descendant_of
  // for every row) O(N^2) on each reorder. The cache is never trusted blindly:
  // a hit is verified against mods_[row].id, and a miss (new, removed or moved
  // id) rebuilds it once in O(N), so a stale cache can only cost a rebuild,
  // never a wrong answer - no mutation site has to remember to invalidate it.
  mutable QHash<QString, int> row_index_;
};

// Backward-compat alias
using ModListModel = ModList;

}  // namespace ui
