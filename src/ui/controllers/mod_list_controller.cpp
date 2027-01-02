#include "ui/controllers/mod_list_controller.h"
#include "engine/deploy/deploy_utils.h"
#include "engine/plugin_host/diagnostics_registry.h"
#include "engine/plugin_host/hook_registry.h"
#include "engine/plugin_host/plugin_loader.h"
#include "engine/profile/profile_creation.h"
#include "engine/source/nexus/auth.h"
#include "platform/platform.h"
#include "ui/main_window/source_update_worker.h"
#include "ui/controllers/downloads_controller.h"
#include "ui/controllers/launch_controller.h"
#include "ui/controllers/mod_actions.h"
#include "ui/controllers/mod_context_menu.h"
#include "ui/controllers/backup_actions.h"
#include "ui/controllers/overwrite_controller.h"
#include "ui/controllers/queue_controller.h"
#include "ui/controllers/settings_controller.h"
#include "ui/settings/categories_dialog.h"
#include <QSplitter>
#include <filesystem>

#include <QActionGroup>
#include <QApplication>
#include <QColorDialog>
#include <QDateTime>
#include <QDesktopServices>
#include <QFile>
#include <QFileDialog>
#include <QFileInfo>
#include <QHBoxLayout>
#include <QInputDialog>
#include <QItemSelectionModel>
#include <QLCDNumber>
#include <QMenu>
#include <QMessageBox>
#include <QPalette>
#include <QRegularExpression>
#include <QScopedValueRollback>
#include <QSet>
#include <QFutureWatcher>
#include <QPromise>
#include <QScrollBar>
#include <QSignalBlocker>
#include <QTableWidget>
#include <QTimer>
#include <QEventLoop>
#include <QCoreApplication>
#include <QThreadPool>
#include <QVBoxLayout>
#include <algorithm>
#include <limits>
#include <fstream>
#include <iterator>
#include <optional>
#include <set>
#include <sstream>
#include <utility>

#include "engine/events/event_bus.h"
#include "engine/instance/instance.h"
#include "engine/instance/instance_utils.h"
#include "engine/instance/toml_utils.h"
#include "engine/log/logger.h"
#include "engine/trace/trace_recorder.h"
#include "engine/util/fs_utils.h"
#include "engine/game/detect/mod_scanner.h"
#include "engine/game/esp/plugin_database.h"
#include "engine/game/registry/game_features/game_feature_registry.h"
#include "engine/game/registry/game_knowledge.h"
#include "engine/index/conflict_engine.h"
#include "engine/mod/meta/categories.h"
#include "engine/mod/meta/mod_meta.h"
#include "engine/mod/meta/priority_store.h"
#include "engine/profile/safe_write_file.h"
#include "engine/mod/overwrite/overwrite_utils.h"
#include "engine/plugin_host/category_factory.h"
#include "engine/plugin_host/plugin_loader.h"
#include "engine/theme/theme_manager.h"
#include "engine/profile/profile.h"
#include "engine/profile/profile_creation.h"
#include "engine/profile/profile_switching.h"
#include "engine/sort/sorter/interface.h"
#include "engine/sort/sorter/registry.h"
#include "engine/source/git/git_info.h"
#include "engine/source/loverslab/provider.h"
#include "engine/source/modpub/provider.h"
#include "engine/source/nexus/provider.h"
#include "engine/source/managed_games.h"
#include "engine/uri/router.h"
#include "engine/source/registry.h"
#include "ui/main_window/conflict_scan_worker.h"
#include "ui/main_window/loot_sort_worker.h"
#include "ui/main_window/mod_scan_worker.h"
#include <nlohmann/json.hpp>
#include <QPromise>
#include <QFutureWatcher>
#include <QSignalBlocker>
#include "ui/main_window/plugin_db_load_worker.h"
#include "ui/modinfo/mod_info_data.h"
#include "ui/modinfo/mod_info_dialog.h"
#include "ui/panels/tab_panels.h"
#include "ui/preview/preview_window.h"
#include "ui/profile/profile_manager_dialog.h"
#include "ui/settings/settings.h"
#include "ui/widgets/web_link.h"
#include "ui/theme/icon_manager.h"
#include "ui/widgets/category_filter_panel.h"
#include "ui/widgets/column_toggle_header.h"
#include "ui/widgets/exec_controls_bar.h"
#include "ui/widgets/file_dialog_memory.h"
#include "ui/widgets/list_dialog.h"
#include "ui/widgets/loot_report_dialog.h"
#include "ui/widgets/mod_filter_bar.h"
#include "ui/widgets/mod_list_model.h"
#include "ui/widgets/mod_list_sort_proxy.h"
#include "ui/widgets/mod_table_view.h"
#include "ui/widgets/profile_bar.h"
#include "ui/widgets/right_panel.h"
#include "ui/widgets/status_bar.h"

namespace ui {

namespace {

void apply_scanned_source(ModList *model, const QString &id,
                          const engine::ScannedMod &mod) {
  // External separators have the same ownership rules as ordinary mods.
  if (!mod.content_dir.empty())
    model->set_content_dir(id, QString::fromStdString(mod.content_dir.string()));
  if (mod.is_mirrored || !mod.mirror_source_path.empty())
    model->set_mirror_info(id, mod.is_mirrored, mod.mirror_source_missing,
                           QString::fromStdString(mod.mirror_source_path));
}

  // Mod row for `id` when it names a real folder-backed mod, else nullptr.
  // Shared by the plugins-tab double-click handlers (Workspace-aon) so Mod
  // Info and folder reveal agree on what an owner id may open: a phantom row
  // (Overwrite / MERGED / game-native, Workspace-pmrh) and a separator have no
  // mod folder, so a plugin owned by one does nothing. The returned pointer
  // stays valid only until the model is reshaped - use it before any call that
  // can rebuild the list.
  const ModEntry *openable_mod_row(const ModList *model, const QString &id) {
    if (!model || id.isEmpty())
      return nullptr;
    for (const auto &mod : model->mods()) {
      if (mod.id == id)
        return (is_phantom_row(mod) || mod.is_separator) ? nullptr : &mod;
    }
    return nullptr;
  }

  bool write_separator_color_file(const std::filesystem::path &mod_dir,
                                  const QString &color) {
    auto meta_path = mod_dir / "meta.ini";
    engine::ModMeta meta;
    if (std::filesystem::exists(meta_path)) {
      std::ifstream f(meta_path);
      if (f) {
        std::string content((std::istreambuf_iterator<char>(f)),
                            std::istreambuf_iterator<char>());
        meta.parse(content);
      }
    }

    const bool had_color = !meta.get("General", "color").empty();

    if (color.isEmpty()) {
      if (!had_color)
        return true;  // nothing stored - nothing to clear
      // Rebuild the meta without the color key (ModMeta has no remove).
      engine::ModMeta rebuilt;
      for (const auto &section : meta.sections()) {
        for (const auto &key : meta.keys(section)) {
          if (section == "General" && key == "color")
            continue;
          rebuilt.set(section, key, meta.get(section, key));
        }
      }
      if (rebuilt.sections().empty()) {
        std::error_code ec;
        std::filesystem::remove(meta_path, ec);
        return true;
      }
      return engine::profile::safe_write_file(meta_path, rebuilt.serialize());
    }

    meta.set("General", "color", color.toStdString());
    return engine::profile::safe_write_file(meta_path, meta.serialize());
  }

  // Per-row UI state persisted in the mod's in-folder meta.ini
  // ({instance_root}/mods/{folder_name}/meta.ini, [GameModManager] section):
  // folded (tree-view collapse) and parent_id (visual-nesting link; absent =
  // top-level). The in-folder file is the single source of truth for these
  // fields; instance.toml's legacy folded_separators/folded_mods/mod_parents
  // are only a one-release read-compat fallback (migrated in on load).
  struct SidecarUiState {
    bool has_folded = false;
    bool folded     = false;
    bool has_parent = false;
    QString parent_id;
  };

  SidecarUiState sidecar_ui_state(const engine::ModMeta &meta) {
    SidecarUiState out;
    for (const auto &key : meta.keys("GameModManager")) {
      if (key == "folded") {
        out.has_folded = true;
        out.folded     = meta.get("GameModManager", "folded") == "true";
      } else if (key == "parent_id") {
        auto v = meta.get("GameModManager", "parent_id");
        if (!v.empty()) {
          out.has_parent = true;
          out.parent_id  = QString::fromStdString(v);
        }
      }
    }
    return out;
  }

  std::vector<QStringList> parse_csv(const QByteArray &data) {
    std::vector<QStringList> rows;
    const QString text = QString::fromUtf8(data);
    QStringList current;
    QString field;
    bool in_quotes = false;
    for (int i = 0; i < text.size(); ++i) {
      const QChar c = text[i];
      if (in_quotes) {
        if (c == '"') {
          if (i + 1 < text.size() && text[i + 1] == '"') {
            field += '"';
            ++i;
          } else {
            in_quotes = false;
          }
        } else {
          field += c;
        }
      } else if (c == '"') {
        in_quotes = true;
      } else if (c == ',') {
        current << field;
        field.clear();
      } else if (c == '\n') {
        current << field;
        rows.push_back(current);
        current.clear();
        field.clear();
      } else if (c != '\r') {
        field += c;
      }
    }
    if (!field.isEmpty() || !current.isEmpty()) {
      current << field;
      rows.push_back(current);
    }
    return rows;
  }

  QString csv_escape(const QString &field) {
    if (!field.contains(',') && !field.contains('"') && !field.contains('\n'))
      return field;
    QString quoted = field;
    quoted.replace("\"", "\"\"");
    return "\"" + quoted + "\"";
  }

  // Converts a legacy absolute toolbar-shortcut pin to a game-relative path
  // (Issue #34 schema migration). Returns the input unchanged when it is not
  // absolute, cannot be resolved relative to the game dir, or escapes the game
  // dir (e.g. /usr/bin/dolphin) - such pins keep the absolute form and launch
  // path-only.
  QString to_game_relative_path(const std::filesystem::path &game_dir,
                                const QString &path) {
    if (path.isEmpty() || game_dir.empty() || !QFileInfo(path).isAbsolute())
      return path;
    std::error_code ec;
    auto canon_game = std::filesystem::weakly_canonical(game_dir, ec);
    auto base       = (ec || canon_game.empty()) ? game_dir : canon_game;
    auto canon_full = std::filesystem::weakly_canonical(path.toStdString(), ec);
    if (ec || canon_full.empty())
      return path;
    auto rel = std::filesystem::relative(canon_full, base, ec);
    if (ec || rel.empty() || rel.begin()->string() == "..")
      return path;
    return QString::fromStdString(rel.generic_string());
  }

}  // anonymous namespace

ModListController::ModListController(MainWindow *w, QObject *parent)
    : QObject(parent), w_(w) {
  // Initialize the extracted sub-controllers.
  mod_store_   = std::make_unique<ModStore>(w);
  mod_actions_ = std::make_unique<ModActions>(w);
  mod_actions_->set_mod_store(mod_store_.get());
  // A debounced priority write must not be lost on quit.
  connect(qApp, &QCoreApplication::aboutToQuit, this,
          [this]() { sync_priorities_now(); });
  mod_actions_->set_sync_mod_enable_batch([this](const QStringList &ids, bool enabled) {
    sync_mod_enable_batch(ids, enabled);
  });
  mod_actions_->set_refresh_data_tab([this]() {
    refresh_data_tab();
  });
  mod_actions_->set_apply_mod_filter([this]() {
    apply_mod_filter();
  });
  mod_actions_->set_to_source_row([this](const QModelIndex &idx) {
    if (!w_->sort_proxy_)
      return idx.row();
    return w_->sort_proxy_->mapToMods(idx).row();
  });
  mod_actions_->set_load_mods_from_game([this]() {
    load_mods_from_game();
  });

  mod_context_menu_ = std::make_unique<ModContextMenu>(w, mod_actions_.get());
  mod_context_menu_->set_on_data_mod_info([this](const QString &mod_id, int tab) {
    on_data_mod_info(mod_id, tab);
  });
  mod_context_menu_->set_source_visit_info(
      [this](const QString &source_type, const QString &source_id,
             const QString &page_url) -> SourceVisitInfo {
        return source_visit_info(source_type, source_id, page_url);
      });

  // Backup / restore points for the load order and the mod list
  // The reloads stay here because this controller owns the
  // plugin database, the mod model and the counter.
  backup_actions_ = std::make_unique<BackupActions>(w, this);
  backup_actions_->set_reload_load_order([this]() {
    // Re-read the profile from the restored files and repopulate, the same
    // path refresh_plugins_tab() runs at load time.
    //
    // write_back=false is load-bearing here. After a PARTIAL restore the files
    // that did not restore are exactly the ones load_profile cannot apply, and
    // the default path re-derives them and WRITES them back - silently undoing
    // the "not written" the report just promised about those files.
    // The explicit restore supersedes the old in-memory order.
    pending_plugin_saves_.erase(w_->profiles_dir_path() / w_->current_profile_name_);
    refresh_plugins_tab(false);
  });
  backup_actions_->set_reload_mod_list([this]() {
    if (!w_->active_profile_)
      return;
    // NOT apply_profile_mod_states(): that starts with write_modlist_now(),
    // which would overwrite the modlist.txt we just restored with the stale
    // in-memory list. The pending write is already cancelled by BackupActions.
    std::vector<std::string> known_mods;
    std::vector<std::string> foreign_mods;
    for (const auto &m : w_->mod_model_->mods()) {
      if (m.is_separator || m.is_overwrite || m.is_merged)
        continue;
      known_mods.push_back(m.id.toStdString());
      if (m.is_game_native)
        foreign_mods.push_back(m.id.toStdString());
    }
    w_->active_profile_->refresh_mod_status(known_mods, foreign_mods);
    load_mods_from_game();
    update_mod_count_label();
  });
}

void ModListController::setup_mod_list(QVBoxLayout *left_layout) {
  w_->profile_bar_ = new ProfileBar(w_);
  left_layout->addWidget(w_->profile_bar_);

  connect(w_->profile_bar_, &ProfileBar::create_separator_clicked, this, [this]() {
    create_separator();
  });
  connect(w_->profile_bar_, &ProfileBar::create_empty_mod_clicked, this, [this]() {
    create_empty_mod();
  });

  connect(w_->profile_bar_, &ProfileBar::profile_changed, this,
          [this](const QString &profile) {
            switch_profile(profile);
          });
  connect(w_->profile_bar_, &ProfileBar::manage_profiles_requested, this, [this]() {
    open_profile_manager();
  });

  connect(w_->profile_bar_, &ProfileBar::open_folder_requested, this,
          &ModListController::open_folder);
  connect(w_->profile_bar_, &ProfileBar::export_modlist_clicked, this, [this]() {
    export_modlist();
  });
  connect(w_->profile_bar_, &ProfileBar::import_modlist_clicked, this, [this]() {
    import_modlist();
  });

  w_->mod_model_ = new ModList(w_);
  w_->mod_model_->set_toggle_guard([w = w_]() {
    return !w->loading_ && w->knowledge_ && w->active_profile_ &&
           !w->current_game_id_.empty() && !w->current_game_dir_.empty() &&
           !w->knowledge_->get(w->current_game_id_, "mods_subpath", "").empty();
  });
  w_->mod_view_  = new ModView(w_);
  w_->mod_view_->setObjectName(QStringLiteral("modList"));  // MO2's name
  w_->mod_view_->set_mod_list(w_->mod_model_);
  w_->sort_proxy_ = new ModListSortProxy(w_->mod_model_, w_);
  w_->mod_view_->setModel(w_->sort_proxy_);
  // A plugin puts its tree under the sort proxy (and takes it out again):
  // what folding hides depends on which of the two owns the tree.
  // A plugin's tree also needs its levels indented under the name, which is
  // where MO2 draws them; GMM's own list is flat.
  connect(w_->sort_proxy_, &QAbstractProxyModel::sourceModelChanged, this,
          [this]() {
            const bool tree = w_->sort_proxy_->sourceModel() != w_->mod_model_;
            w_->mod_view_->setTreePosition(tree ? ModList::Name : -1);
            w_->mod_view_->setIndentation(tree ? 20 : 0);
            // The tree brings its own arrows.
            w_->mod_view_->header()->setSectionHidden(ModList::Fold, tree);
          });
  connect(w_->sort_proxy_, &QAbstractProxyModel::sourceModelChanged, this,
          [this]() { apply_mod_filter(); }, Qt::QueuedConnection);
  connect(w_->mod_model_, &ModList::fold_state_changed, w_->sort_proxy_, [this]() {
    if (w_->sort_proxy_)
      w_->sort_proxy_->invalidate();
  });
  connect(w_->mod_model_, &ModList::mod_list_changed, w_->sort_proxy_, [this]() {
    if (w_->sort_proxy_)
      w_->sort_proxy_->rebuild_ranks();
  });
  connect(w_->sort_proxy_, &ModListSortProxy::drag_refused, w_, [this]() {
    QMessageBox::warning(w_->mod_view_, tr("Drag and Drop"),
                         tr("Drag&Drop is only supported when sorting by "
                            "priority"));
  });

  // Highlight conflicting mods on selection + populate ConflictsTab
  connect(w_->mod_view_->selectionModel(), &QItemSelectionModel::currentChanged, this,
          [this](const QModelIndex &current, const QModelIndex & /*previous*/) {
            if (!current.isValid()) {
              w_->mod_model_->set_selected_mods({});
              refresh_conflicts_tab();
              return;
            }
            const auto &mods  = w_->mod_model_->mods();
            const int src_row = w_->sort_proxy_
                                    ? w_->sort_proxy_->mapToMods(current).row()
                                    : current.row();
            if (src_row >= 0 && src_row < mods.size() && !mods[src_row].is_separator &&
                !mods[src_row].is_overwrite) {
              auto &selected = mods[src_row];
              w_->mod_model_->set_selected_mods({selected.id});
            } else {
              w_->mod_model_->set_selected_mods({});
            }
            // Pushes to the ConflictsTab when it is built; no-op while the
            // tab is still a lazy placeholder (Workspace-j6ty).
            refresh_conflicts_tab();
          });

  // Mod selection -> highlight the mod's plugins in the plugins list
  // (union across multi-selection, MO2's highlightPlugins parity).
  connect(w_->mod_view_->selectionModel(), &QItemSelectionModel::selectionChanged, this,
          &ModListController::on_mod_selection_changed);

  // Alternating row colors follow the system palette's AlternateBase (no
  // custom bake: a setPalette() here would freeze the view and its children
  // against system Light<->Dark switches).

  // Sync checkbox toggles to filesystem (disable.it)
  connect(
      w_->mod_model_, &QAbstractItemModel::dataChanged, this,
      [this](const QModelIndex &topLeft, const QModelIndex &bottomRight,
             const QVector<int> &roles) {
        (void)bottomRight;
        if (roles.contains(Qt::CheckStateRole) && topLeft.column() == ModList::Name) {
          // The id is the model row's entry, NOT the Name cell's EditRole:
          // EditRole carries the display name (Isaac's metadata.xml title,
          // MO2's [General] name), and every consumer downstream keys on the
          // folder name - the content_dir lookup, resolve_mod_folder, the
          // profile modlist and the deferred queue. Feeding the display name
          // in resolved no folder at all and silently dropped the toggle.
          const int row       = topLeft.row();
          const auto &entries = w_->mod_model_->mods();
          if (row < 0 || row >= static_cast<int>(entries.size()))
            return;
          bool enabled =
              w_->mod_model_->data(topLeft, Qt::CheckStateRole).toInt() == Qt::Checked;
          if (!updating_checkbox_)
            sync_mod_enable_state(entries[static_cast<size_t>(row)].id, enabled);

          // Update the mod-list counter (enabled / total)
          update_mod_count_label();
        }
      });

  // Counter follows add/remove/move/load (mod_list_changed fires once per
  // structural change; toggles are covered by the dataChanged handler above).
  connect(w_->mod_model_, &ModList::mod_list_changed, this, [this]() {
    update_mod_count_label();
  });

  // Sync priority rewrites to metadata files after reorder; plugin discovery
  // for the Plugins tab follows any mod-list change (install/remove/toggle).
  connect(w_->mod_model_, &ModList::mod_list_changed, this, [this]() {
    sync_priorities();
    refresh_plugins_tab();
    // A reorder changes conflict winners and a toggle changes the enabled
    // set - both arrive here (ModList emits mod_list_changed for either),
    // so schedule a debounced rescan (Workspace-x78q). Without this,
    // conflicts stay stale after moving mods: for external-dir games
    // (Isaac) the priority write lands in game_dir/mods/, which the cache
    // quick token cannot see, and no other path rescans. Guarded while
    // loading: the load path issues its own recompute once the model is
    // complete (fold toggles also land here and harmlessly coalesce into
    // the same debounced scan).
    if (!w_->loading_)
      recompute_conflicts();
  });

  // Save order on every model change
  connect(w_->mod_model_, &ModList::mod_list_changed, this, [this]() {
    if (w_->loading_)
      return;
    save_order();
    sync_separator_ids();
    // Persist per-mod UI state (folded + parent_id) to the manager sidecar.
    // Covers fold toggles, nesting drops, parent renames (the model cascades
    // children's parent_id, this rewrites their sidecars) and deletes (the
    // model detaches children, this clears their sidecar parent_id).
    sync_mod_ui_state();
    apply_mod_filter();
  });

  // Inline rename (MO2 renameMod): the handler renames the folder on disk
  // and updates the row in place; on failure it reverts the editor.
  connect(w_->mod_model_, &ModList::rename_requested, this,
          [this](int row, const QString &name) {
            apply_rename(row, name);
          });

  // Fold/unfold on the Fold column ONLY (the dedicated arrow cell, left of
  // Name). Clicks anywhere else on the separator row - including the whole
  // Name cell - must not fold. A separator with no content to hide shows an
  // empty Fold cell and its click is a dead no-op too. With nesting enabled
  // a mod with children folds the same way (hides its subtree).
  connect(w_->mod_view_, &QTreeView::clicked, this, [this](const QModelIndex &idx) {
    if (!idx.isValid() || idx.column() != ModList::Fold)
      return;
    const int row =
        w_->sort_proxy_ ? w_->sort_proxy_->mapToMods(idx).row() : idx.row();
    if (row < 0 || row >= w_->mod_model_->mods().size())
      return;
    if (!w_->mod_model_->has_content(row))
      return;

    toggle_separator(idx, row);
  });

  // With a plugin's separator tree in the model the view does the folding;
  // keep the arrow and the saved fold state in step with it.
  const auto follow_tree = [this](const QModelIndex &idx, bool expanded) {
    if (w_->sort_proxy_->sourceModel() == w_->mod_model_)
      return;
    const int row = w_->sort_proxy_->mapToMods(idx).row();
    if (row < 0 || row >= w_->mod_model_->mods().size())
      return;
    // Later: the view is in the middle of changing its layout.
    QTimer::singleShot(0, this, [this, id = w_->mod_model_->mods()[row].id,
                                 expanded]() {
      const int now = w_->mod_model_->row_of(id);
      if (now >= 0 && w_->mod_model_->mods()[now].folded == expanded)
        w_->mod_model_->set_folded(now, !expanded);
    });
  };
  connect(w_->mod_view_, &QTreeView::expanded, this,
          [follow_tree](const QModelIndex &idx) { follow_tree(idx, true); });
  connect(w_->mod_view_, &QTreeView::collapsed, this,
          [follow_tree](const QModelIndex &idx) { follow_tree(idx, false); });

  // Double-clicking the Overwrite row opens the shared info dialog (MO2's
  // default-action behavior for the Overwrite entry). Mod rows map the
  // clicked column to a Mod Info tab (MO2's modlistview.cpp double-click,
  // see mod_info_tab_for_column): Conflicts/Flags -> Conflicts,
  // Category -> Categories, Source/SourceId/Version -> Source (GMM rename
  // of MO2's Nexus tab), anything else -> last-used tab. GMM has no
  // Notes/Game/Mod-ID columns, so those MO2 mappings have no target here.
  // Double-clicking a separator toggles its fold (MO2 parity), same as the
  // Fold-column arrow click above. Shift+Double-Click (MO2 parity) opens
  // the mod's source page in the default browser instead of the Mod Info
  // dialog; rows without a resolvable source (Overwrite, separators,
  // game-native, unknown source) do nothing. A double-click within
  // QApplication::doubleClickInterval() of a Name-checkbox toggle is
  // swallowed by the anti-bounce guard (Workspace-8fy, tracked view-side
  // in ModView so programmatic toggles never arm it).
  connect(w_->mod_view_, &QTreeView::doubleClicked, this,
          [this](const QModelIndex &idx) {
            if (!idx.isValid())
              return;
            // Anti-bounce: the second half of a checkbox aim, not an open
            // request.
            if (w_->mod_view_->checkbox_toggle_recent())
              return;
            const int row =
                w_->sort_proxy_ ? w_->sort_proxy_->mapToMods(idx).row() : idx.row();
            if (row < 0 || row >= w_->mod_model_->mods().size())
              return;
            const auto &entry = w_->mod_model_->mods()[row];

            if (QApplication::keyboardModifiers() & Qt::ShiftModifier) {
              if (!entry.is_overwrite && !entry.is_separator && !entry.is_game_native) {
                auto src = source_visit_info(entry.source_type, entry.source_id,
                                             entry.source_page_url);
                if (!src.url.isEmpty())
                  WebLink::open(src.url);
              }
              return;
            }

            if (entry.is_overwrite) {
              w_->overwrite_->show_overwrite_info_dialog();
              return;
            }
            if (entry.is_separator) {
              if (w_->mod_model_->has_content(row)) {
                toggle_separator(idx, row);
              }
              return;
            }
            if (entry.is_game_native)
              return;

            on_data_mod_info(entry.id, mod_info_tab_for_column(idx.column()));
          });

  // MO2 parity: Ctrl+Double-Click opens the OS file explorer at the mod's
  // folder (ModView::ctrl_double_clicked). Regular mods open their
  // folder in the instance mods dir; the Overwrite row opens the Overwrite
  // dir. Foreign/unmanaged (game-native) rows, separators and MERGED do
  // nothing.
  connect(w_->mod_view_, &ModView::ctrl_double_clicked, this,
          [this](const QModelIndex &idx) {
            if (!idx.isValid())
              return;
            const int row =
                w_->sort_proxy_ ? w_->sort_proxy_->mapToMods(idx).row() : idx.row();
            if (row < 0 || row >= w_->mod_model_->mods().size())
              return;
            const auto &entry = w_->mod_model_->mods()[row];
            if (entry.is_separator || entry.is_merged || entry.is_game_native)
              return;

            std::filesystem::path folder;
            if (entry.is_overwrite) {
              folder = w_->overwrite_dir_path();
            } else {
              const auto mods_subpath =
                  w_->knowledge_
                      ? w_->knowledge_->get(w_->current_game_id_, "mods_subpath", "")
                      : "";
              folder = w_->resolve_mod_folder(entry.id.toStdString(), mods_subpath,
                                              entry.content_dir.toStdString());
            }
            if (folder.empty())
              return;
            QDesktopServices::openUrl(
                QUrl::fromLocalFile(QString::fromStdString(folder.string())));
          });

  // Drag-and-drop archives onto the mod list to install manually
  connect(w_->mod_view_, &ModView::files_dropped, this,
          [this](const QStringList &paths) {
            w_->route_dropped_files(paths);
          });

  // Drag-and-drop files/folders out of the Overwrite info dialog onto a mod
  // row moves them into that mod (MO2's drop-to-mod).
  connect(w_->mod_view_, &ModView::overwrite_files_dropped, this,
          [this](const QStringList &paths, int mod_row) {
            w_->overwrite_->move_dropped_overwrite_files(paths, mod_row);
          });

  auto *mod_header = new ColumnToggleHeaderView(Qt::Horizontal, w_->mod_view_);
  mod_header->set_column_labels({"", "Name", "Conflicts", "Flags", "Category", "Source",
                                 "Source ID", "Version", "Installation", "Changed",
                                 "Priority"});
  mod_header->set_section_tooltips(ModList::header_tooltips());
  w_->mod_view_->setHeader(mod_header);
  w_->mod_header_ = mod_header;

  mod_header->setStretchLastSection(false);
  mod_header->setSectionsMovable(true);
  // The Fold arrow column is pinned to the left edge: fixed 24px cell,
  // always visible, and re-snapped to visual index 0 if the user tries to
  // drag another column past it (the arrow must stay aligned to the edge).
  mod_header->setSectionResizeMode(ModList::Fold, QHeaderView::Fixed);
  mod_header->resizeSection(ModList::Fold, 24);
  mod_header->setSectionResizeMode(ModList::Name, QHeaderView::Stretch);
  for (int c = ModList::Conflicts; c < ModList::ColumnCount; ++c)
    mod_header->setSectionResizeMode(c, QHeaderView::Interactive);
  mod_header->resizeSection(ModList::Conflicts, 80);
  mod_header->resizeSection(ModList::Flags, 80);
  mod_header->resizeSection(ModList::Category, 120);
  mod_header->resizeSection(ModList::Source, 40);
  mod_header->resizeSection(ModList::SourceId, 70);
  mod_header->resizeSection(ModList::Version, 80);
  mod_header->resizeSection(ModList::Installation, 90);
  mod_header->resizeSection(ModList::Changed, 90);
  mod_header->resizeSection(ModList::Priority, 60);

  // The Name and Fold columns can never be hidden (the context menu shows
  // them checked + disabled). Persist user visibility toggles per instance;
  // the restore happens on scan finish when the instance name is known.
  // Column sorting (MO2 semantics) via the proxy. Fold clicks are ignored.
  mod_header->setSortIndicatorShown(true);
  mod_header->setSectionsClickable(true);
  connect(mod_header, &QHeaderView::sectionClicked, this,
          [this, mod_header](int logical) {
            if (logical == ModList::Fold)
              return;
            if (!w_->sort_proxy_)
              return;
            Qt::SortOrder order = Qt::AscendingOrder;
            if (w_->sort_proxy_->sort_column() == logical &&
                w_->sort_proxy_->display_order() == Qt::AscendingOrder)
              order = Qt::DescendingOrder;
            mod_header->setSortIndicator(logical, order);
            w_->sort_proxy_->sort(logical, order);
          });
  // default indicator
  mod_header->setSortIndicator(ModList::Priority, Qt::AscendingOrder);

  mod_header->set_locked_section(ModList::Name);
  mod_header->set_locked_section(ModList::Fold);
  connect(mod_header, &ColumnToggleHeaderView::section_toggled, this,
          [this](int logical, bool hidden) {
            if (logical == ModList::Name || logical == ModList::Fold ||
                w_->current_instance_root_.empty())
              return;
            const auto key =
                QString::fromStdString(w_->current_instance_root_.filename().string());
            const auto stored  = Settings::instance().modlist_hidden_columns(key);
            auto hidden_set    = QSet<QString>(stored.cbegin(), stored.cend());
            const QString name = ModList::column_name(logical);
            if (hidden)
              hidden_set.insert(name);
            else
              hidden_set.remove(name);
            Settings::instance().set_modlist_hidden_columns(key, hidden_set.values());
          });

  // A restored header state never keeps the Fold column hidden: only a
  // plugin's tree hides it, while it is up.
  mod_header->setSectionHidden(ModList::Fold, false);

  // Non-negotiable: the Fold arrow column stays at the left edge. Other
  // columns stay draggable, but any drag that displaces Fold from visual
  // index 0 is reverted. The recursive sectionMoved (from moveSection) sees
  // Fold already at 0 and returns, so w_ cannot loop.
  connect(mod_header, &QHeaderView::sectionMoved, this, [mod_header](int, int, int) {
    const int foldLogical = ModList::Fold;
    if (mod_header->visualIndex(foldLogical) == 0)
      return;
    mod_header->moveSection(foldLogical, 0);
  });

  // Category filter panel (MO2 parity): hidden by default; the << / >> toggle
  // in the filter bar shows/hides it. Placed on the LEFT side of the mod list
  // using a horizontal splitter (standard mod-manager UX pattern).
  // The panel restores its own remembered category selection
  // ("Remember filter settings"), so the first apply_mod_filter() below -
  // during the mod load - already reads the restored set.
  w_->category_filter_panel_ = new CategoryFilterPanel(w_);
  w_->category_filter_panel_->hide();
  w_->category_filter_panel_->setMinimumWidth(160);

  // MO2-style digital counter above the mod list showing the enabled mod
  // count only, right-aligned. QLCDNumber gives the seven-segment "lcd"
  // look (same as the plugins-tab counter); colors come from the palette.
  w_->mod_count_enabled_ = make_lcd_counter(w_);
  w_->mod_count_enabled_->setWhatsThis(
      tr("The number of mods enabled in this instance."));
  w_->mod_count_enabled_->display(0);

  // MO2 parks its mod-list backup / restore pair immediately left of the
  // "Active:" counter (mainwindow.ui:326,340); same placement here. Text
  // buttons because ACTIVE_ICONS.txt has no backup/restore key yet.
  auto *mod_backup_button = new QPushButton(tr("Backup"), w_);
  mod_backup_button->setObjectName("modBackupBtn");
  mod_backup_button->setToolTip(tr("Create a backup of the mod list."));
  mod_backup_button->setWhatsThis(
      tr("Write a timestamped copy of modlist.txt next to the live file. The 10 "
         "newest are kept."));
  connect(mod_backup_button, &QPushButton::clicked, this, [this]() {
    backup_actions_->create_mod_list_backup();
  });

  auto *mod_restore_button = new QPushButton(tr("Restore"), w_);
  mod_restore_button->setObjectName("modRestoreBtn");
  mod_restore_button->setToolTip(tr("Restore the mod list from a backup."));
  mod_restore_button->setWhatsThis(tr("Replace the current mod list with one of "
                                      "its backups. The state being replaced is "
                                      "backed up first."));
  connect(mod_restore_button, &QPushButton::clicked, this, [this]() {
    backup_actions_->restore_mod_list_backup();
  });

  auto *count_row = new QHBoxLayout;
  count_row->setContentsMargins(4, 2, 4, 2);
  count_row->addWidget(mod_backup_button);
  count_row->addWidget(mod_restore_button);
  // The stretch sits before the counter, not at the front of the row, so the
  // counter has whitespace in front of it instead of sitting flush against
  // Restore - the same placement the plugins-tab counter gets.
  count_row->addStretch(1);
  // MO2 mainwindow.ui:326 pairs the "Active:" label with the activeMods
  // QLCDNumber, the way mainwindow.ui:880 does for activePlugins. Without it
  // the bare seven-segment number reads as the row count.
  auto *mod_count_label = new QLabel(tr("Active:"), w_);
  count_row->addWidget(mod_count_label);
  count_row->addWidget(w_->mod_count_enabled_);

  auto *mod_list_pane = new QWidget(w_);
  auto *pane_layout   = new QVBoxLayout(mod_list_pane);
  pane_layout->setContentsMargins(0, 0, 0, 0);
  pane_layout->setSpacing(2);
  pane_layout->addLayout(count_row);
  pane_layout->addWidget(w_->mod_view_, 1);

  auto *mod_splitter = new QSplitter(Qt::Horizontal, w_);
  mod_splitter->addWidget(w_->category_filter_panel_);
  mod_splitter->addWidget(mod_list_pane);
  mod_splitter->setStretchFactor(0, 0);
  mod_splitter->setStretchFactor(1, 1);
  mod_splitter->setSizes({220, 800});
  left_layout->addWidget(mod_splitter, 1);

  w_->filter_bar_ = new ModFilterBar(w_);
  left_layout->addWidget(w_->filter_bar_);

  connect(w_->filter_bar_, &ModFilterBar::filter_changed, this, [this]() {
    apply_mod_filter();
  });
  connect(w_->filter_bar_, &ModFilterBar::group_changed, this, [this]() {
    apply_mod_filter();
  });
  connect(w_->filter_bar_, &ModFilterBar::category_panel_toggled,
          w_->category_filter_panel_, &QWidget::setVisible);
  connect(w_->category_filter_panel_, &CategoryFilterPanel::category_filter_changed,
          this, [this]() {
            apply_mod_filter();
          });
  // Special filters and the AND/OR mode: same re-apply, but not persisted as
  // remembered categories (only the category ticks are).
  connect(w_->category_filter_panel_, &CategoryFilterPanel::filters_changed, this,
          [this]() {
            apply_mod_filter();
          });
  connect(w_->category_filter_panel_, &CategoryFilterPanel::edit_categories_clicked,
          this, [this]() {
            // MO2 parity: the Categories dialog edits the global category
            // registry (engine::Category::Factory) and persists it to the
            // instance's categories.dat. On accept the filter tree is rebuilt
            // (the checked set is reset - removed categories can no longer be
            // checked) and the mod filter is re-applied.
            ui::CategoriesDialog dlg(w_->current_instance_root_, w_);
            // Nexus categories are per game, so the dialog is told which
            // domain to ask for rather than working it out itself.
            dlg.set_nexus_domain(
                w_->plugin_loader_
                    ? w_->plugin_loader_->nexus_domain_for(w_->current_game_id())
                    : std::string());
            if (dlg.exec() == QDialog::Accepted) {
              w_->category_filter_panel_->rebuild();
              apply_mod_filter();
            }
          });
}

void ModListController::refresh_profiles() {
  const auto profiles_dir = w_->profiles_dir_path();
  if (profiles_dir.empty())
    return;

  // Ensure the Default profile exists and is initialized. A missing Default
  // directory (or one that is not a directory at all) is bootstrapped with
  // defaults; a directory that exists but is missing required files is
  // repaired in place below.
  {
    const auto default_dir = profiles_dir / "Default";
    if (!std::filesystem::is_directory(default_dir)) {
      if (std::filesystem::exists(default_dir))
        std::filesystem::remove_all(default_dir);
      engine::profile::create_fresh_profile(profiles_dir, "Default", nullptr);
    }
  }

  // Auto-repair every profile directory: create any missing required files
  // (settings.ini, modlist.txt, archives.txt) with sensible defaults instead
  // of failing silently later. repair() never touches existing files, so a
  // partially-populated profile keeps its mod list and settings.
  for (const auto &name : engine::profile::list_profiles(profiles_dir)) {
    engine::profile::ProfileManager profile(profiles_dir / name);
    const auto generated = profile.repair();
    if (!generated.empty()) {
      engine::Logger::instance().info("Repaired profile \"" + name + "\": created " +
                                      std::to_string(generated.size()) +
                                      " missing file(s)");
    }
  }

  QStringList names;
  for (const auto &name : engine::profile::list_profiles(profiles_dir))
    names << QString::fromStdString(name);

  // Resolve the profile to select: the current profile when it still exists,
  // else the saved default profile, else the first profile. The fallback
  // updates current_profile_name_ so the rest of the app (title, plugin DB,
  // mod list) agrees with the selector.
  QString current = QString::fromStdString(w_->current_profile_name_);
  if (!names.contains(current)) {
    const QString def = Settings::instance().default_profile();
    if (!def.isEmpty() && names.contains(def)) {
      current = def;
    } else if (!names.isEmpty()) {
      current = names.first();
    } else {
      current.clear();
    }
    if (!current.isEmpty()) {
      ++w_->launch_context_generation_;
      w_->current_profile_name_ = current.toStdString();
      w_->update_title();
    }
  }
  w_->profile_bar_->set_profiles(names, current);
}

void ModListController::open_profile_manager() {
  const auto profiles_dir = w_->profiles_dir_path();
  if (profiles_dir.empty())
    return;

  ui::ProfileManagerDialog dlg(profiles_dir,
                               QString::fromStdString(w_->current_profile_name_),
                               Settings::instance().default_profile(), w_);
  connect(&dlg, &ProfileManagerDialog::profiles_changed, this, [this]() {
    refresh_profiles();
  });
  connect(&dlg, &ProfileManagerDialog::default_profile_changed, this,
          [](const QString &name) {
            Settings::instance().set_default_profile(name);
          });

  if (dlg.exec() == QDialog::Accepted) {
    const QString selected = dlg.selected_profile();
    if (!selected.isEmpty() &&
        selected != QString::fromStdString(w_->current_profile_name_)) {
      switch_profile(selected);
    }
  }
  refresh_profiles();
}

void ModListController::switch_profile(const QString &profile) {
  if (profile.isEmpty() || profile == QString::fromStdString(w_->current_profile_name_))
    return;

  const auto profiles_dir = w_->profiles_dir_path();
  if (profiles_dir.empty())
    return;

  // Live state snapshot for save_current_profile (MO2's saveCurrentProfile):
  // the in-memory mod list is the source of truth for what's installed.
  engine::profile::ProfileSaveState state;
  for (const auto &m : w_->mod_model_->mods()) {
    if (m.is_separator || m.is_overwrite || m.is_merged)
      continue;
    state.known_mods.push_back(m.id.toStdString());
    if (m.is_game_native)
      state.foreign_mods.push_back(m.id.toStdString());
  }
  // The Archives tab is read-only. Leave archives empty so the switcher
  // preserves the outgoing profile's file verbatim.

  // The active profile's engine model is the source of truth for the current
  // profile's modlist state (toggles persist through it via
  // sync_mod_enable_state). Ensure it exists and is loaded before the
  // switcher saves it - a fresh Profile has an empty in-memory list and
  // would flush an empty modlist.txt over the real per-profile state.
  // Workspace-gzbs: compare the full profile directory, not just the name -
  // two instances may each own a same-named profile in different dirs.
  const auto expected_profile_dir = profiles_dir / w_->current_profile_name_;
  if (engine::profile::profile_needs_recreate(w_->active_profile_.get(),
                                              expected_profile_dir)) {
    w_->set_active_profile(
        std::make_unique<engine::profile::ProfileManager>(expected_profile_dir));
    w_->active_profile_->refresh_mod_status(state.known_mods, state.foreign_mods);
  }

  w_->active_profile_->write_modlist_now();
  if (!w_->active_profile_->modlist_ready()) {
    QMessageBox::warning(w_, tr("Switch Profile"),
                         tr("Could not save the current mod list. Check the log "
                            "before switching profiles."));
    return;
  }

  engine::profile::ProfileSwitchCallbacks callbacks;
  // Scan after adopting the profile. Plugin discovery follows the scan.
  // These callbacks run before the window owns the incoming profile.
  // Apply both together after adoption, including for an already open tab.
  bool refresh_archives = false;
  bool invalidation = false;
  callbacks.refresh_bsa_list = [&refresh_archives]() { refresh_archives = true; };
  callbacks.set_archive_invalidation = [&invalidation](bool active) {
    invalidation = active;
  };
  callbacks.apply_archive_invalidation = [this](const auto &selected) {
    return w_->launch_->profile_archive_invalidation(selected, true).error;
  };

  if (!retry_plugin_save())
    return;
  // Invalidate before the switcher can replace the live plugin order.
  ++plugin_generation_;
  auto result = engine::profile::switch_profile(profiles_dir, profile.toStdString(),
                                                w_->active_profile_.get(), state,
                                                &w_->plugins_db_, callbacks);
  if (!result.success) {
    QMessageBox::warning(w_, tr("Switch Profile"),
                         tr("Could not switch to profile \"%1\": %2")
                             .arg(profile, QString::fromStdString(result.error)));
    return;
  }
  if (!result.changed)
    return;

  // Invalidate launch callbacks before adopting the incoming profile.
  ++w_->launch_context_generation_;
  w_->set_active_profile(std::move(result.profile));
  // The pending journal is scoped to the profile. Rebuild both queues
  // from the incoming scan once it has resolved external folders.
  w_->pending_changes_.clear();
  w_->deferred_disable_queue_.clear();
  w_->queue_->update_queue_label();

  // Use the canonical profile name (the actual directory name the switcher
  // resolved case-insensitively) so the selector and the active-profile
  // guard agree.
  w_->current_profile_name_ = w_->active_profile_->name();
  load_mods_from_game();
  const auto instance = engine::Instance::from_root(w_->current_instance_root_);
  const bool saved = instance.save_active_profile(w_->current_profile_name_);
  if (refresh_archives)
    populate_archives_tab(invalidation);
  w_->update_title();
  refresh_profiles();

  if (!saved) {
    QMessageBox::warning(w_, tr("Switch Profile"),
                         tr("Profile %1 is active, but the change could not be saved "
                            "to %2. A different profile may open on restart.")
                             .arg(QString::fromStdString(w_->current_profile_name_),
                                  QString::fromStdString(instance.toml_path().string())));
  }

  // Workspace-69xt (MO2 activateSelectedProfile parity): a profile switch
  // rebuilds the Saves list - the saves dir may be profile-local and the
  // scan-time missing-asset snapshot belongs to the old profile's load
  // order. Runs even when the Saves tab is hidden, like MO2.
  if (w_->downloads_) {
    w_->downloads_->on_saves_refresh_requested();
  }
}

// Publish a complete view in one step. Missing mirror sources and other
// scan-time exclusions are reflected in the model before this runs.
void ModListController::publish_profile_order() {
  if (!w_->active_profile_)
    return;
  engine::profile::ActiveModOrder order;
  order.reversed = w_->mod_model_->is_conflict_order_reversed();
  std::vector<std::string> ids;
  for (const auto &row : w_->mod_model_->mods()) {
    if (row.is_separator || row.is_overwrite || row.is_merged)
      continue;
    const auto id = row.id.toStdString();
    if (!row.is_game_native)
      ids.push_back(id);
    if (row.enabled)
      order.enabled.emplace(id, row.priority);
  }
  w_->active_profile_->set_visible_order(ids);
  w_->active_profile_->publish_order(w_->mods_dir_path(), std::move(order));
}

void ModListController::apply_profile_deploy_state() {
  if (!w_->active_profile_ || !w_->active_profile_->modlist_ready() ||
      !w_->knowledge_ || w_->current_game_id_.empty())
    return;
  const auto &knowledge = *w_->knowledge_;
  const auto &game = w_->current_game_id_;
  if (w_->running_process_pid_ > 0 || engine::delayed_disable_for(knowledge, game)) {
    if (!w_->queue_->queue_profile() && w_->status_bar_)
      w_->status_bar_->set_status(tr("Could not save pending profile changes."));
    return;
  }
  (void)reconcile_profile_for_launch();
}

bool ModListController::reconcile_profile_for_launch() {
  if (w_->running_process_pid_ > 0 || !w_->active_profile_ ||
      !w_->active_profile_->modlist_ready() || w_->queue_->has_unresolved_toggles())
    return false;
  const auto mods_dir = w_->mods_dir_path();
  if (!w_->knowledge_ || w_->current_game_id_.empty() || mods_dir.empty())
    return w_->mod_model_->mods().empty();

  // Only scanned rows supply paths. Retained profile entries can be absent
  // or refer to a mod this instance has never installed.
  std::unordered_map<std::string, engine::profile::ModListEntry> desired;
  for (const auto &pm : w_->active_profile_->mods())
    desired.emplace(pm.mod_id, pm);

  // A scan only restores pending edits. The queue checks their identity
  // and applies them at game exit or launch.
  QSet<QString> pending;
  for (const auto &change : w_->pending_changes_)
    pending.insert(change.mod_id);
  for (const auto &change : w_->deferred_disable_queue_)
    pending.insert(QString::fromStdString(change.mod_id));
  // At launch, any edit still pending after the queue flush failed its
  // checks. Do not retry it through the ordinary profile write path.
  const bool trust_disk = engine::PluginDb::default_profile_trusts_disk(
      *w_->knowledge_, w_->current_game_id_, w_->active_profile_->name());
  if (trust_disk) {
    struct RowSnapshot {
      QString id;
      std::filesystem::path folder;
      bool enabled = false;
      bool has_toggle_error = false;
      bool mirror_source_missing = false;
    };
    std::vector<RowSnapshot> rows;
    rows.reserve(static_cast<size_t>(w_->mod_model_->mods().size()));
    for (const auto &row : w_->mod_model_->mods()) {
      if (row.is_game_native || row.is_separator || row.is_overwrite || row.is_merged ||
          pending.contains(row.id))
        continue;
      const auto id = row.id.toStdString();
      const auto it = desired.find(id);
      if (it == desired.end() || it->second.foreign)
        continue;
      const auto folder = row.content_dir.isEmpty()
                              ? mods_dir / id
                              : std::filesystem::path(row.content_dir.toStdString());
      rows.push_back({row.id, folder, row.enabled, !row.toggle_error.isEmpty(),
                      row.mirror_source_missing});
    }
    QScopedValueRollback<bool> loading_guard(w_->loading_, true);
    for (const auto &snap : rows) {
      if (snap.mirror_source_missing && !snap.enabled)
        continue;
      const auto id = snap.id.toStdString();
      const auto disk_enabled = engine::PluginDb::read_mod_sentinel_enabled(
          *w_->knowledge_, w_->current_game_id_, snap.folder);
      if (!disk_enabled)
        continue;
      w_->active_profile_->set_mod_enabled(id, *disk_enabled);
      if (snap.enabled != *disk_enabled)
        w_->mod_model_->set_mod_enabled(snap.id, *disk_enabled);
      if (snap.has_toggle_error)
        w_->mod_model_->set_toggle_error(snap.id, QString());
    }
    return pending.isEmpty();
  }

  bool ok = pending.isEmpty();
  for (const auto &row : w_->mod_model_->mods()) {
    if (row.is_game_native || row.is_separator || row.is_overwrite || row.is_merged ||
        pending.contains(row.id))
      continue;
    const auto id = row.id.toStdString();
    const auto it = desired.find(id);
    if (it == desired.end()) {
      engine::Logger::instance().warn("No managed profile entry for " + id);
      ok = false;
      continue;
    }
    if (it->second.foreign)
      continue;
    const auto folder = row.content_dir.isEmpty()
                            ? mods_dir / id
                            : std::filesystem::path(row.content_dir.toStdString());
    // A vanished mirror source leaves a disabled backup until the user
    // explicitly checks the row again.
    const bool enabled =
        it->second.enabled && (!row.mirror_source_missing || row.enabled);
    const auto reason = engine::PluginDb::reconcile_mod_sentinel(
        *w_->knowledge_, w_->current_game_id_, folder, enabled);
    if (reason.empty()) {
      if (!row.toggle_error.isEmpty())
        w_->mod_model_->set_toggle_error(row.id, QString());
    } else {
      ok = false;
      engine::Logger::instance().warn("Cannot apply profile to " + id + ": " + reason);
      w_->mod_model_->set_toggle_error(
          row.id, ui::toggle_badge_reason(
                      engine::game_native_disable_for(*w_->knowledge_,
                                                      w_->current_game_id_),
                      reason));
    }
  }
  return ok;
}

void ModListController::update_status_bar_for_game() {
  if (!w_->knowledge_ || w_->current_game_id_.empty())
    return;

  // Download sources: comma-separated list (e.g. "Nexus,Steam")
  auto sources_csv = w_->knowledge_->get(w_->current_game_id_, "download_sources", "");
  QStringList sources;
  if (!sources_csv.empty()) {
    for (const auto &part :
         QString::fromStdString(sources_csv).split(',', Qt::SkipEmptyParts)) {
      sources.append(part.trimmed());
    }
  }
  w_->status_bar_->set_sources(sources);
}

void ModListController::update_mod_count_label() {
  if (!w_->mod_count_enabled_)
    return;
  // Same row filter as the old status-bar counter: separators and the
  // Overwrite pseudo-row are not mods.
  int enabled = 0;
  int total   = 0;
  for (const auto &m : w_->mod_model_->mods()) {
    if (m.is_separator || m.is_overwrite)
      continue;
    ++total;
    if (m.enabled)
      ++enabled;
  }
  w_->mod_count_enabled_->display(enabled);

  // MO2-style breakdown tooltip: enabled / total mods.
  w_->mod_count_enabled_->setToolTip(
      tr("<table cellspacing=\"6\">"
         "<tr><th>%1</th><th>%2</th><th>%3</th></tr>"
         "<tr><td>All mods:</td><td align=\"right\">%4</td>"
         "<td align=\"right\">%5</td></tr>"
         "<tr><td>Active:</td><td align=\"right\">%6</td>"
         "<td align=\"right\">%7</td></tr>"
         "</table>")
          .arg(tr("Type"), tr("Active"), tr("Total"))
          .arg(enabled)
          .arg(total)
          .arg(enabled)
          .arg(total));
}

void ModListController::set_mod_version(const QString &mod_id, const QString &version) {
  w_->mod_model_->set_version(mod_id, version);
}

void ModListController::sync_mod_enable_state(const QString &mod_id, bool enabled) {
  sync_mod_enable_batch({mod_id}, enabled);
}

void ModListController::sync_mod_enable_batch(const QStringList &ids, bool enabled) {
  if (w_->loading_ || !w_->knowledge_ || w_->current_game_id_.empty() ||
      w_->mods_dir_path().empty())
    return;

  const auto generation = w_->mod_scan_generation_;
  const auto *profile = w_->active_profile_.get();
  for (const auto &id : ids) {
    // A synchronous mod-state listener can switch profiles or start a scan.
    if (w_->loading_ || generation != w_->mod_scan_generation_ ||
        profile != w_->active_profile_.get())
      return;
    const int row = w_->mod_model_->row_of(id);
    if (row < 0)
      continue;
    const auto &m = w_->mod_model_->mods()[row];
    if (!m.is_separator && !is_phantom_row(m))
      apply_mod_enable_state(id, enabled, m.content_dir,
                             installing_mod_id_ == id ? install_previous_enabled_ : !enabled);
  }
}

void ModListController::apply_mod_enable_state(const QString &mod_id, bool enabled,
                                                QString row_content_dir, bool previous_enabled) {
  const bool playing = w_->running_process_pid_ > 0;
  if (playing || engine::delayed_disable_for(*w_->knowledge_, w_->current_game_id_)) {
    if (!w_->queue_->queue_toggle(mod_id, enabled)) {
      if (installing_mod_id_ == mod_id && w_->active_profile_)
        w_->active_profile_->set_mod_enabled(mod_id.toStdString(), previous_enabled);
      QScopedValueRollback<bool> guard(updating_checkbox_, true);
      w_->mod_model_->set_mod_enabled(mod_id, previous_enabled);
      if (w_->status_bar_)
        w_->status_bar_->set_status(tr("Could not safely queue the change for %1.")
                                        .arg(mod_id));
      return;
    }
    publish_profile_order();
    if (playing)
      return;

    // P1.3 event bus: mirror MO2 onModStateChanged. Fires on the UI thread
    // after the profile state change; a plugin handler must not block.
    engine::EventBus::instance().dispatch(engine::events::kModStateChanged,
                                          engine::json_obj({
                                              {"mod", mod_id.toStdString()},
                                              {"enabled", enabled ? "1" : "0"},
                                          }));
    return;
  }

  // Use only the scanned source. A vanished external directory must not
  // silently redirect the marker to a same-named instance folder.
  const auto folder = row_content_dir.isEmpty()
                          ? w_->mods_dir_path() / mod_id.toStdString()
                          : std::filesystem::path(row_content_dir.toStdString());
  std::error_code ec;
  std::string reason;
  bool changed = false;
  if (!folder.is_absolute() || !std::filesystem::is_directory(folder, ec))
    reason = "mod directory unavailable: " + folder.string();
  else
    changed = enabled ? engine::ModScanner::enable_mod(*w_->knowledge_, w_->current_game_id_,
                                                       folder, &reason)
                      : engine::ModScanner::disable_mod(*w_->knowledge_, w_->current_game_id_,
                                                        folder, &reason);
  // A missing marker already satisfies an enable request.
  if (!changed && (!enabled || !reason.empty())) {
    if (reason.empty())
      reason = "could not write the sentinel";
    engine::Logger::instance().warn("Toggle: " + mod_id.toStdString() + ": " + reason);
    if (w_->status_bar_)
      w_->status_bar_->set_status(tr("Could not change %1: %2")
                                      .arg(mod_id, QString::fromStdString(reason)));

    // A fresh profile entry starts disabled regardless of the marker. Restore
    // the scanned state there too. Ordinary toggles leave the profile alone.
    if (installing_mod_id_ == mod_id && w_->active_profile_)
      w_->active_profile_->set_mod_enabled(mod_id.toStdString(), previous_enabled);
    QScopedValueRollback<bool> guard(updating_checkbox_, true);
    w_->mod_model_->set_mod_enabled(mod_id, previous_enabled);
    w_->mod_model_->set_toggle_error(mod_id, QString::fromStdString(reason));
    return;
  }
  w_->mod_model_->set_toggle_error(mod_id, QString());

  // Persist the toggle to the active profile's modlist.txt (the per-profile
  // source of truth for enabled state; the disable.it write above is the
  // on-disk deploy mechanism). Without this, modlist.txt never records the
  // toggle and every profile shares the same global state.
  if (w_->active_profile_) {
    w_->active_profile_->set_mod_enabled(mod_id.toStdString(), enabled);
    w_->queue_->complete_immediate_toggle(mod_id);
    publish_profile_order();
  }

  // P1.3 event bus: mirror MO2 onModStateChanged. Fires on the UI thread
  // after the on-disk state change; a plugin handler must not block.
  engine::EventBus::instance().dispatch(engine::events::kModStateChanged,
                                        engine::json_obj({
                                            {"mod", mod_id.toStdString()},
                                            {"enabled", enabled ? "1" : "0"},
                                        }));
}

// One reorder pass. Load order is persisted as ONE file for the whole mods
// directory (engine::PriorityStore), not as a key in every mod's meta.ini, so
// the cost of a reorder no longer grows with how far a mod was moved: moving a
// mod from the bottom to the top of a 1000-row list is a single atomic write.
//
// Everything the worker needs is copied out of the model up front: it never
// touches the model, the window or the EventBus, so it can run on a pool thread.
struct ModListController::PriorityJob {
  struct Moved {
    QString id;
    int from = 0;
    int to   = 0;
  };
  struct NativeWrite {  // game-native metadata (Isaac-style NNN prefix), dirty rows only
    std::string id;
    std::filesystem::path folder;
    int target = 0;
  };
  ScanTarget owner;
  quint64 generation = 0;
  const engine::GameKnowledge *knowledge = nullptr;
  std::vector<std::pair<std::string, int>> all;  // every persistable row -> its index
  std::vector<std::pair<QString, bool>> dirty;   // (id, fires kModMoved)
  std::unordered_map<std::string, int> target;   // id -> index, for the dirty rows
  std::vector<NativeWrite> native;
  std::vector<Moved> moved;
  bool store_ok = true;
  QStringList deferred_native;
  std::vector<std::string> warnings;

  void run() {
    const auto old_store = engine::PriorityStore::load(owner.mods);
    for (const auto &[id, notify] : dirty) {
      const std::string sid = id.toStdString();
      const auto t          = target.find(sid);
      if (t == target.end() || !notify)
        continue;
      const int old_p = old_store.get(sid, -1);
      if (old_p >= 0 && old_p != t->second)
        moved.push_back({id, old_p, t->second});
    }
    store_ok = engine::PriorityStore::save(owner.mods, all);
    for (const auto &n : native) {
      if (knowledge &&
          !engine::ModScanner::set_priority(*knowledge, owner.game, n.folder, n.target)) {
        warnings.push_back("Sort order not written for '" + n.id + "' in " +
                           n.folder.string());
      }
    }
  }
};

void ModListController::sync_priorities() {
  if (w_->loading_)
    return;
  publish_profile_order();
  if (!priority_timer_) {
    priority_timer_ = new QTimer(this);
    priority_timer_->setSingleShot(true);
    priority_timer_->setInterval(400);
    connect(priority_timer_, &QTimer::timeout, this,
            [this]() { start_priority_flush(); });
  }
  priority_timer_->start();  // restarts: a burst of moves flushes once
}

void ModListController::sync_priorities_now() {
  if (w_->loading_)
    return;
  if (priority_timer_)
    priority_timer_->stop();
  // Let an in-flight pool job finish so the blocking pass sees its result.
  while (priority_flush_running_)
    QCoreApplication::processEvents(QEventLoop::ExcludeUserInputEvents, 20);

  // Instance-owned persistence (Workspace-tnj): no game dir required.
  if (!w_->knowledge_ || w_->current_game_id_.empty())
    return;
  start_priority_flush();  // async; wait for it here
  while (priority_flush_running_)
    QCoreApplication::processEvents(QEventLoop::ExcludeUserInputEvents, 20);
}

void ModListController::start_priority_flush() {
  if (w_->loading_ || priority_flush_running_)
    return;
  if (!w_->knowledge_ || w_->current_game_id_.empty())
    return;
  // The instance store is safe during play. Only native metadata must wait.
  const bool playing = w_->running_process_pid_ > 0;
  const QSet<QString> dirty = w_->mod_model_->take_dirty_priority_ids();
  if (dirty.isEmpty())
    return;

  auto job        = std::make_shared<PriorityJob>();
  job->owner      = scan_target();
  job->generation = w_->mod_scan_generation_;
  job->knowledge  = &*w_->knowledge_;
  const auto mods_subpath = w_->knowledge_->get(w_->current_game_id_, "mods_subpath", "");
  const auto metadata_file =
      w_->knowledge_->get(w_->current_game_id_, "metadata_file", "meta.ini");
  const bool native_meta = !mods_subpath.empty() && !metadata_file.empty() &&
                           metadata_file != "meta.ini";

  // Phantom rows (Overwrite/MERGED/game-native) have no folder under mods_dir
  // and never get a persisted priority (Workspace-pmrh H1). Separators are real
  // folders: kept.
  const auto &mods = w_->mod_model_->mods();
  job->all.reserve(mods.size());
  for (int i = 0; i < mods.size(); ++i) {
    const ModEntry &mod = mods[i];
    if (is_phantom_row(mod))
      continue;
    const std::string sid = mod.id.toStdString();
    job->all.emplace_back(sid, i);
    if (!dirty.contains(mod.id))
      continue;
    job->dirty.emplace_back(mod.id, !mod.is_overwrite && !mod.is_separator);
    job->target.emplace(sid, i);
    if (native_meta && !mod.is_separator && playing)
      job->deferred_native.append(mod.id);
    else if (native_meta && !mod.is_separator)
      job->native.push_back({sid,
                             w_->resolve_mod_folder(sid, mods_subpath,
                                                    mod.content_dir.toStdString()),
                             i});
  }
  if (job->owner.mods.empty() || job->all.empty())
    return;

  priority_flush_running_ = true;
  QPointer<ModListController> self(this);
  QThreadPool::globalInstance()->start([self, job]() {
    job->run();
    QMetaObject::invokeMethod(
        qApp, [self, job]() {
          if (self)
            self->finish_priority_flush(job);
        },
        Qt::QueuedConnection);
  });
}

void ModListController::finish_priority_flush(std::shared_ptr<PriorityJob> job) {
  priority_flush_running_ = false;
  for (const auto &w : job->warnings)
    engine::Logger::instance().warn(w);
  const auto current = [&] {
    // Every instance path reload advances the scan generation. Avoid
    // resolving the mods directory again for every moved row.
    return job->generation == w_->mod_scan_generation_ &&
           job->owner.instance == w_->current_instance_root_ &&
           job->owner.game == w_->current_game_id_;
  };
  if (!job->store_ok)
    engine::Logger::instance().warn(
        "Load order could not be written to " +
        engine::PriorityStore::file_for(job->owner.mods).string());
  if (!current() || job->owner != scan_target()) {
    // A new instance's debounce timer may have fired while this job ran.
    if (!w_->mod_model_->dirty_priority_ids().isEmpty())
      sync_priorities();
    return;
  }
  if (!job->store_ok) {
    for (const auto &d : job->dirty)
      w_->mod_model_->mark_priority_dirty(d.first);
    return;  // Retry on the next change or blocking flush, never signal success.
  }
  if (legacy_order_pending_ && !w_->loading_ &&
      w_->mod_model_->dirty_priority_ids().isEmpty()) {
    legacy_order_pending_ = false;
    save_order();
  }
  // P1.3 event bus: mirror MO2 onModMoved - fired only for real moves, on the
  // UI thread, after the priority persisted.
  for (const auto &m : job->moved) {
    if (!current())  // A previous event handler may have switched instances.
      break;
    engine::EventBus::instance().dispatch(
        engine::events::kModMoved, engine::json_obj({
                                       {"mod", m.id.toStdString()},
                                       {"from", std::to_string(m.from)},
                                       {"to", std::to_string(m.to)},
                                   }));
  }
  if (!current() || job->owner != scan_target())
    return;  // The last move handler may also have changed the scan target.
  // More moves landed while the job ran: go again.
  if (!w_->mod_model_->dirty_priority_ids().isEmpty() && priority_timer_)
    priority_timer_->start();
  // Re-arm native writes after scheduling any new moves, without looping
  // on the deferred rows while the game is still running.
  for (const auto &id : job->deferred_native)
    w_->mod_model_->mark_priority_dirty(id);
}

void ModListController::sort_mods() {
  if (w_->loading_ || !w_->knowledge_)
    return;
  const auto generation = w_->mod_scan_generation_;
  auto &trace = engine::TraceRecorder::instance();
  trace.begin_flow("sort");

  auto *provider =
      engine::Sorter::Registry::instance().get_provider(w_->current_game_id_);
  if (!provider) {
    engine::Logger::instance().warn("No sort provider registered for game: " +
                                    w_->current_game_id_);
    trace.end_flow("sort", false, "No sort provider for " + w_->current_game_id_);
    return;
  }

  // Build mod info list from current model
  trace.begin_stage("sort", "Gather mod info");
  std::vector<engine::Sorter::ModInfo> mod_infos;
  for (const auto &mod : w_->mod_model_->mods()) {
    if (mod.is_separator || is_phantom_row(mod))
      continue;

    engine::Sorter::ModInfo info;
    info.folder_name  = mod.id.toStdString();
    info.display_name = mod.name.toStdString();

    info.workshop_id = engine::ModScanner::workshop_id(
        *w_->knowledge_, w_->current_game_id_, info.folder_name);

    mod_infos.push_back(info);
  }
  trace.end_stage("sort", true, std::to_string(mod_infos.size()) + " mod(s) collected");

  // Call the sort provider
  trace.begin_stage("sort", "Run sort provider");
  auto result = provider->sort(mod_infos);
  trace.end_stage("sort", true, std::string("Provider: ") + provider->name());

  if (w_->loading_ || generation != w_->mod_scan_generation_) {
    trace.end_flow("sort", false, "Mod list refreshed during sort");
    return;
  }
  trace.begin_stage("sort", "Apply order");
  // Only user mods participate in provider order. Keep native rows in
  // declared order and let reset_with_order pin MERGED and Overwrite.
  QMap<QString, ui::ModEntry> remaining;
  QVector<ui::ModEntry> new_order;
  for (const auto &mod : w_->mod_model_->mods()) {
    if (mod.is_game_native)
      new_order.append(mod);
    else if (!mod.is_separator && !is_phantom_row(mod))
      remaining.insert(mod.id, mod);
  }
  for (const auto &folder : result.sorted_folders) {
    const auto id = QString::fromStdString(folder);
    if (remaining.contains(id))
      new_order.append(remaining.take(id));
  }
  for (const auto &mod : w_->mod_model_->mods()) {
    if (!mod.is_game_native &&
        (mod.is_separator || is_phantom_row(mod) || remaining.contains(mod.id)))
      new_order.append(mod);
  }

  // Apply the new order (emits mod_list_changed -> the receiver syncs)
  w_->mod_model_->reset_with_order(new_order);

  // Apply tags from sort result
  for (const auto &tag_info : result.tags) {
    QVector<ui::ModTag> tags;
    tags.append({QString::fromStdString(tag_info.type),
                 QString::fromStdString(tag_info.message)});
    w_->mod_model_->set_tags(QString::fromStdString(tag_info.folder_name), tags);
  }

  trace.end_stage("sort", true, "New order applied");

  engine::Logger::instance().debug("Mods sorted by " + std::string(provider->name()));
  trace.end_flow("sort", true);
}

void ModListController::load_mods_from_game() {
  // No game_dir requirement (Workspace-wk8): with an empty game dir the
  // scan runs against the instance mods dir instead (ModScanWorker handles
  // the swap). An instance root is still mandatory - there is nothing to
  // scan without one.
  if (!w_->knowledge_ || w_->current_game_id_.empty() ||
      w_->current_instance_root_.empty())
    return;

  // Ensure the active profile's engine model exists and points at the
  // current profile (first load / instance switch). The scan result
  // converges it with the mods dir; toggles persist through it. On a
  // profile switch the switcher replaces active_profile_ with the new
  // profile before the scan lands, so this guard only fires on first load
  // / instance switch.
  // Workspace-gzbs: compare the full profile directory, not just the name -
  // two instances may each own a same-named profile in different dirs, and
  // a name-only check keeps the stale instance's ProfileManager (whose
  // delayed writer then persists foreign mods into the wrong modlist.txt).
  if (!w_->current_profile_name_.empty()) {
    const auto expected_profile_dir =
        w_->profiles_dir_path() / w_->current_profile_name_;
    if (engine::profile::profile_needs_recreate(w_->active_profile_.get(),
                                                expected_profile_dir)) {
      w_->set_active_profile(
          std::make_unique<engine::profile::ProfileManager>(expected_profile_dir));
      w_->active_profile_->refresh_mod_status({}, {});
    }
  }

  w_->loading_ = true;

  // Configure conflict order from plugin hook (before adding mods)
  auto conflict_reversed =
      w_->knowledge_->get(w_->current_game_id_, "conflict_order_reversed", "");
  w_->mod_model_->set_conflict_order_reversed(conflict_reversed == "true");
  if (w_->active_profile_) {
    engine::profile::ActiveModOrder order;
    order.reversed = conflict_reversed == "true";
    for (const auto &pm : w_->active_profile_->mods())
      if (pm.enabled)
        order.enabled.emplace(pm.mod_id, pm.priority);
    w_->active_profile_->publish_order(w_->mods_dir_path(), std::move(order));
  }

  // Any in-flight scan belongs to an older state (a refresh supersedes the
  // previous refresh; set_game_info bumps on instance switches too): bump
  // the generation so its result is dropped when it lands. The scan itself
  // runs on ModScanThread - the main thread does no directory walking here
  // (P8.2, THREADING.md §3.5/§3.6).
  scan_ticket_.reset();
  refresh_ticket_.reset();
  w_->mod_scan_generation_ = w_->mod_scan_generation_ + 1;

  // A refresh can race a sweep's metadata writes. Keep its completion
  // (including the metadata reread) unless the actual target changed.
  const auto target = scan_target();
  if (sweep_target_ != target)
    sweep_refresh_pending_ = false;
  if (w_->source_update_running_ && sweep_target_ != target)
    ++w_->source_update_generation_;
  if (w_->status_bar_ && (!w_->source_update_running_ || sweep_target_ != target))
    w_->status_bar_->set_update_notice(QString());

  ui::ModScanRequest request = build_mod_scan_request();
  if (!w_->mod_scan_thread_) {
    w_->mod_scan_thread_ = new ui::ModScanThread(w_);
    connect(w_->mod_scan_thread_->worker(), &ui::ModScanWorker::finished, this,
            &ModListController::on_mod_scan_finished, Qt::UniqueConnection);
  }
  w_->mod_scan_thread_->start(std::move(request), w_->mod_scan_generation_);
}

ModListController::ScanTarget ModListController::scan_target() const {
  return {w_->current_instance_root_, w_->current_game_id_, w_->mods_dir_path()};
}

ui::ModScanRequest ModListController::build_mod_scan_request() {
  ui::ModScanRequest request;
  request.knowledge =
      *w_->knowledge_;  // snapshot - read-only after plugin registration
  request.game_id  = w_->current_game_id_;
  request.game_dir = w_->current_game_dir_;
  // Game-native mods dir override (Workspace-6up): instance.toml
  // "game_mods_dir" when set, else the worker derives game_dir/mods_subpath.
  request.game_mods_dir = w_->current_game_mods_dir();
  request.instance_root = w_->current_instance_root_;
  request.mods_dir      = w_->mods_dir_path();
  // Direct-symlink deploys persist their ledger at the instance root; the
  // stray-plugin scan consults it so deployed .esp files are not synthesized
  // as unmanaged rows. Empty in portable mode (no instance -> no deploy).
  if (!w_->current_instance_root_.empty()) {
    request.ledger_file =
        engine::deploy_config_for(w_->current_instance_root_, w_->current_game_dir_,
                                  *w_->knowledge_, w_->current_game_id_)
            .ledger_file;
  }
  return request;
}

void ModListController::launch_plugin_db_preload() {
  // Discard any preload state left over from a previous instance and bump
  // the generation so a still-running load's result is dropped when it lands.
  w_->plugin_db_generation_ = w_->plugin_db_generation_ + 1;
  w_->preload_pending_      = false;
  w_->preloaded_plugin_db_.reset();

  if (w_->active_profile_ || !w_->knowledge_ || w_->current_game_id_.empty() ||
      w_->current_game_dir_.empty())
    return;
  const auto settings = engine::PluginDb::discovery_settings(
      *w_->knowledge_, w_->current_game_id_,
      Settings::instance().force_enable_core_files());
  if (settings.game_native.empty())
    return;  // game declares no plugin hooks - nothing to preload

  ui::PluginDbLoadRequest request;
  request.game_dir = w_->current_game_dir_;
  request.mods_dir = w_->mods_dir_path();
  request.settings = settings;

  w_->preload_pending_              = true;
  w_->preloaded_plugin_db_game_dir_ = w_->current_game_dir_;
  if (!w_->plugin_db_load_thread_) {
    w_->plugin_db_load_thread_ = new ui::PluginDbLoadThread(w_);
    connect(w_->plugin_db_load_thread_->worker(), &ui::PluginDbLoadWorker::finished,
            this, &ModListController::on_plugin_db_preloaded, Qt::UniqueConnection);
  }
  w_->plugin_db_load_thread_->start(std::move(request), w_->plugin_db_generation_);
}

void ModListController::on_plugin_db_preloaded(engine::PluginDb::Database db,
                                               quint64 generation) {
  if (generation != w_->plugin_db_generation_ || !w_->preload_pending_) {
    // Superseded by an instance switch or already consumed/superseded by a
    // synchronous fallback read - never adopt stale disk state.
    return;
  }
  w_->preloaded_plugin_db_ = std::move(db);
}

bool ModListController::adopt_preloaded_plugin_db() {
  if (!w_->preload_pending_ || !w_->preloaded_plugin_db_)
    return false;
  // The preload belongs to a different instance's game dir (paranoia; the
  // generation check above already covers switches) - refuse it.
  if (w_->preloaded_plugin_db_game_dir_ != w_->current_game_dir_)
    return false;
  w_->plugins_db_ = std::move(*w_->preloaded_plugin_db_);
  w_->preloaded_plugin_db_.reset();
  w_->preload_pending_ = false;
  return true;
}

// ---------------------------------------------------------------------------
// Source mod-update sweep (Workspace-sc4z, generalized to every provider)
// ---------------------------------------------------------------------------

void ModListController::check_mod_updates(bool force) {
  if (w_->source_update_running_) {
    // One sweep in flight. A second one would not be queued: every request
    // spends the sources' rate-limit budget, and a cached sweep answers from
    // the meta.ini the running sweep is already rewriting. A FORCED sweep
    // would be a different answer, but it still has to wait - the first one
    // is mid-write on exactly the files it would read.
    if (w_->status_bar_)
      w_->status_bar_->set_status(tr("An update check is already running"));
    return;
  }

  const auto mods_dir = w_->mods_dir_path();
  if (mods_dir.empty()) {
    if (w_->status_bar_)
      w_->status_bar_->set_status(tr("No instance is loaded"));
    return;
  }

  // Every reason not to start says WHY, on the status bar, rather than
  // returning silently - an action that swallows a click teaches the user it
  // is broken, which is the failure this whole path exists to avoid. A source
  // that cannot answer right now is a SKIP NOTE (it rides along in the
  // request and is reported when the sweep lands), not a refusal: the other
  // sources can still be checked, and one dead source must not silence the
  // rest.
  ui::SourceUpdateRequest request;
  request.mods_dir = mods_dir;
  request.now      = QDateTime::currentSecsSinceEpoch();
  request.force    = force;

  const QString domain = current_nexus_domain();
  if (domain.isEmpty()) {
    request.skipped.push_back("Nexus: this game is not registered with Nexus Mods");
  } else {
    // A browser session cannot authenticate the API sweep. Snapshot the
    // actual credential once, including the case where the keyring read fails.
    ui::SourceUpdateEntry nexus;
    nexus.source_type = "nexus";
    auto &auth = engine::Source::Nexus::Auth::instance();
    if (auth.has_api_key())
      nexus.credential = auth.get_api_key();
    if (nexus.credential.empty()) {
      request.skipped.push_back("Nexus: no API key available - a web session alone "
                                "cannot check updates. See Settings > Nexus");
    } else {
      request.entries.push_back(std::move(nexus));
      request.game_domain = domain.toStdString();
    }
  }

  // Every other registered provider that can answer joins the sweep. The
  // page-scrape providers need no credential (their fetch path handles
  // cookies itself), but the shape is the same for all of them: the worker
  // calls check_updates() and never reaches the keyring or the GUI.
  for (const auto *provider : engine::Source::Registry::instance().providers()) {
    if (!provider->can_check_updates() || provider->source_type() == "nexus")
      continue;
    ui::SourceUpdateEntry entry;
    entry.source_type = provider->source_type();
    request.entries.push_back(std::move(entry));
  }

  w_->source_update_generation_ = w_->source_update_generation_ + 1;
  sweep_target_ = scan_target();
  w_->source_update_running_ = true;
  if (w_->status_bar_)
    w_->status_bar_->set_status(force ? tr("Checking every mod for updates…")
                                      : tr("Checking for updates…"));

  if (!w_->source_update_thread_) {
    w_->source_update_thread_ = new ui::SourceUpdateThread(w_);
    connect(w_->source_update_thread_->worker(), &ui::SourceUpdateWorker::finished,
            this, &ModListController::on_source_update_finished, Qt::UniqueConnection);
  }
  w_->source_update_thread_->start(std::move(request), w_->source_update_generation_);
}

void ModListController::on_source_update_finished(ui::SourceUpdateResult result,
                                                  quint64 generation) {
  // The worker thread is idle again whatever the generation says - that is
  // what the flag tracks, and it has to be cleared even for a dropped result
  // or the action would refuse forever.
  const bool changed_target =
      w_->source_update_running_ && sweep_target_ != scan_target();
  w_->source_update_running_ = false;
  if (generation != w_->source_update_generation_ || changed_target)
    return;  // a game switch superseded it; its verdict is about another game

  // The sweeps wrote newestversion / update_available / ignoredversion into
  // each mod's meta.ini, so re-reading the metas is what turns those into
  // badges. Read-only from here: load_meta_for_mods() spends no request and
  // decides no update of its own.
  sweep_refresh_pending_ = w_->loading_;
  if (!sweep_refresh_pending_)
    load_meta_for_mods();

  if (!w_->status_bar_)
    return;
  auto *bar = w_->status_bar_;

  // The order of these branches IS the feature. A sweep that could not
  // answer must never be rendered in the shape of a sweep that found nothing:
  //   any !ok        a source refused or its answer was unreadable
  //   partial answer a source answered, but could not reach some of its mods -
  //                  still a warning, and it outranks the count: "2 updates"
  //                  next to a silent "62 mods never checked" is the lie this
  //                  branch order exists to prevent
  //   skip notes     sources that could not be asked at all - the checked
  //                  sources' counts ride along with them
  //   otherwise      a complete answer, and only now may "none" be said
  int failures = 0;
  QString first_bad;      // the first failing source's message
  QString first_partial;  // the first partial source's message
  int updates = 0;
  int checked = 0;
  for (const auto &outcome : result.outcomes) {
    if (!outcome.report.ok) {
      ++failures;
      if (first_bad.isEmpty())
        first_bad = QString::fromStdString(outcome.report.message);
      continue;
    }
    if (!outcome.report.message.empty() && first_partial.isEmpty())
      first_partial = QString::fromStdString(outcome.report.message);
    updates += static_cast<int>(outcome.report.updates);
    checked += static_cast<int>(outcome.report.total);
  }

  // Skip notes: sources that could not be asked. They never stand alone as an
  // error - the sweep may still have checked other sources successfully.
  QString notes;
  for (const auto &note : result.skip_notes) {
    if (!notes.isEmpty())
      notes += tr("; ");
    notes += QString::fromStdString(note);
  }

  const auto show_result = [&](QString message, bool warning) {
    if (!notes.isEmpty())
      message += tr(" (") + notes + tr(")");
    bar->set_update_notice(message, warning);
  };

  if (failures > 0) {
    QString message = first_bad;
    if (failures > 1)
      message += tr(" (+%1 more source(s) failed)").arg(failures - 1);
    show_result(message, true);
    return;
  }
  if (!first_partial.isEmpty()) {
    show_result(first_partial, true);
    return;
  }

  if (updates > 0) {
    QString message = tr("%n mod(s) have an update available", nullptr, updates);
    show_result(message, false);
    return;
  }
  if (checked > 0) {
    QString message = tr("All %1 mods are up to date").arg(QString::number(checked));
    show_result(message, false);
    return;
  }
  // Nothing checked anywhere: the skip notes are the whole answer.
  if (!notes.isEmpty()) {
    bar->set_update_notice(notes, true);
    return;
  }
  bar->set_update_notice(
      tr("No mods from a source with update checks in this instance"), false);
}

void ModListController::set_mod_update_ignored(const QString &mod_id, bool ignore) {
  auto *bar = w_->status_bar_;

  const auto *entry = openable_mod_row(w_->mod_model_, mod_id);
  if (!entry)
    return;
  const auto row   = *entry;
  const auto files = engine::ManagerMetadata::resolve(
      w_->mods_dir_path(), w_->current_instance_root_, mod_id.toStdString(),
      row.content_dir.toStdString());
  auto save = [&]() {
    if (files.target.empty())
      return false;
    engine::ModMeta meta;
    if (!files.read(meta))
      return false;
    if (files.target == w_->mods_dir_path() / mod_id.toStdString() / "meta.ini")
      return engine::Source::Nexus::UpdateCheck::set_ignored_version(
          w_->mods_dir_path(), mod_id.toStdString(), ignore);
    if (ignore) {
      auto newest = meta.get("General", "newestversion");
      if (newest.empty())
        newest = meta.get("General", "newestVersion");
      if (newest.empty())
        return false;
      meta.set("General", "ignoredVersion", newest);
    } else {
      meta.unset("General", "ignoredVersion");
    }
    meta.unset("General", "ignoredversion");
    return files.save(meta);
  };
  if (!save()) {
    if (bar)
      bar->set_status(ignore
                          ? tr("This mod has no known newest version yet, so there "
                               "is nothing to ignore - run a check for updates first")
                          : tr("Could not clear the ignored update for this mod"));
    return;
  }

  // The gesture takes effect immediately. Reconcile a newer sweep from disk
  // on the worker without blocking the menu on a full metadata pass.
  w_->mod_model_->set_update_state(mod_id, row.update_available, row.newest_version,
                                   ignore ? row.newest_version : QString{});
  load_meta_for_mods();

  if (bar)
    bar->set_status(ignore ? tr("Ignoring this mod's newest version until a newer "
                                "one appears")
                           : tr("Stopped ignoring updates for this mod"));
}

struct ModListController::MetadataBatch {
  ModScanResult result;
  QHash<QString, ModEntry> rows;
  QHash<QString, SidecarUiState> states;
  engine::PriorityStore priorities;

  int priority(const QString &id) const {
    const auto it = rows.constFind(id);
    return priorities.get(id.toStdString(), it == rows.cend() ? -1 : it->priority);
  }

  void read(const ModScanRequest &request, const std::weak_ptr<int> &ticket,
            bool scan) {
    if (request.mods_dir.empty())
      return;
    engine::Categories cats;
    if (!request.instance_root.empty())
      cats = engine::Categories::load(request.instance_root);
    if (scan)
      priorities = engine::PriorityStore::load(request.mods_dir);
    for (auto &mod : result.scanned) {
      if (ticket.expired())
        return;
      const auto &folder_name = mod.folder_name;
      ModEntry row;
      row.id = QString::fromStdString(folder_name);
      if (mod.is_game_native || mod.is_overwrite || is_phantom_row(row) ||
          folder_name.empty() || folder_name == "MERGED")
        continue;
      if (mod.is_separator) {
        engine::ModMeta separator;
        const auto files = engine::ManagerMetadata::resolve(
            request.mods_dir, request.instance_root, folder_name, mod.content_dir);
        if (!files.read(separator))
          continue;
        row.priority = separator.priority();
        states.insert(row.id, sidecar_ui_state(separator));
        rows.insert(row.id, row);
        continue;
      }
      const auto files = engine::ManagerMetadata::resolve(
          request.mods_dir, request.instance_root, folder_name, mod.content_dir);
      engine::ModMeta meta;
      std::string original;
      if (!files.read(meta, &original))
        continue;
      const bool have_source = !original.empty();
      if (meta.get("General", "validated") == "true") {
        mod.validated    = true;
        mod.no_metadata  = false;
        mod.invalid_data = false;
      }
      // A folder name (even a numeric workshop suffix) is not evidence of
      // ownership. Only enrich recognized records or native game metadata.
      const bool recognized = meta.has_section("General") ||
                              meta.has_section("GameModManager") || meta.is_mirrored();
      const bool native =
          mod.has_native_name || (!mod.content_dir.empty() && !mod.no_metadata &&
                                  !mod.raw_name.empty() && mod.raw_name != folder_name);
      bool dirty = false;
      if (scan && (recognized || (native && !have_source))) {
        const auto workshop =
            mod.workshop_id > 0 ? std::to_string(mod.workshop_id) : std::string{};
        if (!have_source) {
          meta = engine::ModMeta::from_default(
              folder_name, workshop.empty() ? "manual" : "steam", workshop);
          if (!workshop.empty())
            meta.set("SteamWorkshop", "workshop_id", workshop);
          dirty = true;
        }
        if (native) {
          if (!mod.version.empty() && meta.get("General", "version").empty()) {
            meta.set("General", "version", mod.version);
            dirty = true;
          }
          if (meta.get("General", "name").empty()) {
            meta.set("General", "name", mod.raw_name);
            dirty = true;
          }
          if (!mod.xml_tags_csv.empty() && meta.get("SteamWorkshop", "tags").empty()) {
            meta.set("SteamWorkshop", "tags", mod.xml_tags_csv);
            dirty = true;
          }
        }
        const int mv = meta.meta_version();
        if (mv < engine::ModMeta::CURRENT_META_VERSION) {
          if (mv < 1 && !workshop.empty()) {
            if (meta.get("SteamWorkshop", "workshop_id").empty())
              meta.set("SteamWorkshop", "workshop_id", workshop);
            if (meta.source_type().empty() && meta.source_id().empty()) {
              meta.set("GameModManager", "source_type", "steam");
              meta.set("GameModManager", "source_id",
                       meta.get("SteamWorkshop", "workshop_id"));
            }
          }
          meta.set_meta_version(engine::ModMeta::CURRENT_META_VERSION);
          dirty = true;
        }
        // Lazy migration for the qvi6 fix: older installs stamped
        // [GameModManager]source_type="modl" (modl was misregistered as a
        // source). Re-derive the real source from the [Modl] file_url's host
        // and stamp the right type, so the Source tab + icon + panel light
        // up correctly. A no-op for any mod that has already been migrated
        // (source_type != "modl").
        //
        // Known ceiling: mod.pub sometimes fronts downloads on a CDN
        // (e.g. cdn.mod.pub, third-party mirrors). In that case
        // extract_mod_id returns empty because file_url is a direct
        // download, not a page URL - we cannot synthesize a valid
        // [ModPub] section, so we downgrade to "manual" and the user
        // can attach the source manually via the Add Source dialog.
        if (meta.source_type() == "modl" && meta.has_section("Modl")) {
          const std::string file_url = meta.get("Modl", "file_url");
          const auto derived =
              engine::Uri::Router::derive_source_from_direct_url(file_url);
          if (derived.source_type == "modpub") {
            // Commit "modpub" if we can extract a numeric mod id. The
            // [ModPub] section is only seeded when absent - existing keys
            // (from a manually-attached section or a previous qnmf run) are
            // left alone. source_type is updated regardless so a stale
            // "modl" never leaves the mod orphaned on the manual fallback.
            const std::string mid =
                engine::Source::ModPub::Provider::extract_mod_id(file_url);
            if (mid.empty()) {
              // CDN-fronted mod.pub download: file_url is not a page URL,
              // we cannot extract the mod id. Downgrade to manual so
              // source_info_for / FetchStage do not try to dispatch
              // through a half-formed ModPub section.
              meta.set("GameModManager", "source_type", "manual");
              dirty = true;
            } else {
              meta.set("GameModManager", "source_type", "modpub");
              if (!meta.has_section("ModPub")) {
                meta.set("ModPub", "mod_id", mid);
                if (!derived.page_url.empty())
                  meta.set("ModPub", "page_url", derived.page_url);
              }
              dirty = true;
            }
          } else {
            // No recognized host - downgrade to manual.
            meta.set("GameModManager", "source_type", "manual");
            dirty = true;
          }
        }

        // "direct" was the modl transport provider, registered as a source only
        // so a Source::Registry lookup would succeed. It never carried provenance
        // - the host it came from was never attributable - so a mod stamped with
        // it is exactly what "manual" means. Rewrite in place; there is no
        // provider section to re-derive, because a direct-URL install never
        // wrote one.
        if (meta.source_type() == "direct") {
          meta.set("GameModManager", "source_type", "manual");
          dirty = true;
        }
      }
      const auto st       = meta.source_type();
      row.priority        = meta.priority();
      row.source_type     = QString::fromStdString(st);
      row.source_id       = QString::fromStdString(meta.source_id());
      row.source_page_url = QString::fromStdString(meta.source_page_url());
      if (st == "nexus" || st == "loverslab" || st == "modpub") {
        auto newest = meta.get("General", "newestversion");
        if (newest.empty())
          newest = meta.get("General", "newestVersion");
        row.newest_version = QString::fromStdString(newest);
        row.update_available =
            meta.get("General", st == "nexus" ? "nexus_update" : "update_available") ==
            "true";
        row.ignored_version = QString::fromStdString(
            engine::Source::Nexus::UpdateCheck::read_ignored_version(meta));
      }
      const auto folder = files.source.parent_path() == request.mods_dir / folder_name
                              ? request.mods_dir / folder_name
                              : mod.content_dir;
      row.is_git        = engine::Git::is_repository(folder);
      if (row.is_git) {
        const auto live    = engine::Git::remote_url(folder);
        row.git_remote_url = QString::fromStdString(
            live.empty() ? engine::Git::display_url(meta.git_remote_url()) : live);
      }
      // Category column: same resolution as the Categories tab - [General]
      // "category" CSV primary first, else the Nexus category mapping. Both
      // names come from the per-instance category DB.
      QString category_name;
      const auto csv   = QString::fromStdString(meta.get("General", "category"));
      int primary      = 0;
      const auto parts = csv.split(QLatin1Char(','), Qt::SkipEmptyParts);
      if (!parts.isEmpty())
        primary = parts.first().toInt();
      if (primary <= 0) {
        const int nexus_id =
            QString::fromStdString(meta.get("Nexusmods", "nexuscategory")).toInt();
        if (nexus_id > 0) {
          if (const auto *cat = cats.category_for_nexus(nexus_id))
            primary = cat->id;
        }
      }
      if (primary > 0) {
        if (const auto *cat = cats.find(primary))
          category_name = QString::fromStdString(cat->name);
      }

      // Category ids for the filter panel: the full [General] "category" CSV
      // (primary first). The Nexus fallback (no CSV) contributes the mapped
      // internal id so the panel can filter those mods too.
      QVector<int> category_ids;
      for (const auto &p : parts) {
        bool ok       = false;
        const int cid = p.toInt(&ok);
        if (ok && cid > 0)
          category_ids.append(cid);
      }
      if (category_ids.isEmpty() && primary > 0)
        category_ids.append(primary);

      if (category_ids.isEmpty() && (csv.isEmpty() || csv == "0")) {
        const auto tags   = meta.get("SteamWorkshop", "tags");
        const auto mapped = tags.empty()
                                ? mod.category_ids
                                : engine::ModScanner::workshop_categories(
                                      request.knowledge, request.game_id, tags);
        QStringList ids;
        for (int id : mapped) {
          category_ids.append(id);
          ids.append(QString::number(id));
        }
        if (!ids.isEmpty() && scan && (recognized || (native && !have_source))) {
          meta.set("General", "category", ids.join(',').toStdString());
          dirty = true;
        }
      }
      row.category_ids = category_ids;
      for (int cid : category_ids) {
        if (const auto *cat = cats.find(cid))
          row.category_names << QString::fromStdString(cat->name);
      }
      row.category = category_name;
      if (row.category.isEmpty() && !row.category_names.isEmpty())
        row.category = row.category_names.first();
      row.separator_id = QString::fromStdString(meta.separator_id());
      rows.insert(row.id, row);

      if (scan)
        states.insert(row.id, sidecar_ui_state(meta));
      // Drop the write if the target moved or the input changed during enrichment.
      if (!dirty || files.target.empty() || ticket.expired())
        continue;
      const auto current = engine::ManagerMetadata::resolve(
          request.mods_dir, request.instance_root, folder_name, mod.content_dir);
      engine::ModMeta checked;
      std::string bytes;
      if (files.source != current.source || files.target != current.target ||
          !current.read(checked, &bytes) || bytes != original)
        continue;
      if (!ticket.expired() && !current.save(meta))
        engine::Logger::instance().warn("Could not save metadata for " + folder_name);
    }
  }

  void apply(ModList *model, const QVector<ModEntry> *baseline = nullptr) const {
    int first = -1, last = -1;
    {
      QSignalBlocker block(model);
      const auto &mods = model->mods();
      for (int i = 0; i < mods.size(); ++i) {
        const auto m  = mods[i];
        const auto it = rows.constFind(m.id);
        if (it == rows.cend() || m.is_separator || is_phantom_row(m))
          continue;
        // A refresh may overlap an edit or reorder. Never roll the edited
        // row back to a snapshot taken before the gesture.
        if (baseline) {
          if (i >= baseline->size())
            continue;
          const auto &before = baseline->at(i);
          if (before.id != m.id || before.source_type != m.source_type ||
              before.source_id != m.source_id ||
              before.category_ids != m.category_ids ||
              before.separator_id != m.separator_id ||
              before.ignored_version != m.ignored_version ||
              before.newest_version != m.newest_version ||
              before.update_available != m.update_available)
            continue;
        }
        const auto &r = *it;
        // Hold the ID across setters. A shared QVector can detach on write.
        const auto id = m.id;
        bool changed  = false;
        if (m.source_type != r.source_type || m.source_id != r.source_id ||
            m.source_page_url != r.source_page_url) {
          model->set_source_info(id, r.source_type, r.source_id, r.source_page_url);
          changed = true;
        }
        if (m.is_git != r.is_git || m.git_remote_url != r.git_remote_url) {
          model->set_git_info(id, r.is_git, r.git_remote_url);
          changed = true;
        }
        if (m.update_available != r.update_available ||
            m.newest_version != r.newest_version ||
            m.ignored_version != r.ignored_version) {
          model->set_update_state(id, r.update_available, r.newest_version,
                                  r.ignored_version);
          changed = true;
        }
        if (m.category != r.category || m.category_names != r.category_names ||
            m.category_ids != r.category_ids) {
          model->set_category(id, r.category);
          model->set_category_names(id, r.category_names);
          model->set_category_ids(id, r.category_ids);
          changed = true;
        }
        if (!r.separator_id.isEmpty() && m.separator_id != r.separator_id) {
          model->set_separator_id(id, r.separator_id);
          changed = true;
        }
        if (changed) {
          if (first < 0)
            first = i;
          last = i;
        }
      }
    }
    if (first >= 0)
      emit model->dataChanged(model->index(first, 0),
                              model->index(last, model->columnCount() - 1));
  }
};

void ModListController::on_mod_scan_finished(ui::ModScanResult result,
                                             quint64 generation) {
  if (generation != w_->mod_scan_generation_) {
    // Superseded (a newer refresh or instance switch launched another
    // scan): never apply a stale mod list. w_->loading_ stays true - the newer
    // scan's result clears it when it lands.
    return;
  }

  const auto target = scan_target();
  const bool same_target = displayed_target_ == target;
  if (!result.error.empty()) {
    // After a switch the old rows would act on the wrong instance.
    if (!same_target && !displayed_target_.instance.empty()) {
      w_->mod_model_->remove_all_mods();
      displayed_target_ = {};
    }
    w_->loading_ = false;
    if (std::exchange(sweep_refresh_pending_, false) && same_target)
      load_meta_for_mods();
    engine::Logger::instance().warn(result.error);
    if (w_->status_bar_)
      w_->status_bar_->set_status(tr("%1. Refresh to retry.")
                                      .arg(QString::fromStdString(result.error)));
    return;
  }

  queue_metadata(std::move(result), generation, true);
}

void ModListController::apply_scan(ModScanResult result, const MetadataBatch &batch) {
  const auto target = scan_target();
  const bool same_target = displayed_target_ == target;
  // Capture at completion so selections made while scanning also survive.
  const int scroll_y = w_->mod_view_->verticalScrollBar()->value();
  const int scroll_x = w_->mod_view_->horizontalScrollBar()->value();
  auto *selection = w_->mod_view_->selectionModel();
  QSet<QString> selected_ids;
  QString current_id;
  int current_column = 0;
  if (same_target && selection) {
    auto id_for = [this](const QModelIndex &index) -> QString {
      const auto source =
          w_->sort_proxy_ ? w_->sort_proxy_->mapToMods(index) : index;
      return source.isValid() ? w_->mod_model_->mods().at(source.row()).id : QString();
    };
    for (const auto &index : selection->selectedRows())
      selected_ids.insert(id_for(index));
    if (selection->currentIndex().isValid()) {
      current_id = id_for(selection->currentIndex());
      current_column = selection->currentIndex().column();
    }
  }
  displayed_target_ = target;
  auto &scanned = result.scanned;

  // Apply the per-instance column visibility (defaults on first run; Name is
  // always forced visible). The instance root is known now, so per-instance
  // settings resolve correctly across instance switches.
  restore_mod_column_visibility();

  // Populate an unattached model. Removing every old row from a live
  // proxy repeatedly invalidates selection, ranks and conflict highlights.
  // Only the finished snapshot is ever visible to the view.
  ModList incoming;
  incoming.set_conflict_order_reversed(w_->mod_model_->is_conflict_order_reversed());
  incoming.set_uses_merged(
      w_->knowledge_->get(w_->current_game_id_, "uses_merged", "") == "true");
  incoming.set_nesting_enabled(Settings::instance().modlist_nested(
      QString::fromStdString(w_->current_instance_root_.filename().string())));
  QVector<ModEntry> entries = incoming.mods();  // Pinned pseudo-rows.
  entries.reserve(entries.size() + scanned.size());
  for (const auto &mod : scanned) {
    if (mod.folder_name == "MERGED")
      continue;
    auto &entry = entries.emplaceBack();
    entry.id = QString::fromStdString(mod.folder_name);
    entry.name = QString::fromStdString(mod.display_name);
    entry.is_separator = mod.is_separator;
    entry.content_dir = QString::fromStdString(mod.content_dir.string());
    entry.is_mirrored = mod.is_mirrored;
    entry.mirror_source_missing = mod.mirror_source_missing;
    entry.mirror_source_path = QString::fromStdString(mod.mirror_source_path);
    if (mod.is_separator) {
      entry.separator_color = QString::fromStdString(mod.separator_color);
      continue;
    }
    entry.version = QString::fromStdString(mod.version);
    entry.priority = mod.priority;
    entry.is_game_native = mod.is_game_native;
    entry.installation_ts = mod.install_time;
    entry.changed_ts = mod.changed_time;
    entry.is_fomod = mod.is_fomod;
    entry.root_override = mod.root_override;
    entry.invalid_data = mod.invalid_data;
    entry.no_metadata = mod.no_metadata;
    entry.has_hidden_files = mod.has_hidden_files;
    entry.is_empty = mod.is_empty;
    entry.enabled = mod.enabled;
  }
  incoming.reset_with_order(entries);
  incoming.clear_dirty_priority_ids();  // Provisional rows have no persisted rank.
  populate_profile_states(incoming);
  batch.apply(&incoming);

  // A missing mirror source must suppress the backup in both the conflict
  // request and deployment. Reconcile its marker with the other rows below.
  for (const auto &mod : scanned) {
    if (!mod.is_mirrored || !mod.mirror_source_missing)
      continue;
    const auto id = QString::fromStdString(mod.folder_name);
    incoming.set_mod_enabled(id, false);
    if (!w_->active_profile_) {
      std::string reason;
      const auto backup = w_->mods_dir_path() / mod.folder_name;
      if (!engine::ModScanner::disable_mod(*w_->knowledge_, w_->current_game_id_,
                                           backup, &reason))
        incoming.set_toggle_error(id, QString::fromStdString(reason));
    }
  }

  // Restore metadata ranks and the selected profile before notifying Qt.
  for (const auto &m : incoming.mods()) {
    if (!is_phantom_row(m))
      incoming.set_priority(m.id, batch.priority(m.id));
  }
  restore_order(incoming, &batch);
  w_->mod_model_->adopt_scan(incoming, same_target);
  if (w_->active_profile_)
    w_->queue_->restore_toggles();
  apply_profile_deploy_state();
  w_->loading_ = false;
  sync_mod_ui_state();
  sync_separator_ids();
  apply_mod_filter();

  // load_order can reset the model. Map surviving IDs only after that
  // reset, without unfolding groups or selecting a filtered-out row.
  if (selection && (!selected_ids.isEmpty() || !current_id.isEmpty())) {
    QItemSelection restored;
    QModelIndex current;
    const auto &mods = w_->mod_model_->mods();
    for (int row = 0; row < mods.size(); ++row) {
      const auto &id = mods.at(row).id;
      if (!selected_ids.contains(id) && id != current_id)
        continue;
      auto index = w_->mod_model_->index(row, 0);
      if (w_->sort_proxy_)
        index = w_->sort_proxy_->mapFromMods(index);
      if (!index.isValid())
        continue;
      if (selected_ids.contains(id))
        restored.select(index, index);
      if (id == current_id)
        current = index.siblingAtColumn(current_column);
    }
    selection->select(restored, QItemSelectionModel::ClearAndSelect |
                                    QItemSelectionModel::Rows);
    selection->setCurrentIndex(current, QItemSelectionModel::NoUpdate);
  }

  if (same_target) {
    w_->mod_view_->verticalScrollBar()->setValue(scroll_y);
    w_->mod_view_->horizontalScrollBar()->setValue(scroll_x);
  }

  // Persist the final active profile order, including new rows.
  sync_priorities();

  // Tell the model where Overwrite lives so it can colour the entry
  if (!w_->current_instance_root_.empty()) {
    auto overwrite_dir = w_->overwrite_dir_path();
    w_->mod_model_->set_overwrite_path(QString::fromStdString(overwrite_dir.string()));
  }

  engine::Logger::instance().debug("Loaded " + std::to_string(scanned.size()) +
                                   " mods for " + w_->current_game_name_);

  // A sweep may have finished after this scan read the old badges.
  if (std::exchange(sweep_refresh_pending_, false) && sweep_target_ == target)
    load_meta_for_mods();

  // Update the mod-list counter after the game switch / refresh
  update_mod_count_label();

  // Compute conflict stats for all mods (debounced entry; the scan runs off
  // the main thread per P8.1).
  recompute_conflicts();

  // Populate the Plugins tab from the (now loaded) mod list.
  refresh_plugins_tab();
  // Workspace-k53a: the original code re-ran on_saves_refresh_requested here
  // "because the Saves tab snapshot may predate this load". Since
  // Workspace-ugm3 the saves scan is lazy (first tab show), so there is no
  // eager boot scan to chase here; the game-finished rescan (k53a follow-up)
  // is the only legitimate second trigger. SavesTab::request_scan coalesces
  // overlapping requests as a belt-and-braces guard.
}

void ModListController::apply_profile_mod_states() {
  populate_profile_states(*w_->mod_model_);
  if (w_->active_profile_)
    w_->queue_->restore_toggles();
}

void ModListController::populate_profile_states(ModList &model) {
  if (!w_->active_profile_)
    return;

  // Flush any pending toggle first so the re-read below sees the in-memory
  // state (the delayed writer may still hold an unflushed change - e.g. the
  // user toggled a mod and hit Refresh within the ~5s debounce window).
  if (!w_->active_profile_->flush_modlist_checked()) {
    w_->active_profile_->write_modlist();
    if (w_->status_bar_)
      w_->status_bar_->set_status(tr("Could not save the profile. Keeping pending edits."));
    for (const auto &pm : w_->active_profile_->mods())
      model.set_mod_enabled(QString::fromStdString(pm.mod_id), pm.enabled);
    return;
  }

  // Converge the profile with the scanned mods dir: mods not yet in the
  // profile (freshly installed) are appended DISABLED and persisted (delayed)
  // - MO2's refreshModStatus behavior, where an unlisted mod keeps
  // ModStatus's m_Enabled(false) default and never reaches getActiveMods().
  std::vector<std::string> known_mods;
  std::vector<std::string> foreign_mods;
  for (const auto &m : model.mods()) {
    if (m.is_separator || m.is_overwrite || m.is_merged)
      continue;
    known_mods.push_back(m.id.toStdString());
    if (m.is_game_native)
      foreign_mods.push_back(m.id.toStdString());
  }
  w_->active_profile_->refresh_mod_status(known_mods, foreign_mods);

  // In Default profile for games with a native disable marker (e.g. Isaac's
  // disable.it), trust the on-disk marker state and sync the profile to match
  // it instead of overwriting disk changes made outside GMM.
  const bool trust_disk =
      w_->knowledge_ && !w_->current_game_id_.empty() &&
      engine::PluginDb::default_profile_trusts_disk(
          *w_->knowledge_, w_->current_game_id_, w_->active_profile_->name());
  if (trust_disk) {
    QSet<QString> pending;
    for (const auto &change : w_->pending_changes_)
      pending.insert(change.mod_id);
    for (const auto &change : w_->deferred_disable_queue_)
      pending.insert(QString::fromStdString(change.mod_id));
    for (const auto &m : model.mods()) {
      if (m.is_separator || m.is_overwrite || m.is_merged || m.is_game_native ||
          m.mirror_source_missing || pending.contains(m.id))
        continue;
      w_->active_profile_->set_mod_enabled(m.id.toStdString(), m.enabled);
    }
    return;
  }

  // Apply the profile's enabled state (the per-profile source of truth) on
  // top of the scan result (which reflects the global on-disk disable.it
  // marker). Runs while w_->loading_ is true, so the model-change handlers
  // (save_order, sync_mod_enable_state) early-return and no disk write is
  // triggered from here.
  for (const auto &pm : w_->active_profile_->mods()) {
    model.set_mod_enabled(QString::fromStdString(pm.mod_id), pm.enabled);
  }
}

void ModListController::add_installed_mod(const std::string &folder_name) {
  sync_installed_mod(folder_name);
}

bool ModListController::sync_installed_mod(const std::string &folder_name) {
  if (folder_name.empty())
    return false;
  if (!w_->knowledge_ || w_->current_game_id_.empty())
    return false;

  // Scan just the one folder the install produced - not the whole mods dir.
  std::vector<engine::ScannedMod> scanned;
  try {
    scanned = engine::ModScanner::scan_folder(
        *w_->knowledge_, w_->current_game_id_, w_->mods_dir_path(), folder_name,
        w_->current_instance_root_.empty()
            ? std::vector<std::filesystem::path>{}
            : std::vector<std::filesystem::path>{w_->current_instance_root_});
  } catch (const std::filesystem::filesystem_error &e) {
    engine::Logger::instance().warn(e.what());
    if (w_->status_bar_)
      w_->status_bar_->set_status(
          tr("Could not scan installed mod. Refresh to retry."));
    return false;
  }
  if (scanned.empty())
    return false;

  const auto &mod = scanned.front();

  // If the row already exists (Merge/Replace into an existing folder, or a
  // reinstall), don't add a duplicate - the files changed, so the conflict
  // and Data refreshes below still run.
  const auto id = QString::fromStdString(mod.folder_name);
  bool exists   = false;
  for (const auto &m : w_->mod_model_->mods()) {
    if (m.id == id) {
      exists = true;
      break;
    }
  }
  if (!exists) {
    auto name = QString::fromStdString(mod.display_name);
    auto ver  = QString::fromStdString(mod.version);
    if (mod.is_separator) {
      w_->mod_model_->add_separator(id, name,
                                    QString::fromStdString(mod.separator_color));
      apply_scanned_source(w_->mod_model_, id, mod);
    } else {
      w_->mod_model_->add_mod(id, name, ver, mod.priority, mod.is_game_native,
                              mod.install_time, mod.changed_time);
      // Install-time toggles must already see the scanned source.
      apply_scanned_source(w_->mod_model_, id, mod);
      if (mod.is_fomod)
        w_->mod_model_->set_fomod(id, true);
      if (mod.root_override)
        w_->mod_model_->set_root_override(id, true);
      if (mod.invalid_data)
        w_->mod_model_->set_invalid_data(id, true);
      if (mod.no_metadata)
        w_->mod_model_->set_no_metadata(id, true);
      if (!mod.enabled) {
        // Seed the scanned state without treating it as a user toggle.
        QScopedValueRollback<bool> guard(updating_checkbox_, true);
        w_->mod_model_->toggle_mod(id);
      }

      // Persist the install-time default immediately. apply_profile_mod_states()
      // appends every mod missing from modlist.txt as DISABLED, so a row that
      // merely starts enabled in the model flips back on the next refresh
      // unless the profile and the on-disk sentinel agree. A reinstall into an
      // existing folder takes the other branch and keeps its state.
      //
      // set_mod_enabled() only edits entries the profile already knows, and a
      // fresh install is not one of them yet: converge the profile with the
      // model first (MO2 refreshModStatus appends unlisted mods as DISABLED),
      // flush any pending writer batch, then set the chosen default.
      if (w_->active_profile_) {
        w_->active_profile_->write_modlist_now();
        std::vector<std::string> known_mods;
        std::vector<std::string> foreign_mods;
        for (const auto &m : w_->mod_model_->mods()) {
          if (m.is_separator || m.is_overwrite || m.is_merged)
            continue;
          known_mods.push_back(m.id.toStdString());
          if (m.is_game_native)
            foreign_mods.push_back(m.id.toStdString());
        }
        w_->active_profile_->refresh_mod_status(known_mods, foreign_mods);
      }

      const bool enable = Settings::instance().enable_mods_on_install();
      {
        // The synchronous checkbox handler must also roll back the new profile
        // entry if the install default cannot be applied on disk.
        QScopedValueRollback<QString> installing(installing_mod_id_, id);
        QScopedValueRollback<bool> previous(install_previous_enabled_, mod.enabled);
        if (mod.enabled != enable)
          w_->mod_model_->set_mod_enabled(id, enable);
        else
          sync_mod_enable_state(id, enable);
      }
      if (w_->active_profile_)
        w_->active_profile_->write_modlist_now();
    }
    // Persist the freshly assigned priority (MO2 bottom-of-band) and
    // separator ids, mirroring the full-load tail.
    sync_priorities();
    sync_separator_ids();
  } else {
    // The folder already had a row (Merge/Replace into it, or a reinstall), so
    // there is nothing to insert - but the install rewrote its meta.ini, and a
    // row that only gets its timestamps refreshed keeps showing the version
    // and badges of the install it just replaced. Re-apply everything the
    // insert branch above sets, from the same scan, so the row describes the
    // mod that is now on disk. Free: the scan already read all of it, and no
    // extra Nexus request is made (the newest-version question is separate).
    w_->mod_model_->set_version(id, QString::fromStdString(mod.version));
    w_->mod_model_->set_fomod(id, mod.is_fomod);
    w_->mod_model_->set_root_override(id, mod.root_override);
    w_->mod_model_->set_invalid_data(id, mod.invalid_data);
    w_->mod_model_->set_no_metadata(id, mod.no_metadata);
    // Replace/merge into an existing folder changed its birth/write time,
    // so the Installation/Changed cells must follow (single-row refresh).
    w_->mod_model_->set_timestamps(id, mod.install_time, mod.changed_time);
  }

  // Files changed regardless of whether the row is new: conflicts, Data tab
  // and Plugins tab all reflect the installed content. Unlike the full
  // recompute, the Data tab is refreshed incrementally: the engine's token
  // cache already limits the registry rescan to the new mod's files, and
  // apply_mod() merges only that mod's rows into the existing tree. The scan
  // runs off the main thread (P8.1); the incremental apply runs once the
  // freshly computed registry includes w_ mod.
  request_conflict_scan([this, folder_name]() {
    if (auto *dt = w_->right_panel_->data_tab()) {
      std::string mods_subpath;
      std::string deploy_prefix;
      bool deploy_include_mod_id = false;
      if (w_->knowledge_) {
        mods_subpath = w_->knowledge_->get(w_->current_game_id_, "mods_subpath", "");
        deploy_prefix =
            w_->knowledge_->get(w_->current_game_id_, "deploy_prefix", "Data");
        deploy_include_mod_id =
            w_->knowledge_->get(w_->current_game_id_, "deploy_include_mod_id",
                                "false") == "true";
      }
      dt->apply_mod(w_->last_conflict_registry_, folder_name, w_->mod_model_->mods(),
                    w_->mod_model_->is_conflict_order_reversed(), w_->mods_dir_path(),
                    w_->current_game_mods_dir(), w_->current_game_dir_, mods_subpath,
                    deploy_prefix, deploy_include_mod_id);
    }
  });
  refresh_plugins_tab();

  // Update the mod-list counter after the install
  update_mod_count_label();

  engine::Logger::instance().debug("Added installed mod row: " + folder_name);

  // Which row the install landed in and what it now says. "added" vs
  // "refreshed" is the one fact a row count cannot explain - a Merge or a
  // Replace rewrites a row that was already there - and the version on it is
  // what the user looks for after an update, before anything has asked Nexus.
  engine::Logger::instance().debug(
      "[Flow] mod list: folder='" + folder_name +
      "' row=" + (exists ? std::string("refreshed") : std::string("added")) +
      " name='" + mod.display_name + "' version='" + mod.version + "' priority=" +
      std::to_string(mod.priority) + (mod.is_separator ? " separator=true" : "") +
      (mod.enabled ? "" : " enabled=false") +
      " rows=" + std::to_string(w_->mod_model_->mods().size()));
  return true;
}

void ModListController::focus_installed_mod(const std::string &folder_name) {
  if (folder_name.empty())
    return;
  auto *view = w_->mod_view_;
  if (!view || !w_->mod_model_)
    return;

  const int row = w_->mod_model_->priority_of(QString::fromStdString(folder_name));
  if (row < 0 || row >= w_->mod_model_->mods().size())
    return;

  // A folded band hides the row, so selecting a hidden index scrolls to
  // nothing and reads as "nothing happened". Open the separator that scopes
  // this row first - MO2 opens the parent in onModInstalled too
  // (modlistview.cpp:473-475), the flat equivalent of the same step.
  if (w_->mod_model_->is_row_fold_hidden(row)) {
    for (int sep = row - 1; sep >= 0; --sep) {
      if (!w_->mod_model_->mods()[sep].is_separator)
        continue;
      if (row < w_->mod_model_->separator_band_end(sep)) {
        w_->mod_model_->set_folded(sep, false);
        w_->mod_model_->apply_fold_state();
      }
      break;
    }
  }

  const QModelIndex src_index = w_->mod_model_->index(row, 0);
  QModelIndex index           = src_index;
  if (w_->sort_proxy_)
    index = w_->sort_proxy_->mapFromMods(src_index);
  if (!index.isValid())
    return;
  view->scrollTo(index);
  view->setCurrentIndex(index);
  view->selectionModel()->select(index, QItemSelectionModel::Select |
                                            QItemSelectionModel::Rows);
  // MO2 defers the focus by 50 ms (modlistview.cpp:432-434): the selection
  // change is what triggers the repaint, and focusing the view inside the
  // same event would fight it.
  QTimer::singleShot(50, view, [view] {
    view->setFocus();
  });
}

void ModListController::load_meta_for_mods() {
  load_mod_metadata(w_->mod_model_->mods());
}

void ModListController::load_mod_metadata(QVector<ModEntry> mods) {
  if (!w_->mod_scan_thread_ || w_->loading_ || mods.isEmpty())
    return;
  // A new ticket supersedes the pending read. Keep its rows too when
  // a dialog edit overlaps a sweep or an earlier dialog refresh.
  if (refresh_ticket_)
    mods = w_->mod_model_->mods();
  ModScanResult result;
  for (const auto &row : std::as_const(mods)) {
    if (row.is_separator || is_phantom_row(row))
      continue;
    auto &mod       = result.scanned.emplace_back();
    mod.folder_name = row.id.toStdString();
    mod.content_dir = row.content_dir.toStdString();
  }
  queue_metadata(std::move(result), w_->mod_scan_generation_, false);
}

void ModListController::queue_metadata(ModScanResult result, quint64 generation,
                                       bool scan) {
  // Serialize with the scanner's MO2 import. Only value snapshots cross the
  // thread boundary. A superseding request drops the last strong ticket.
  auto &owner               = scan ? scan_ticket_ : refresh_ticket_;
  owner                     = std::make_shared<int>(0);
  std::weak_ptr<int> ticket = owner;
  // Reuse the read-only request fields only. Computing a deployment ledger
  // is unrelated to metadata and may perform additional disk reads.
  ModScanRequest request;
  request.mods_dir      = w_->mods_dir_path();
  request.instance_root = w_->current_instance_root_;
  request.game_id       = w_->current_game_id_;
  request.knowledge     = *w_->knowledge_;
  auto promise          = std::make_shared<QPromise<MetadataBatch>>();
  auto *watcher         = new QFutureWatcher<MetadataBatch>(this);
  const auto baseline   = scan ? QVector<ModEntry>{} : w_->mod_model_->mods();
  connect(watcher, &QFutureWatcher<MetadataBatch>::finished, this,
          [this, watcher, ticket, generation, scan, baseline] {
            watcher->deleteLater();
            if (ticket.expired() || generation != w_->mod_scan_generation_ ||
                watcher->isCanceled())
              return;
            if (!scan)
              refresh_ticket_.reset();
            auto batch = watcher->future().takeResult();
            if (!batch.result.error.empty()) {
              if (scan)
                on_mod_scan_finished(std::move(batch.result), generation);
              else
                engine::Logger::instance().warn(batch.result.error);
              return;
            }
            if (scan) {
              const auto count = batch.result.scanned.size();
              apply_scan(std::move(batch.result), batch);
              if (generation == w_->mod_scan_generation_)
                ::HookRegistry::instance().dispatch_event("after_scan", w_->current_game_id_,
                                                           count);
            } else {
              batch.apply(w_->mod_model_, &baseline);
            }
          });
  promise->start();
  watcher->setFuture(promise->future());
  QMetaObject::invokeMethod(
      w_->mod_scan_thread_->worker(),
      [promise, request = std::move(request), result = std::move(result), ticket,
       scan]() mutable {
        MetadataBatch batch;
        batch.result = std::move(result);
        try {
          batch.read(request, ticket, scan);
        } catch (const std::exception &e) {
          batch.result.error = std::string("Metadata enrichment failed: ") + e.what();
        } catch (...) {
          batch.result.error = "Unknown metadata enrichment failure";
        }
        promise->addResult(std::move(batch));
        promise->finish();
      },
      Qt::QueuedConnection);
}

void ModListController::restore_mod_column_visibility() {
  if (!w_->mod_header_ || w_->current_instance_root_.empty())
    return;

  const auto key =
      QString::fromStdString(w_->current_instance_root_.filename().string());
  const auto stored     = Settings::instance().modlist_hidden_columns(key);
  const auto hidden_set = QSet<QString>(stored.cbegin(), stored.cend());

  for (int c = ModList::Name; c < ModList::ColumnCount; ++c) {
    const QString name = ModList::column_name(c);
    if (name.isEmpty())
      continue;
    // Name is hard-locked visible; everything else follows the stored set.
    const bool hidden = !w_->mod_header_->is_locked(c) && hidden_set.contains(name);
    w_->mod_header_->setSectionHidden(c, hidden);
  }
}

void ModListController::recompute_conflicts() {
  if (!w_->knowledge_ || w_->current_game_id_.empty() ||
      w_->current_game_dir_.empty()) {
    return;
  }
  // Debounce: coalesce rapid toggle/reorder/refresh requests into one scan.
  if (w_->conflict_debounce_timer_->isActive())
    w_->conflict_debounce_timer_->stop();
  w_->conflict_debounce_timer_->start();
}

void ModListController::start_conflict_scan() {
  request_conflict_scan([this]() {
    refresh_data_tab();
  });
}

void ModListController::request_conflict_scan(std::function<void()> follow_up) {
  std::vector<std::function<void()>> batch;
  if (follow_up)
    batch.push_back(std::move(follow_up));
  launch_conflict_scan_batch(std::move(batch));
}

void ModListController::launch_conflict_scan_batch(
    std::vector<std::function<void()>> follow_ups) {
  if (w_->conflict_scan_running_) {
    // One scan is already in flight. Queue a fresh one (snapshot is rebuilt
    // when it launches, so it reflects the newest state); its follow-ups
    // run after that newer scan lands.
    w_->conflict_scan_pending_ = true;
    for (auto &f : follow_ups)
      if (f)
        w_->conflict_scan_pending_follow_ups_.push_back(std::move(f));
    return;
  }

  // An immediate scan supersedes any pending debounce.
  w_->conflict_debounce_timer_->stop();

  ui::ConflictScanRequest request = build_conflict_scan_request();
  if (request.mod_infos.empty()) {
    // Nothing enabled to scan: mirror the old compute_conflict_state()
    // early-return - the registry is cleared, follow-ups still run so the
    // Data tab (and any incremental install apply) empties.
    w_->last_conflict_registry_.clear();
    conflict_paths_by_owner_.clear();
    for (auto &f : follow_ups)
      if (f)
        f();
    return;
  }

  w_->conflict_scan_running_           = true;
  w_->conflict_scan_active_follow_ups_ = std::move(follow_ups);
  w_->conflict_scan_generation_        = w_->conflict_scan_generation_ + 1;
  if (!w_->conflict_scan_thread_) {
    w_->conflict_scan_thread_ = new ui::ConflictScanThread(w_);
    connect(w_->conflict_scan_thread_->worker(), &ui::ConflictScanWorker::finished,
            this, &ModListController::on_conflict_scan_finished, Qt::UniqueConnection);
  }
  w_->conflict_scan_thread_->start(std::move(request), w_->conflict_scan_generation_);
}

ui::ConflictScanRequest ModListController::build_conflict_scan_request() {
  ui::ConflictScanRequest request;
  request.mods_dir       = w_->mods_dir_path();
  request.extra_mods_dir = w_->current_game_mods_dir();
  request.cache_path     = w_->conflict_cache_path_;

  // Read per-game config from knowledge hooks (needed before mod_infos for
  // overwrite priority)
  request.extensions_csv =
      w_->knowledge_->get(w_->current_game_id_, "conflict_extensions", "");
  request.ignored_csv = w_->knowledge_->get(w_->current_game_id_, "ignored_files", "");
  // Mod folders carry per-mod metadata files the manager itself writes
  // (meta.ini) or that the game reads (metadata.xml / disable marker).
  // Every mod folder has them, so exclude them from conflict counting.
  auto metadata_file =
      w_->knowledge_->get(w_->current_game_id_, "metadata_file", "meta.ini");
  auto disable_file =
      engine::disable_mechanism_for(*w_->knowledge_, w_->current_game_id_);
  for (const auto *f : {&metadata_file, &disable_file}) {
    if (f->empty())
      continue;
    if (request.ignored_csv.find(*f) != std::string::npos)
      continue;
    if (!request.ignored_csv.empty())
      request.ignored_csv += ",";
    request.ignored_csv += *f;
  }
  request.conflict_reversed =
      w_->knowledge_->get(w_->current_game_id_, "conflict_order_reversed", "") ==
      "true";
  request.scan_dirs_csv =
      w_->knowledge_->get(w_->current_game_id_, "conflict_scan_dirs", "");

  // Pin pseudo-mods above all ranked entries. Negative priorities mean
  // unranked, so reserve the first two ranks in reversed games.
  const auto active = engine::profile::ActiveModOrder::for_directory(w_->mods_dir_path());
  for (const auto &mod : w_->mod_model_->mods()) {
    if (mod.is_separator)
      continue;
    const auto id = mod.id.toStdString();
    if (mod.is_overwrite || mod.is_merged) {
      const int offset = mod.is_overwrite ? 0 : 1;
      request.mod_infos.emplace_back(
          id, request.conflict_reversed ? offset : std::numeric_limits<int>::max() - offset);
      continue;
    }
    if (active ? !active->enabled.count(id) : !mod.enabled)
      continue;
    int rank = active ? active->enabled.at(id) : mod.priority;
    if (request.conflict_reversed && rank >= 0)
      rank = std::min(rank, std::numeric_limits<int>::max() - 2) + 2;
    request.mod_infos.emplace_back(id, rank);
  }

  request.invalidate = std::move(w_->conflict_invalidate_pending_);
  w_->conflict_invalidate_pending_.clear();
  return request;
}

void ModListController::on_conflict_scan_finished(ui::ConflictScanResult result,
                                                  quint64 generation) {
  if (generation != w_->conflict_scan_generation_) {
    // Superseded (e.g. an instance switch bumped the generation while w_
    // scan was in flight): never apply a stale result, but the worker is
    // idle now, so any queued requests for the newer state must still run.
    w_->conflict_scan_running_ = false;
    if (w_->conflict_scan_pending_) {
      w_->conflict_scan_pending_ = false;
      auto batch                 = std::move(w_->conflict_scan_pending_follow_ups_);
      w_->conflict_scan_pending_follow_ups_.clear();
      launch_conflict_scan_batch(std::move(batch));
    }
    return;
  }
  w_->conflict_scan_running_ = false;

  apply_conflict_results(result);

  auto follow_ups = std::move(w_->conflict_scan_active_follow_ups_);
  w_->conflict_scan_active_follow_ups_.clear();
  for (auto &f : follow_ups)
    if (f)
      f();
  reload_open_modinfo_dialog();
  // The Conflicts tab otherwise only refreshes on selection change, so a
  // scan landing after the user selected a mod would leave the visible tab
  // showing stale (possibly empty) data. Repush for the current selection.
  refresh_conflicts_tab();

  // A request arrived mid-scan: launch the queued fresh scan now.
  if (w_->conflict_scan_pending_) {
    w_->conflict_scan_pending_ = false;
    auto batch                 = std::move(w_->conflict_scan_pending_follow_ups_);
    w_->conflict_scan_pending_follow_ups_.clear();
    launch_conflict_scan_batch(std::move(batch));
  }
  if (generation == w_->conflict_scan_generation_)
    ::HookRegistry::instance().dispatch_event("conflict_resolution",
                                               w_->current_game_id_, result.registry.size());
}

void ModListController::apply_conflict_results(const ui::ConflictScanResult &result) {
  // "Redundant" mods: every file they provide is won by a higher-priority
  // owner, so nothing the mod provides actually takes effect.
  auto &registry = w_->last_conflict_registry_;
  registry = result.registry;
  // Data and conflict detail views also consume this order directly.
  for (auto &[path, owners] : registry) {
    std::sort(owners.begin(), owners.end(), [&](const auto &a, const auto &b) {
      return engine::conflict_priority_wins(a.second, a.first, b.second, b.first,
                                            result.conflict_reversed);
    });
  }
  std::unordered_set<std::string> owns_files;
  std::unordered_set<std::string> wins_a_file;
  for (const auto &[path, owners] : registry) {
    if (owners.empty())
      continue;
    for (const auto &[owner, _] : owners)
      owns_files.insert(owner);
    const auto &winner = owners.front();
    wins_a_file.insert(winner.first);
  }
  QVector<ModList::ConflictSummary> summaries;
  summaries.reserve(w_->mod_model_->rowCount());
  for (const auto &mod : w_->mod_model_->mods()) {
    const auto id = mod.id.toStdString();
    auto &summary = summaries.emplaceBack();
    const auto stats = result.stats.find(id);
    if (stats != result.stats.end() &&
        (mod.enabled || mod.is_overwrite || mod.is_merged || mod.is_separator)) {
      summary.wins = stats->second.wins;
      summary.losses = stats->second.losses;
    }
    summary.redundant = owns_files.contains(id) && !wins_a_file.contains(id);
  }

  // Build pairwise data from the file registry
  QMap<QString, ui::ConflictPairs> pairs;
  auto add_win = [&](const QString &winner, const QString &loser) {
    auto &w = pairs[winner];
    if (!w.wins_against.contains(loser))
      w.wins_against.append(loser);
  };
  auto add_loss = [&](const QString &loser, const QString &winner) {
    auto &l = pairs[loser];
    if (!l.loses_to.contains(winner))
      l.loses_to.append(winner);
  };
  for (const auto &[path, owners] : registry) {
    if (owners.size() <= 1)
      continue;
    const auto &winner = owners.front();
    auto wq            = QString::fromStdString(winner.first);
    for (const auto &[loser_name, _] : owners) {
      if (loser_name == winner.first)
        continue;
      auto lq = QString::fromStdString(loser_name);
      add_win(wq, lq);
      add_loss(lq, wq);
    }
  }
  w_->mod_model_->set_conflict_pairs(pairs);
  w_->mod_model_->apply_conflict_summary(summaries);
  conflict_paths_by_owner_.clear();
  for (const auto &[path, owners] : registry) {
    for (const auto &entry : owners) {
      auto &paths = conflict_paths_by_owner_[entry.first];
      // The old membership scan emitted each path once, even for repeated owners.
      if (paths.empty() || paths.back() != path)
        paths.push_back(path);
    }
  }
}

void ModListController::reload_open_modinfo_dialog() {
  if (!w_->modinfo_dialog_)
    return;
  const QString id = w_->modinfo_dialog_->current_mod_id();
  if (id.isEmpty())
    return;
  for (const auto &m : w_->mod_model_->mods()) {
    if (m.id == id) {
      w_->modinfo_dialog_->reload_current(build_mod_info_data(m));
      return;
    }
  }
}

void ModListController::refresh_data_tab() {
  auto *dt = w_->right_panel_->data_tab();
  if (!dt)
    return;

  if (w_->last_conflict_registry_.empty() || w_->current_game_id_.empty()) {
    dt->clear_content();
    return;
  }

  auto mods_dir      = w_->mods_dir_path();
  auto game_mods_dir = w_->current_game_mods_dir();

  std::string mods_subpath;
  std::string deploy_prefix;
  bool deploy_include_mod_id = false;
  if (w_->knowledge_) {
    mods_subpath  = w_->knowledge_->get(w_->current_game_id_, "mods_subpath", "");
    deploy_prefix = w_->knowledge_->get(w_->current_game_id_, "deploy_prefix", "Data");
    deploy_include_mod_id =
        w_->knowledge_->get(w_->current_game_id_, "deploy_include_mod_id", "false") ==
        "true";
  }

  dt->show_data(w_->last_conflict_registry_, w_->mod_model_->mods(),
                w_->mod_model_->is_conflict_order_reversed(), mods_dir, game_mods_dir,
                w_->current_game_dir_, mods_subpath, deploy_prefix,
                deploy_include_mod_id);
}

void ModListController::wire_data_tab() {
  auto *dt = w_->right_panel_->data_tab();
  if (!dt || dt == w_->data_tab_widget_)
    return;
  connect(dt, &ui::DataTab::open_requested, this, &ModListController::on_data_open);
  connect(dt, &ui::DataTab::execute_requested, this,
          &ModListController::on_data_execute);
  connect(dt, &ui::DataTab::preview_requested, this,
          &ModListController::on_data_preview);
  connect(dt, &ui::DataTab::add_executable_requested, this,
          &ModListController::on_data_add_executable);
  connect(dt, &ui::DataTab::open_mod_info_requested, this,
          [this](const QString &mod_id) {
            on_data_mod_info(mod_id);
          });
  connect(dt, &ui::DataTab::hide_requested, this, &ModListController::on_data_hide);
  connect(dt, &ui::DataTab::refresh_requested, this,
          &ModListController::recompute_conflicts);
  w_->data_tab_widget_ = dt;
}

void ModListController::on_data_open(const QString &file_path) {
  // The OS decides what can be opened (xdg-open / open / ShellExecuteW);
  // GMM does not pre-judge by extension. False is the hand-off's own report
  // (file gone, handler not startable) - surface it, never fake success.
  if (!engine::open_with_default_handler(
          std::filesystem::path(file_path.toStdString()))) {
    QMessageBox::warning(w_, tr("Open"), tr("Failed to open:\n%1").arg(file_path));
  }
}

void ModListController::on_data_execute(const QString &file_path, bool is_windows_exe,
                                        const QString &vfs_path) {
  // The launch chain deploys via direct symlinks or an overlay, according
  // to the game. Both resolve Data-relative targets under the game root.
  QString target = file_path;
  if (!vfs_path.isEmpty()) {
    std::error_code ec;
    const auto root = std::filesystem::canonical(w_->current_game_dir_, ec);
    if (ec || !std::filesystem::is_directory(root, ec)) {
      QMessageBox::warning(w_, tr("Execute"), tr("Cannot access the game directory."));
      return;
    }
    target = QString::fromStdString((root / vfs_path.toStdString()).string());
  }
  (void)is_windows_exe;  // launch_with_executable derives it from the extension
  // A file registered as an executable launches with its full configured
  // command line (args, working directory, environment - Workspace-oiai).
  // Unregistered files fall back to a path-only launch; the output-to-mod
  // routing is resolved inside launch_with_executable either way.
  QString arguments;
  QString start_in;
  QStringList environment;
  if (const auto *match = Executables::entry_for_path(
          w_->right_panel_->exec_controls()->executable_entries(),
          w_->current_game_dir_, target)) {
    arguments   = match->arguments;
    start_in    = match->start_in;
    environment = match->environment;
  }
  w_->launch_->launch_with_executable(target, {}, arguments, start_in, environment);
}

void ModListController::on_data_preview(const QString &file_path,
                                        const QStringList &provider_paths,
                                        const QStringList &provider_names) {
  if (!w_->preview_window_)
    w_->preview_window_ = new ui::preview::PreviewWindow(w_);
  w_->preview_window_->set_game_id(w_->current_game_id_);
  w_->preview_window_->show_file(file_path, provider_paths, provider_names);
  w_->preview_window_->show();
  w_->preview_window_->raise();
  w_->preview_window_->activateWindow();
}

void ModListController::on_data_add_executable(const QString &file_path,
                                               const QString &default_name,
                                               const QString &physical_path) {
  auto *ec = w_->right_panel_->exec_controls();
  if (!ec)
    return;

  // file_path is the merged-view (deploy-relative) path emitted by the Data
  // tab - stored verbatim. populate_executables / launch resolve it against
  // w_->current_game_dir_, where the overlay mount makes it reachable.

  bool ok            = false;
  const QString name = QInputDialog::getText(w_, tr("Add as Executable"), tr("Name:"),
                                             QLineEdit::Normal, default_name, &ok);
  if (!ok || name.trimmed().isEmpty())
    return;

  // Icon comes from the physical winning copy (DataRealPathRole) - the merged
  // path may not exist on disk until the first deploy w_ session. The
  // extraction is cached by basename so the entry keeps its icon across
  // restarts even with an empty staging dir.
  QIcon icon;
  if (!physical_path.isEmpty())
    icon = ui::extractExeIcon(physical_path, w_->cache_thumbnails_dir_path());
  ec->add_executable(name, file_path, icon);
  w_->launch_->save_executables();
}

void ModListController::update_hidden_flag(const QString &id,
                                           const std::filesystem::path &folder,
                                           bool hid_regular_file) {
  if (hid_regular_file) {
    hidden_scans_.remove(id);
    w_->mod_model_->set_hidden_files(id, true);
    return;
  }

  auto &scan = hidden_scans_[id];
  scan = std::make_shared<HiddenScan>(HiddenScan{w_->mod_scan_generation_});
  std::weak_ptr<HiddenScan> token = scan;
  QPointer<ModListController> self(this);
  const auto target = scan_target();
  const auto instance = folder == w_->overwrite_dir_path() || target.mods.empty()
                            ? folder
                            : target.mods / id.toStdString();
  QThreadPool::globalInstance()->start([self, id, folder, instance, token, target]() {
    // The full scan unions external content with its optional instance copy.
    // Only a complete traversal of both can clear the badge.
    std::optional<bool> result;
    try {
      bool complete = true;
      for (const auto &root : {folder, instance}) {
        std::error_code ec;
        if (root == instance && instance != folder &&
            std::filesystem::symlink_status(root, ec).type() == std::filesystem::file_type::not_found)
          continue;
        std::filesystem::recursive_directory_iterator it(root, ec), end;
        for (; !ec && it != end; it.increment(ec)) {
          if (token.expired())
            return;
          if (engine::is_hidden_file(it->path()) && it->is_regular_file(ec)) {
            result = true;
            break;
          }
          if (ec)
            break;
        }
        if (ec)
          complete = false;
        if (result || instance == folder)
          break;
      }
      if (!result && complete)
        result = false;
    } catch (const std::exception &e) {
      engine::Logger::instance().warn(std::string("Hidden file scan failed: ") + e.what());
    }
    QMetaObject::invokeMethod(
        qApp, [self, id, token, result, target]() {
          const auto active = token.lock();
          if (!self || !active)
            return;
          self->hidden_scans_.remove(id);
          if (result && active->generation == self->w_->mod_scan_generation_ &&
              target == self->scan_target())
            self->w_->mod_model_->set_hidden_files(id, *result);
        },
        Qt::QueuedConnection);
  });
}

ui::ModInfoData ModListController::build_mod_info_data(const ModEntry &mod) {
  ui::ModInfoData data;
  data.id                = mod.id;
  data.name              = mod.name;
  data.version           = mod.version;
  data.color             = mod.separator_color;
  data.enabled           = mod.enabled;
  data.is_separator      = mod.is_separator;
  data.is_overwrite      = mod.is_overwrite;
  data.is_game_native    = mod.is_game_native;
  data.is_merged         = mod.is_merged;
  data.priority          = mod.priority;
  data.conflict_wins     = mod.conflict_wins;
  data.conflict_losses   = mod.conflict_losses;
  data.conflict_reversed = w_->mod_model_->is_conflict_order_reversed();

  data.source_type     = mod.source_type;
  data.source_id       = mod.source_id;
  data.source_page_url = mod.source_page_url;
  data.is_git          = mod.is_git;
  data.git_remote_url  = mod.git_remote_url;
  // Folder birth time, used by the LoversLab Source panel to detect
  // out-of-date mods (compare [LoversLab]date_modified against this).
  data.installation_ts = mod.installation_ts;
  // From the plugin identity, not a knowledge hook (there is none named
  // "nexus_domain") - drives the Source-tab Visit-on-Nexus URL AND the
  // Nexus Refresh API call (games/{domain}/mods/{id}.json).
  data.nexus_domain = current_nexus_domain();

  // Sources the current game supports (download_sources knowledge, display
  // names like "Nexus") - gates which sub-tabs the Source tab shows.
  const auto sources_csv =
      w_->knowledge_ ? w_->knowledge_->get(w_->current_game_id_, "download_sources", "")
                     : "";
  for (const auto &part :
       QString::fromStdString(sources_csv).split(',', Qt::SkipEmptyParts))
    data.supported_sources.append(part.trimmed());

  const auto metadata_file =
      w_->knowledge_
          ? w_->knowledge_->get(w_->current_game_id_, "metadata_file", "meta.ini")
          : std::string("meta.ini");
  data.metadata_file = QString::fromStdString(metadata_file);

  const auto mods_subpath =
      w_->knowledge_ ? w_->knowledge_->get(w_->current_game_id_, "mods_subpath", "")
                     : "";
  data.data_subpath = QString::fromStdString(mods_subpath);

  std::filesystem::path mod_folder;
  if (mod.is_overwrite)
    mod_folder = w_->overwrite_dir_path();
  else
    mod_folder = w_->resolve_mod_folder(mod.id.toStdString(), mods_subpath,
                                        mod.content_dir.toStdString());
  data.mod_dir       = QDir(QString::fromStdString(mod_folder.string()));
  data.instance_root = QString::fromStdString(w_->current_instance_root_.string());

  // Settings can clear the registry independently. Resolve indexed paths
  // against the live registry so a clear never leaves stale owner lists.
  const auto indexed = conflict_paths_by_owner_.find(mod.id.toStdString());
  if (!w_->last_conflict_registry_.empty() &&
      indexed != conflict_paths_by_owner_.end()) {
    for (const auto &path : indexed->second) {
      const auto entry = w_->last_conflict_registry_.find(path);
      if (entry == w_->last_conflict_registry_.end())
        continue;
      ui::ModInfoData::Owners owner_list;
      owner_list.reserve(entry->second.size());
      for (const auto &[owner, prio] : entry->second)
        owner_list.emplace_back(QString::fromStdString(owner), prio);
      data.conflicts.emplace_back(QString::fromStdString(path), std::move(owner_list));
    }
  }

  const auto mods_dir = w_->mods_dir_path();
  const auto resolve  = [mods_dir, root = w_->current_instance_root_,
                         id      = mod.id.toStdString(),
                         content = mod.content_dir.toStdString()] {
    return engine::ManagerMetadata::resolve(mods_dir, root, id, content);
  };
  data.load_meta = [resolve]() {
    engine::ModMeta meta;
    if (!resolve().read(meta))
      return engine::ModMeta{};
    return meta;
  };
  data.save_meta = [resolve](const engine::ModMeta &meta) {
    const auto files = resolve();
    engine::ModMeta existing;
    return files.read(existing) && files.save(meta);
  };

  // Actions wired to MainWindow.
  const QString mod_dir_str = QString::fromStdString(mod_folder.string());
  data.open_explorer        = [mod_dir_str]() {
    QDesktopServices::openUrl(QUrl::fromLocalFile(mod_dir_str));
  };
  data.open_file = [](const QString &path) {
    QDesktopServices::openUrl(QUrl::fromLocalFile(path));
  };
  data.preview_file = [this](const QString &path) {
    // PreviewWindow falls back internally for unsupported types, but gate
    // here too so a stray call degrades to the OS handler, never a blank
    // window (same fallback as the ConflictsTab receiver).
    if (!ui::preview::PreviewWindow::supports(path)) {
      QDesktopServices::openUrl(QUrl::fromLocalFile(path));
      return;
    }
    on_data_preview(path, {}, {});
  };
  data.open_url = [](const QString &url) {
    WebLink::open(url);
  };
  data.hide_file = [this, mod_id = mod.id, mod_folder, target = scan_target()](
                       const QString &abs, bool hide) {
    if (target != scan_target())
      return false;
    const std::filesystem::path p(abs.toStdString());
    std::error_code ec;
    const bool hid_regular_file = hide && std::filesystem::is_regular_file(p, ec);
    const bool ok = hide ? engine::hide_file(p) : engine::unhide_file(p);
    if (ok)
      update_hidden_flag(mod_id, mod_folder, hid_regular_file);
    return ok;
  };
  data.set_mod_color = [this, mod_id = mod.id](const QColor &c) {
    if (c.isValid())
      w_->mod_model_->set_mod_color(mod_id, c);
    else
      w_->mod_model_->clear_mod_color(mod_id);
  };
  // Recompute is debounced + async now (P8.1); the dialog is reloaded with
  // the fresh conflict data from reload_open_modinfo_dialog() once the scan
  // lands, so no eager reload with stale data here.
  data.refresh_conflicts = [this]() {
    recompute_conflicts();
  };
  if (!mod.is_separator && ModStore::removal_block_reason(mod).isEmpty()) {
    data.delete_mod = [this, mod_id = mod.id]() -> bool {
      const auto result = mod_store_->remove({mod_id});
      if (!result.all_ok())
        QMessageBox::warning(w_, QObject::tr("Delete Mod"), result.failed.first().reason);
      return result.all_ok();
    };
  }

  // Live Nexus lookup for the Nexus tab's Refresh button. The source id
  // is read from the sidecar AT FETCH TIME, not from the dialog-open
  // snapshot: attaching a source via the Add Source dialog writes the
  // sidecar mid-session, and a snapshot capture would keep fetching the
  // old (empty) id until the dialog is closed and reopened (Workspace-xdld).
  const QString domain  = data.nexus_domain;
  const QString src_id  = mod.source_id;
  data.fetch_nexus_info = [domain, src_id, load = data.load_meta]() {
    QString live_id = src_id;
    if (load) {
      const QString sidecar_id = QString::fromStdString(load().source_id());
      if (!sidecar_id.isEmpty())
        live_id = sidecar_id;
    }
    auto *provider = dynamic_cast<engine::Source::Nexus::Provider *>(
        engine::Source::Registry::instance().provider_for("nexus"));
    if (!provider || domain.isEmpty() || live_id.isEmpty())
      return engine::Source::Nexus::ModInfoResult{};
    return provider->fetch_mod_info(domain.toStdString(), live_id.toStdString());
  };

  // Live LoversLab lookup for the LoversLab tab's Refresh button.
  // Prefer the page URL (carries the slug); fall back to the bare file
  // id. Both are accepted by Provider::fetch_mod_info. The fetcher is
  // only wired when the LoversLab provider is registered (it always is
  // in the app, but tests can swap providers and the panel should not
  // crash on a missing one). Like the Nexus fetcher above, both values
  // are re-read from the sidecar at fetch time (Workspace-xdld).
  const QString ll_src_id   = mod.source_id;
  const QString ll_page_url = mod.source_page_url;
  data.fetch_loverslab_info = [ll_src_id, ll_page_url, load = data.load_meta]() {
    QString live_id  = ll_src_id;
    QString live_url = ll_page_url;
    if (load) {
      const auto meta          = load();
      const QString sidecar_id = QString::fromStdString(meta.source_id());
      if (!sidecar_id.isEmpty())
        live_id = sidecar_id;
      const QString sidecar_url = QString::fromStdString(meta.source_page_url());
      if (!sidecar_url.isEmpty())
        live_url = sidecar_url;
    }
    auto *provider = dynamic_cast<engine::Source::LoversLab::Provider *>(
        engine::Source::Registry::instance().provider_for("loverslab"));
    if (!provider)
      return engine::Source::LoversLab::ModInfoResult{};
    // Prefer the full page URL when we have one - the slug survives the
    // round-trip and the JSON-LD `url` field will agree.
    const std::string arg =
        !live_url.isEmpty() ? live_url.toStdString() : live_id.toStdString();
    return provider->fetch_mod_info(arg);
  };

  // Live ModPub lookup for the ModPub tab's Refresh button. Prefer the
  // page URL (carries the game-slug and the slug-suffix); fall back to
  // the bare numeric mod id. mod.pub has no API, so the fetcher is
  // guest-only (the page is guest-visible, downloads are not). Values are
  // re-read from the sidecar at fetch time (Workspace-xdld).
  const QString mp_src_id   = mod.source_id;
  const QString mp_page_url = mod.source_page_url;
  data.fetch_modpub_info    = [mp_src_id, mp_page_url, load = data.load_meta]() {
    QString live_id  = mp_src_id;
    QString live_url = mp_page_url;
    if (load) {
      const auto meta          = load();
      const QString sidecar_id = QString::fromStdString(meta.source_id());
      if (!sidecar_id.isEmpty())
        live_id = sidecar_id;
      const QString sidecar_url = QString::fromStdString(meta.source_page_url());
      if (!sidecar_url.isEmpty())
        live_url = sidecar_url;
    }
    auto *provider = dynamic_cast<engine::Source::ModPub::Provider *>(
        engine::Source::Registry::instance().provider_for("modpub"));
    if (!provider)
      return engine::ModPubModInfoResult{};
    // Prefer the full page URL when we have one - the JSON-LD `url`
    // field will agree and the parser back-fills game_slug from it.
    const std::string arg =
        !live_url.isEmpty() ? live_url.toStdString() : live_id.toStdString();
    return provider->fetch_mod_info(arg);
  };

  return data;
}

// Column -> Mod Info tab for a plain double-click (MO2's modlistview.cpp
// double-click; GMM renames MO2's Nexus tab to Source). -1 means the
// dialog opens on the last-used tab (Name, Fold, Installation, Changed,
// Priority). GMM has no Notes/Game/Mod-ID columns, so those MO2 mappings
// have no target here - a GMM difference, not a gap.
int ModListController::mod_info_tab_for_column(int column) {
  switch (column) {
  case ModList::Conflicts:
  case ModList::Flags:
    return static_cast<int>(ui::ModInfoTabId::Conflicts);
  case ModList::Category:
    return static_cast<int>(ui::ModInfoTabId::Categories);
  case ModList::Source:
  case ModList::SourceId:
  case ModList::Version:
    return static_cast<int>(ui::ModInfoTabId::Source);
  default:
    return -1;  // last-used tab
  }
}

void ModListController::on_data_mod_info(const QString &mod_id, int initial_tab) {
  const auto *initial = w_->mod_model_->find_mod(mod_id);
  if (!initial)
    return;
  auto mod_data = build_mod_info_data(*initial);

  std::vector<std::pair<QString, bool>> nav_list;
  nav_list.reserve(w_->mod_model_->mods().size());
  for (const auto &mod : w_->mod_model_->mods()) {
    nav_list.emplace_back(mod.id, mod.is_separator);
  }

  ui::ModInfoDialog dlg(std::move(mod_data), std::move(nav_list),
                        static_cast<ui::ModInfoTabId>(initial_tab), w_);
  dlg.set_data_builder([this](const QString &id) -> ui::ModInfoData {
    if (const auto *mod = w_->mod_model_->find_mod(id))
      return build_mod_info_data(*mod);
    return {};
  });
  w_->modinfo_dialog_ = &dlg;
  dlg.exec();
  w_->modinfo_dialog_.clear();
  // Snapshot only surviving edited rows before updating the model. Navigation
  // and conflict reloads can both flush pending tab edits.
  QVector<ModEntry> edited;
  for (const auto &id : dlg.edited_mod_ids()) {
    if (const auto *mod = w_->mod_model_->find_mod(id))
      edited.push_back(*mod);
  }
  if (!edited.isEmpty())
    load_mod_metadata(std::move(edited));
}

void ModListController::on_data_hide(const QString &file_path, const QString &mod_id,
                                     bool hide) {
  const auto p  = std::filesystem::path(file_path.toStdString());
  const bool ok = hide ? engine::hide_file(p) : engine::unhide_file(p);
  if (!ok) {
    QMessageBox::warning(
        w_, tr("Hide File"),
        tr("Failed to %1 the file.").arg(hide ? tr("hide") : tr("un-hide")));
    return;
  }
  if (const auto *mod = w_->mod_model_->find_mod(mod_id)) {
    auto folder = w_->mods_dir_path() / mod_id.toStdString();
    if (mod->is_overwrite)
      folder = w_->overwrite_dir_path();
    else if (!mod->content_dir.isEmpty())
      folder = std::filesystem::path(mod->content_dir.toStdString());
    update_hidden_flag(mod_id, folder, false);
  }
  // The rename happens inside a subdirectory (e.g. Data/...), which does NOT
  // change the mod root's quick token - the conflict cache would keep serving
  // the pre-rename file list and the tab would show the old name as a normal
  // file (with no real path, so no file menu). Drop the owning mod's cached
  // entry so the next scan re-scans it and surfaces the hidden/un-hidden
  // state. The invalidation is applied by the scan worker (before it reads
  // the cache), so it is only ever touched on the worker thread.
  w_->conflict_invalidate_pending_.insert(mod_id.toStdString());
  recompute_conflicts();
}

void ModListController::refresh_conflicts_tab() {
  auto *ct = w_->right_panel_ ? w_->right_panel_->conflicts_tab() : nullptr;
  if (!ct || !w_->mod_view_ || !w_->mod_model_)
    return;
  const QModelIndex current = w_->mod_view_->selectionModel()->currentIndex();
  int cur_row               = current.isValid() ? current.row() : -1;
  if (w_->sort_proxy_ && current.isValid())
    cur_row = w_->sort_proxy_->mapToMods(current).row();
  const auto &mods = w_->mod_model_->mods();
  if (cur_row < 0 || cur_row >= mods.size() || mods[cur_row].is_separator ||
      mods[cur_row].is_overwrite) {
    ct->clear_content();
    return;
  }
  // Push conflict data to the ConflictsTab
  ct->show_conflicts(mods[cur_row].id, mods, w_->last_conflict_registry_,
                     w_->mod_model_->conflict_pairs(),
                     w_->mod_model_->is_conflict_order_reversed());
}

void ModListController::queue_diagnostics() {
  using Registry = engine::DiagnosticsRegistry;
  using Messages = Registry::Messages;
  auto &registry = Registry::instance();
  auto job = registry.prepare(w_->current_game_id_, w_->plugins_db_);
  if (!job)
    return;

  // Keep one running collection and only the newest pending refresh.
  auto cancelled = std::make_shared<std::atomic_bool>(false);
  diagnostics_cancelled_ = cancelled;
  std::vector<std::string> names;
  for (const auto &plugin : w_->plugins_db_.plugins())
    names.push_back(plugin.name);
  auto start = [this, job = std::move(job), cancelled, names = std::move(names),
                game = w_->current_game_id_, dir = w_->current_game_dir_,
                profile = w_->current_profile_name_, generation = registry.generation(),
                preload = w_->plugin_db_generation_, plugins_version = plugin_generation_]() mutable {
    diagnostics_running_ = true;
    auto *watcher = new QFutureWatcher<Messages>(this);
    connect(watcher, &QObject::destroyed, [cancelled]() { *cancelled = true; });
    connect(watcher, &QFutureWatcher<Messages>::finished, this,
            [this, watcher, cancelled, names = std::move(names), game, dir,
             profile, generation, preload, plugins_version]() {
      watcher->deleteLater();
      diagnostics_running_ = false;
      if (pending_diagnostics_) {
        auto next = std::move(pending_diagnostics_);
        pending_diagnostics_ = {};
        next();
        return;
      }
      if (*cancelled || w_->loading_ || game != w_->current_game_id_ ||
          dir != w_->current_game_dir_ || profile != w_->current_profile_name_ ||
          preload != w_->plugin_db_generation_ || plugins_version != plugin_generation_ ||
          generation != Registry::instance().generation())
        return;

      auto rows = watcher->future().takeResult();
      auto &plugins = w_->plugins_db_.plugins_mutable();
      if (rows.size() != plugins.size() || names.size() != plugins.size())
        return;
      for (size_t i = 0; i < names.size(); ++i)
        if (names[i] != plugins[i].name)
          return;
      bool changed = false;
      for (size_t i = 0; i < rows.size(); ++i) {
        changed |= plugins[i].messages != rows[i];
        plugins[i].messages = std::move(rows[i]);
      }

      auto *pt = w_->right_panel_ ? w_->right_panel_->plugins_tab() : nullptr;
      if (!changed || !pt || pt != w_->plugins_tab_widget_)
        return;
      // PluginView renders tooltips and flags together during set_plugins.
      auto *table = pt->table();
      const auto selected = pt->selected_plugin_names();
      const int y = table->verticalScrollBar()->value();
      const int x = table->horizontalScrollBar()->value();
      {
        QSignalBlocker block(table);
        pt->set_plugins(plugins);
        for (int i = 0; i < table->rowCount(); ++i) {
          auto *item = table->item(i, 0);
          if (item && selected.contains(item->text()))
            table->selectionModel()->select(table->model()->index(i, 0),
                QItemSelectionModel::Select | QItemSelectionModel::Rows);
        }
      }
      w_->right_panel_->reapply_current_filter();
      table->verticalScrollBar()->setValue(y);
      table->horizontalScrollBar()->setValue(x);
      rebuild_plugin_highlight_index();
      on_mod_selection_changed();
      on_plugin_selection_changed();
    });
    auto promise = std::make_shared<QPromise<Messages>>();
    promise->start();
    watcher->setFuture(promise->future());
    QThreadPool::globalInstance()->start([promise, job = std::move(job), cancelled]() {
      try {
        promise->addResult(job(*cancelled));
      } catch (const std::exception &e) {
        engine::Logger::instance().warn(std::string("Plugin diagnostics failed: ") + e.what());
        promise->addResult(Messages{});
      }
      promise->finish();
    });
  };
  if (diagnostics_running_)
    pending_diagnostics_ = std::move(start);
  else
    start();
}

void ModListController::refresh_plugins_tab(bool write_back) {
  if (w_->loading_)
    return;
  ++plugin_generation_;
  if (diagnostics_cancelled_)
    *diagnostics_cancelled_ = true;
  pending_diagnostics_ = {};
  // V2 reports game-wide problems, independent of ESP support or row count.
  auto *pt = w_->right_panel_ ? w_->right_panel_->plugins_tab() : nullptr;
  if (pt) {
    QStringList problems;
    if (w_->plugin_loader_ && !w_->current_game_id_.empty()) {
      for (const auto &message :
           w_->plugin_loader_->game_diagnostics(w_->current_game_id_))
        problems.append(QString::fromStdString(message).toHtmlEscaped());
    }
    pt->setToolTip(problems.isEmpty() ? QString()
                                      : QStringLiteral("<qt>%1</qt>").arg(
                                            problems.join(QStringLiteral("<br>"))));
  }
  if (!w_->knowledge_ || w_->current_game_id_.empty() ||
      w_->current_game_dir_.empty()) {
    w_->plugins_tab_widget_ = nullptr;
    w_->plugin_owner_index_.clear();
    w_->plugin_row_by_name_.clear();
    return;  // game without plugin support
  }

  const auto settings = engine::PluginDb::discovery_settings(
      *w_->knowledge_, w_->current_game_id_,
      Settings::instance().force_enable_core_files());
  if (settings.game_native.empty()) {
    w_->plugins_db_ = engine::PluginDb::Database{};
    w_->plugin_owner_index_.clear();
    w_->plugin_row_by_name_.clear();
    if (pt)
      pt->set_plugins({});
    return;
  }

  const auto key = w_->profiles_dir_path() / w_->current_profile_name_;
  if (const auto pending = pending_plugin_saves_.find(key);
      pending != pending_plugin_saves_.end()) {
    w_->plugins_db_ = pending->second;
    if (!write_back || !retry_plugin_save()) {
      display_plugins();
      return;
    }
  }

  // Profile membership is finalized after the scan (including missing
  // mirrors). A preload started before that point may have stale owners.
  // T6: when the concurrently-preloaded DB (launch_plugin_db_preload) is
  // ready, adopt it and skip the synchronous disk read entirely. Otherwise
  // fall back to it - and drop the pending preload so a late-landing result
  // can't clobber the fresher synchronous read.
  bool adopted = !w_->active_profile_ && adopt_preloaded_plugin_db();
  if (!adopted && w_->preload_pending_) {
    w_->preload_pending_ = false;
    w_->preloaded_plugin_db_.reset();
  }
  if (!adopted) {
    w_->plugins_db_.discover(w_->current_game_dir_, w_->mods_dir_path(), settings);
  }

  // A persisted profile is the source of truth once it exists; only a first
  // run (no profile yet) enables everything and writes it.
  const auto profiles_dir = w_->profiles_dir_path();
  bool applied            = false;
  if (!profiles_dir.empty()) {
    bool repaired = false;
    applied = w_->plugins_db_.load_profile(profiles_dir, w_->current_profile_name_,
                                           &repaired);
    if (repaired && write_back)  // core plugins below user ones - persist the heal
      persist_plugins(w_->plugins_db_);
  }
  if (!applied) {
    w_->plugins_db_.set_all_enabled();
    w_->plugins_db_.set_missing_masters();
    if (!profiles_dir.empty() && write_back)
      persist_plugins(w_->plugins_db_);
  }
  w_->plugins_db_.generate_mod_indexes();
  display_plugins();
}

void ModListController::display_plugins() {
  if (w_->plugin_loader_)  // plugin-supplied diagnostics land in the tooltip
    queue_diagnostics();

  // The Archives tab is a peek, not a work surface: only materialize it once
  // the user has actually opened it, so a game that never shows the tab pays
  // nothing for the listing.
  refresh_archives_tab();
  // The widget push runs only once the tab is built (Workspace-j6ty). The
  // tab_materialized handler re-runs this refresh on first show, so the
  // freshly built tab is populated from the already-refreshed model above.
  auto *pt = w_->right_panel_ ? w_->right_panel_->plugins_tab() : nullptr;
  if (!pt)
    return;
  if (pt != w_->plugins_tab_widget_) {  // tab was (re)created - wire it
    connect(pt, &ui::PluginsTab::toggle_requested, this,
            &ModListController::on_plugin_toggle);
    connect(pt, &ui::PluginsTab::reorder_requested, this,
            &ModListController::on_plugin_reorder);
    connect(pt, &ui::PluginsTab::lock_requested, this,
            &ModListController::on_plugin_lock);
    // Ctrl+Up / Ctrl+Down on the plugin table: shift the selected rows one
    // place (MO2 PluginList::shiftPluginsPriority). The engine skips rows it
    // cannot move (locked, core, or off the end of the list), so an
    // impossible shift reports nothing rather than erroring.
    connect(pt, &ui::PluginsTab::shift_requested, this,
            [this](const std::vector<int> &rows, int offset) {
              const auto moved = w_->plugins_db_.shift_priorities(rows, offset);
              if (moved.empty())
                return;
              save_plugin_edit();
            });
    connect(pt, &ui::PluginsTab::set_all_requested, this,
            &ModListController::on_plugin_set_all);
    connect(pt, &ui::PluginsTab::refresh_requested, this, [this]() {
      refresh_plugins_tab();
      // set_plugins() rebuilds the rows and clears row-hidden states;
      // re-apply the active text filter so rows and counter stay
      // consistent with the filter box.
      if (w_->right_panel_)
        w_->right_panel_->reapply_current_filter();
    });
    // Backup / restore points for the load order. Manual
    // only, exactly like MO2's two toolbar slots (mainwindow.cpp:3841,3897).
    connect(pt, &ui::PluginsTab::backup_requested, this, [this]() {
      backup_actions_->create_load_order_backup();
    });
    connect(pt, &ui::PluginsTab::restore_requested, this, [this]() {
      if (retry_plugin_save())
        backup_actions_->restore_load_order_backup();
    });
    connect(pt->table(), &QTableWidget::itemSelectionChanged, this,
            &ModListController::on_plugin_selection_changed);
    // Double-clicking a plugin row acts on the mod that owns it (MO2 parity):
    // plain opens that mod's Mod Info dialog, Ctrl reveals its folder in the
    // OS file manager. The view already drops unowned (game-Data) rows;
    // openable_mod_row drops the rest - an owner that is not a real mod has
    // no dialog to show and no folder to reveal.
    connect(pt, &ui::PluginsTab::mod_info_requested, this,
            [this](const std::string &owner) {
              const QString id = QString::fromStdString(owner);
              // Guarded as a plain lookup: the pointer must not outlive the
              // call below, whose modal dialog can reshape the mod model.
              if (!openable_mod_row(w_->mod_model_, id))
                return;
              on_data_mod_info(id);
            });
    connect(
        pt, &ui::PluginsTab::reveal_requested, this, [this](const std::string &owner) {
          const ModEntry *entry =
              openable_mod_row(w_->mod_model_, QString::fromStdString(owner));
          if (!entry)
            return;
          // Same resolution as the mod list's Ctrl+Double-Click.
          const auto mods_subpath =
              w_->knowledge_
                  ? w_->knowledge_->get(w_->current_game_id_, "mods_subpath", "")
                  : "";
          const std::filesystem::path folder = w_->resolve_mod_folder(
              entry->id.toStdString(), mods_subpath, entry->content_dir.toStdString());
          if (folder.empty())
            return;
          QDesktopServices::openUrl(
              QUrl::fromLocalFile(QString::fromStdString(folder.string())));
        });
    w_->plugins_tab_widget_ = pt;
  }
  pt->set_plugins(w_->plugins_db_.plugins());
  rebuild_plugin_highlight_index();
  // Rows and the selection indexes were rebuilt; re-apply any highlights the
  // user still has active.
  on_mod_selection_changed();
  on_plugin_selection_changed();

  // P1.3 event bus: mirror MO2 onRefreshed (plugin list rebuilt).
  engine::EventBus::instance().dispatch(engine::events::kPluginListRefreshed, "{}");
}

void ModListController::refresh_archives_tab() {
  populate_archives_tab(w_->active_profile_ &&
                        w_->active_profile_->automatic_archive_invalidation());
}

void ModListController::populate_archives_tab(bool invalidation) {
  if (!w_->right_panel_)
    return;
  // The Archives tab is a peek, not a work surface: only materialize it once
  // the user has actually opened it, so a game that never shows the tab pays
  // nothing for the listing.
  auto *tab = w_->right_panel_->archives_tab();
  if (!tab)
    return;

  const bool supported = w_->active_profile_ && w_->launch_ &&
      w_->launch_->profile_archive_invalidation(*w_->active_profile_, false).supported;
  tab->set_profile_invalidation(invalidation, supported);
  // Profile entries are names, not trusted filesystem paths. Keep them in
  // profile order, then append archives discovered through enabled plugins.
  QStringList names;
  if (w_->active_profile_) {
    for (const auto &archive : w_->active_profile_->read_archives()) {
      const auto name = QString::fromStdString(archive);
      if (!names.contains(name, Qt::CaseInsensitive))
        names.append(name);
    }
  }

  // Every archive the ENABLED Bethesda plugin files load (plugin_database.cpp
  // fills GamePlugin::archives from the sibling .bsa/.ba2 of each plugin), in
  // load order, deduplicated. MO2 builds the same set from the loaded plugins
  // (mainwindow.cpp:1922-2090).
  QStringList missing;
  QStringList verified;
  for (const auto &plugin : w_->plugins_db_.plugins()) {
    if (!plugin.enabled)
      continue;
    for (const auto &archive : plugin.archives) {
      const QString name = QString::fromStdString(archive);
      if (!names.contains(name, Qt::CaseInsensitive))
        names.append(name);
      // A plugin names its archives by prefix, so the file on disk may carry a
      // suffix; resolve against the plugin's own folder rather than guessing.
      std::error_code ec;
      if (std::filesystem::exists(plugin.full_path.parent_path() / archive, ec))
        verified.append(name);
      else if (!ec)
        missing.append(name);
    }
  }
  tab->set_archives(names, missing, verified);
}

void ModListController::run_loot_sort() {
  if (pending_loot_ || w_->loading_ || w_->current_game_id_.empty() ||
      w_->current_game_dir_.empty() || !w_->knowledge_)
    return;

  const std::string loot_game_id =
      w_->knowledge_->get(w_->current_game_id_, "loot_game_id", "");
  if (loot_game_id.empty()) {
    if (w_->status_bar_)
      w_->status_bar_->set_status(tr("This game has no LOOT support"));
    return;
  }

  // A fresh plugin DB: mods may have changed since the last render, and the
  // request must carry each plugin's current winning path.
  refresh_plugins_tab();

  engine::Sorter::Loot::Request request;
  request.game_id      = w_->current_game_id_;
  request.loot_game_id = loot_game_id;
  request.masterlist_repo =
      w_->knowledge_->get(w_->current_game_id_, "loot_masterlist_repo", loot_game_id);
  request.game_dir    = w_->current_game_dir_;
  request.profile_dir = w_->profiles_dir_path() / w_->current_profile_name_;
  request.platform    = w_->platform_;
  for (const auto &p : w_->plugins_db_.plugins()) {
    request.plugins.push_back({p.name, p.full_path});
  }
  if (request.plugins.empty()) {
    if (w_->status_bar_)
      w_->status_bar_->set_status(tr("No plugins to sort"));
    return;
  }

  // gmm_lootcli ships next to the manager binary (build tree and install
  // tree alike); fall back to a PATH search.
  request.cli_path =
      QCoreApplication::applicationDirPath().toStdString() + "/gmm_lootcli";
  if (!std::filesystem::is_regular_file(request.cli_path)) {
    if (const char *path_env = std::getenv("PATH")) {
      std::istringstream ss(path_env);
      std::string token;
      while (std::getline(ss, token, ':')) {
        auto candidate = std::filesystem::path(token) / "gmm_lootcli";
        if (std::filesystem::is_regular_file(candidate)) {
          request.cli_path = candidate;
          break;
        }
      }
    }
  }

  pending_loot_ = LootContext{w_->current_instance_root_, request.game_dir,
                              w_->profiles_dir_path(), request.game_id,
                              w_->current_profile_name_, w_->plugin_db_generation_,
                              plugin_generation_};
  if (!w_->loot_sort_thread_) {
    w_->loot_sort_thread_ = new ui::LootSortThread(w_);
    connect(w_->loot_sort_thread_->worker(), &ui::LootSortWorker::progress, this,
            &ModListController::on_loot_progress, Qt::UniqueConnection);
    connect(w_->loot_sort_thread_->worker(), &ui::LootSortWorker::finished, this,
            &ModListController::on_loot_finished, Qt::UniqueConnection);
  }
  if (w_->status_bar_)
    w_->status_bar_->set_status(tr("Sorting load order with LOOT…"));
  // The report popup opens when the sort starts, not when it finishes
  // (MO2 runLoot, loot.cpp:960-984: the LootDialog is exec()ed right after
  // loot.start(), so it is on screen for the whole run). Reused if the user
  // left the previous one open.
  if (!loot_dialog_) {
    loot_dialog_ = new ui::LootReportDialog(w_);
    loot_dialog_->setAttribute(Qt::WA_DeleteOnClose);
  }
  loot_dialog_->set_stage(tr("Running LOOT..."));
  loot_dialog_->show();
  loot_dialog_->raise();
  // gmm_lootcli is a real external subprocess (engine::Sorter::Loot::run_sort
  // -> run_captured, engine/util/process_utils.h:66), so the Workarounds
  // lock_gui setting governs it: LockUI is gated on the setting, exactly like
  // MO2's lockGUI gate over ProcessRunner (processrunner.cpp:873-880). Taken
  // here, after every refusal above, so no early return can strand it, and
  // released in on_loot_finished - the single point all exit paths reach.
  loot_locked_ = w_->lock_ui(LockReason::LockUI);
  w_->loot_sort_thread_->start(std::move(request));
}

void ModListController::on_loot_progress(int stage, const QString &) {
  static const QStringList kStageNames = {
      QString(),                     // 0 - none
      tr("Checking masterlist…"),    // 1
      tr("Updating masterlist…"),    // 2
      tr("Loading masterlists…"),    // 3
      tr("Reading plugins…"),        // 4
      tr("Sorting plugins…"),        // 5
      tr("Writing load order…"),     // 6
      tr("Parsing LOOT messages…"),  // 7
      tr("Load order sorted"),       // 8
  };
  if (!w_->status_bar_ && !loot_dialog_)
    return;
  QString text;
  if (stage >= 0 && stage < kStageNames.size() && !kStageNames.at(stage).isEmpty())
    text = kStageNames.at(stage);
  // MO2 LootDialog::setProgress (lootdialog.cpp:96-107) writes the same stage
  // name into the dialog's progress line; ours has two places to write it.
  if (!text.isEmpty()) {
    if (w_->status_bar_)
      w_->status_bar_->set_status(text);
    if (loot_dialog_)
      loot_dialog_->set_stage(text);
  }
  // MO2 StatusBar::setProgress drives its bar from a step counter exactly
  // like this. Stages 1..8 are the whole run, so stage 8 is 100% and hides
  // the bar again; anything below 0 leaves it alone.
  if (w_->status_bar_ && stage >= 0 && stage < kStageNames.size())
    w_->status_bar_->set_progress(stage * 100 / (kStageNames.size() - 1));
}

void ModListController::on_loot_finished(engine::Sorter::Loot::Result result) {
  if (!pending_loot_)
    return;
  // The run is over on every path below, failure included, so the bar comes
  // down here rather than at each exit. The message that replaces it is set
  // by whichever branch is taken.
  if (w_->status_bar_)
    w_->status_bar_->set_progress(-1);
  // Mirror of the lock run_loot_sort took, released on the same "every path
  // passes through here" rule. Conditional on having actually engaged it: with
  // lock_gui off the lock was declined, and an unconditional unlock here would
  // lift an install's OutputRequired lock - the one lock that is never
  // optional - whenever a sort happened to finish during one.
  if (loot_locked_) {
    loot_locked_ = false;
    w_->unlock_ui();
  }
  const auto context = std::move(*pending_loot_);
  pending_loot_.reset();
  if (w_->loading_ || context.instance_root != w_->current_instance_root_ ||
      context.game_dir != w_->current_game_dir_ || context.game_id != w_->current_game_id_ ||
      context.profiles_dir != w_->profiles_dir_path() ||
      context.profile != w_->current_profile_name_ ||
      context.preload_generation != w_->plugin_db_generation_ ||
      context.plugin_generation != plugin_generation_) {
    const auto reason = tr("LOOT result discarded because the game, profile, or plugins changed.");
    if (w_->status_bar_)
      w_->status_bar_->set_status(reason);
    if (loot_dialog_)
      loot_dialog_->show_error(reason);
    return;
  }
  if (!result.ok) {
    engine::Logger::instance().warn("LOOT sort failed: " + result.error);
    const QString reason = QString::fromStdString(result.error);
    if (w_->status_bar_)
      w_->status_bar_->set_status(tr("LOOT sort failed: %1").arg(reason));
    if (loot_dialog_)
      loot_dialog_->show_error(reason);
    return;
  }

  std::string err;
  if (!w_->plugins_db_.apply_load_order(result.sorted_names, &err)) {
    const QString reason = QString::fromStdString(err);
    if (w_->status_bar_)
      w_->status_bar_->set_status(tr("LOOT sort could not be applied: %1").arg(reason));
    if (loot_dialog_)
      loot_dialog_->show_error(reason);
    return;
  }
  const bool saved = persist_plugins(w_->plugins_db_);
  // Per-plugin LOOT findings (MO2 LootDialog::showReport -> addLootReport
  // parity, lootdialog.cpp:287-295): replace the previous run's reports so
  // tooltips and emblems reflect this sort.
  w_->plugins_db_.clear_loot_reports();
  w_->plugins_db_.set_loot_reports(result.reports);
  // Game-wide LOOT messages (MO2 Loot::Report::messages, loot.cpp:244-250):
  // MO2 puts them in the Loot dialog's report pane, first, ahead of the
  // per-plugin sections - the popup, and nowhere else. MO2 does NOT also log
  // them: LootDialog::log (lootdialog.cpp:275-283) forwards lootcli's own log
  // lines at Warning and above to MO2's log, not the report's messages. So
  // the console relay that stood in for the missing popup is gone, because the
  // popup is here.
  if (loot_dialog_)
    loot_dialog_->show_report(result.general_messages, result.stats);
  ++plugin_generation_;
  display_plugins();
  if (!saved)
    return;
  if (w_->status_bar_) {
    QString summary =
        tr("Load order sorted by LOOT (%1 plugins)").arg(result.sorted_names.size());
    // Run statistics, MO2's Loot::Stats::toMarkdown (loot.cpp:303-308):
    // elapsed seconds plus the two versions that produced the order.
    if (result.stats.time > 0 || !result.stats.loot_version.empty()) {
      summary += tr(" - stats: %1s, lootcli %2, loot %3")
                     .arg(result.stats.time / 1000.0, 0, 'f', 2)
                     .arg(QString::fromStdString(result.stats.lootcli_version))
                     .arg(QString::fromStdString(result.stats.loot_version));
    }
    w_->status_bar_->set_status(summary);
  }
}

bool ModListController::retry_plugin_save() {
  const auto dir = w_->profiles_dir_path();
  const auto &name = w_->current_profile_name_;
  const auto pending = pending_plugin_saves_.find(dir / name);
  if (pending == pending_plugin_saves_.end())
    return true;
  return persist_plugins(pending->second);
}

bool ModListController::persist_plugins(const engine::PluginDb::Database &db) {
  const auto dir = w_->profiles_dir_path();
  const auto &name = w_->current_profile_name_;
  const auto key = dir / name;
  if (!dir.empty() && !name.empty() && db.save_profile(dir, name)) {
    pending_plugin_saves_.erase(key);
    return true;
  }
  // A retry already owns its snapshot. Only copy on a failed live edit.
  if (&db == &w_->plugins_db_)
    pending_plugin_saves_.insert_or_assign(key, db);
  QMessageBox::warning(w_, tr("Plugins"),
                       tr("Could not save all plugin files for %1. Changes are in "
                          "memory only. Check permissions and free space, then "
                          "refresh Plugins to retry.").arg(QString::fromStdString(name)));
  return false;
}

void ModListController::save_plugin_edit(bool rebuild_rows) {
  ++plugin_generation_;
  persist_plugins(w_->plugins_db_);
  if (!rebuild_rows) {
    if (auto *pt = w_->right_panel_->plugins_tab())
      pt->sync_enabled(w_->plugins_db_.plugins());
    return;
  }
  display_plugins();
  if (w_->right_panel_)
    w_->right_panel_->reapply_current_filter();
}

void ModListController::on_plugin_toggle(const std::string &name, bool enabled) {
  std::string err;
  if (!w_->plugins_db_.set_enabled(name, enabled, &err)) {
    auto *pt = w_->right_panel_->plugins_tab();
    if (pt)
      pt->sync_enabled(w_->plugins_db_.plugins());
    if (!err.empty())
      QMessageBox::warning(w_, tr("Plugins"), QString::fromStdString(err));
    return;
  }
  save_plugin_edit(false);
  // P1.3 event bus: mirror MO2 onPluginStateChanged.
  engine::EventBus::instance().dispatch(engine::events::kPluginStateChanged,
                                        engine::json_obj({
                                            {"plugin", name},
                                            {"enabled", enabled ? "1" : "0"},
                                        }));
}

void ModListController::on_plugin_set_all(bool enabled) {
  // MO2 confirms before the bulk toggle (pluginlistcontextmenu.cpp:38-48):
  // "Really enable all plugins?" - it rewrites the whole load order, so it is
  // worth one question.
  const auto answer = QMessageBox::question(
      w_, tr("Plugins"),
      enabled ? tr("Really enable all plugins?") : tr("Really disable all plugins?"),
      QMessageBox::Yes | QMessageBox::No, QMessageBox::No);
  if (answer != QMessageBox::Yes)
    return;
  if (!w_->plugins_db_.set_all_user_enabled(enabled)) {
    QMessageBox::information(w_, tr("Plugins"),
                             tr("Every plugin is already %1.")
                                 .arg(enabled ? tr("enabled") : tr("disabled")));
    return;
  }
  save_plugin_edit();
  engine::EventBus::instance().dispatch(engine::events::kPluginStateChanged,
                                        engine::json_obj({
                                            {"plugin", "*"},
                                            {"enabled", enabled ? "1" : "0"},
                                        }));
}

void ModListController::on_plugin_reorder(int from_row, int to_row) {
  // Capture the moved plugin's name before the reorder so the event carries
  // it (refresh_plugins_tab() rebuilds rows right after the move).
  std::string moved_name;
  const auto &plugins_before = w_->plugins_db_.plugins();
  if (from_row >= 0 && from_row < static_cast<int>(plugins_before.size()))
    moved_name = plugins_before[static_cast<size_t>(from_row)].name;

  std::string err;
  if (!w_->plugins_db_.move_plugin(from_row, to_row, &err)) {
    if (!err.empty())
      QMessageBox::warning(w_, tr("Plugins"), QString::fromStdString(err));
    return;
  }
  save_plugin_edit();
  // P1.3 event bus: mirror MO2 onPluginMoved.
  engine::EventBus::instance().dispatch(engine::events::kPluginMoved,
                                        engine::json_obj({
                                            {"plugin", moved_name},
                                            {"from", std::to_string(from_row)},
                                            {"to", std::to_string(to_row)},
                                        }));
}

void ModListController::on_plugin_lock(const std::string &name, bool locked) {
  std::string err;
  if (!w_->plugins_db_.set_locked(name, locked, &err)) {
    if (!err.empty())
      QMessageBox::warning(w_, tr("Plugins"), QString::fromStdString(err));
    return;
  }
  save_plugin_edit();
}

void ModListController::rebuild_plugin_highlight_index() {
  w_->plugin_owner_index_.clear();
  w_->plugin_row_by_name_.clear();
  const auto &plugins = w_->plugins_db_.plugins();
  w_->plugin_row_by_name_.reserve(static_cast<int>(plugins.size()));
  for (size_t i = 0; i < plugins.size(); ++i) {
    const auto &p = plugins[i];
    w_->plugin_row_by_name_.insert(QString::fromStdString(p.name), static_cast<int>(i));
    if (!p.owner_mod.empty())
      w_->plugin_owner_index_[QString::fromStdString(p.owner_mod)].append(
          QString::fromStdString(p.name));
  }
}

void ModListController::on_mod_selection_changed() {
  auto *pt = w_->right_panel_ ? w_->right_panel_->plugins_tab() : nullptr;
  if (!pt || w_->plugin_row_by_name_.isEmpty())
    return;

  const auto &mods = w_->mod_model_->mods();
  QVector<QString> contained;
  QSet<QString> seen_contained;
  contained.reserve(w_->plugin_row_by_name_.size());

  for (const QString &sel_id : selected_mod_ids()) {
    const auto *mp = w_->mod_model_->find_mod(sel_id);
    if (!mp)
      continue;
    const auto &m = *mp;
    if (m.is_separator || m.is_overwrite || m.is_merged)
      continue;

    // Mods own the plugins whose owner_mod matches their id (MO2's
    // highlightPlugins, via DirectoryEntry origin - GMM's owner_mod is the
    // winning origin already).
    const auto it = w_->plugin_owner_index_.constFind(m.id);
    if (it != w_->plugin_owner_index_.constEnd()) {
      for (const auto &name : it.value()) {
        if (seen_contained.contains(name))
          continue;
        seen_contained.insert(name);
        contained.append(name);
      }
    }
    // Unmanaged (game-native / stray) mod: its plugin is the game file with
    // the same name, as long as no mod wins that file.
    if (m.is_game_native) {
      const auto nit = w_->plugin_row_by_name_.constFind(m.id);
      if (nit != w_->plugin_row_by_name_.constEnd()) {
        const auto &p = w_->plugins_db_.plugins()[nit.value()];
        if (p.owner_mod.empty() && !seen_contained.contains(m.id)) {
          seen_contained.insert(m.id);
          contained.append(m.id);
        }
      }
    }
  }
  pt->set_contained_plugins(contained);
}

void ModListController::on_plugin_selection_changed() {
  auto *pt = w_->right_panel_ ? w_->right_panel_->plugins_tab() : nullptr;
  if (!pt)
    return;

  const QStringList selected = pt->selected_plugin_names();
  QSet<QString> highlighted_mods;
  QVector<QString> masters;
  QSet<QString> seen_masters;

  for (const auto &name : selected) {
    const auto it = w_->plugin_row_by_name_.constFind(name);
    if (it == w_->plugin_row_by_name_.constEnd())
      continue;
    const auto &p = w_->plugins_db_.plugins()[it.value()];
    // Owning mod: owner_mod, or the unmanaged mod row for game-owned files
    // (MO2's plugin-list selection -> setHighlightedMods).
    const QString owner =
        p.owner_mod.empty() ? name : QString::fromStdString(p.owner_mod);
    highlighted_mods.insert(owner);
    // Masters of the selected plugin render plugin_list_master.
    for (const auto &master : p.masters) {
      const QString m = QString::fromStdString(master);
      if (!w_->plugin_row_by_name_.contains(m) || seen_masters.contains(m))
        continue;
      seen_masters.insert(m);
      masters.append(m);
    }
  }
  w_->mod_model_->set_highlighted_mods(highlighted_mods);
  pt->set_master_plugins(masters);
}

void ModListController::on_image_diff_requested(const QString &relative_path) {
  if (!w_->plugin_loader_ || !w_->plugin_loader_->has_image_diff())
    return;

  // Collect all mods that own w_ file from the conflict registry
  auto it = w_->last_conflict_registry_.find(relative_path.toStdString());
  if (it == w_->last_conflict_registry_.end() || it->second.size() < 2)
    return;

  const auto &owners = it->second;
  std::vector<std::string> source_paths;
  source_paths.reserve(owners.size());

  auto mods_dir = w_->mods_dir_path();
  const std::filesystem::path game_mods_dir =
      w_->knowledge_ ? engine::resolve_game_mods_dir(
                           w_->current_game_id_, w_->current_game_dir_, *w_->knowledge_)
                     : std::filesystem::path{};

  for (const auto &[mod_name, _] : owners) {
    // Check instance mods dir first, then game native mods dir. The registry
    // key is CI-normalized (filename lowercased), so resolve through
    // resolve_registry_file - an exact exists() misses mixed-case names.
    auto abs_path =
        engine::resolve_registry_file(mods_dir, mod_name, relative_path.toStdString());
    if (!abs_path.empty()) {
      source_paths.push_back(abs_path.string());
      continue;
    }
    if (!game_mods_dir.empty()) {
      abs_path = engine::resolve_registry_file(game_mods_dir, mod_name,
                                               relative_path.toStdString());
      if (!abs_path.empty()) {
        source_paths.push_back(abs_path.string());
        continue;
      }
    }
  }

  if (source_paths.size() < 2)
    return;

  // Compute output path - write to MERGED pseudo-mod folder
  std::filesystem::path output_path =
      w_->mods_dir_path() / "MERGED" / relative_path.toStdString();
  std::error_code ec;
  std::filesystem::create_directories(output_path.parent_path(), ec);

  // Invoke the image diff provider
  const auto &provider = w_->plugin_loader_->image_diff_provider();
  if (provider.fn) {
    std::vector<const char *> c_paths;
    c_paths.reserve(source_paths.size());
    for (const auto &p : source_paths)
      c_paths.push_back(p.c_str());

    std::string out_str = output_path.string();
    provider.fn(c_paths.data(), c_paths.size(), out_str.c_str(), provider.user_data);
  }
}

void ModListController::on_conflict_file_open(const QString &mod_id,
                                              const QString &relative_path) {
  const QString abs = conflict_file_abs_path(mod_id, relative_path);
  if (!abs.isEmpty())
    QDesktopServices::openUrl(QUrl::fromLocalFile(abs));
}

void ModListController::on_conflict_file_preview(const QString &mod_id,
                                                 const QString &relative_path) {
  const QString abs = conflict_file_abs_path(mod_id, relative_path);
  if (abs.isEmpty())
    return;
  // Fall back to OS-open when no preview handler exists (MO2 parity).
  if (!ui::preview::PreviewWindow::supports(abs)) {
    QDesktopServices::openUrl(QUrl::fromLocalFile(abs));
    return;
  }
  on_data_preview(abs, {}, {});
}

void ModListController::on_conflict_file_reveal(const QString &mod_id,
                                                const QString &relative_path) {
  const QString abs = conflict_file_abs_path(mod_id, relative_path);
  if (abs.isEmpty())
    return;
  QDesktopServices::openUrl(QUrl::fromLocalFile(QFileInfo(abs).absolutePath()));
}

QString ModListController::conflict_file_abs_path(const QString &mod_id,
                                                  const QString &relative_path) const {
  // Resolve the owning mod's on-disk copy: instance mods dir first, then
  // the game-native mods dir (same order as on_image_diff_requested). The
  // registry key is CI-normalized (filename lowercased), so resolve through
  // resolve_registry_file - an exact exists() misses mixed-case names.
  const std::string rel = relative_path.toStdString();
  auto abs_path =
      engine::resolve_registry_file(w_->mods_dir_path(), mod_id.toStdString(), rel);
  if (!abs_path.empty())
    return QString::fromStdString(abs_path.string());
  const std::filesystem::path game_mods_dir =
      w_->knowledge_ ? engine::resolve_game_mods_dir(
                           w_->current_game_id_, w_->current_game_dir_, *w_->knowledge_)
                     : std::filesystem::path{};
  if (!game_mods_dir.empty()) {
    abs_path = engine::resolve_registry_file(game_mods_dir, mod_id.toStdString(), rel);
    if (!abs_path.empty())
      return QString::fromStdString(abs_path.string());
  }
  return {};
}

void ModListController::setup_mod_list_context_menu() {
  mod_context_menu_->setup_mod_list_context_menu();
}

void ModListController::add_category_menus(QMenu &menu, const QString &mod_id) {
  mod_context_menu_->add_category_menus(menu, mod_id);
}

void ModListController::remove_selected_mods() {
  mod_actions_->remove_selected_mods();
}

void ModListController::move_to_separator(const QString &mod_id,
                                          const QString &sep_id) {
  mod_actions_->move_to_separator(mod_id, sep_id);
}

void ModListController::send_to_separator(const QString &mod_id) {
  mod_actions_->send_to_separator(mod_id);
}

void ModListController::send_to_highest_priority(const QString &id) {
  mod_actions_->send_to_highest_priority(id);
}

void ModListController::send_to_lowest_priority(const QString &id) {
  mod_actions_->send_to_lowest_priority(id);
}

void ModListController::send_to_highest_in_separator(const QString &id) {
  mod_actions_->send_to_highest_in_separator(id);
}

void ModListController::send_to_lowest_in_separator(const QString &id) {
  mod_actions_->send_to_lowest_in_separator(id);
}

void ModListController::send_to_first_conflict(const QString &id) {
  mod_actions_->send_to_first_conflict(id);
}

void ModListController::send_to_last_conflict(const QString &id) {
  mod_actions_->send_to_last_conflict(id);
}

void ModListController::priority_move_selected(int step) {
  mod_actions_->priority_move_selected(step);
}

QStringList ModListController::selected_mod_ids() const {
  return mod_actions_->selected_mod_ids();
}

void ModListController::toggle_selected_mods(bool enabled) {
  mod_actions_->toggle_selected_mods(enabled);
}

void ModListController::toggle_root_override(const QStringList &ids, bool on) {
  mod_actions_->toggle_root_override(ids, on);
}

QString ModListController::current_nexus_domain() const {
  if (w_->plugin_loader_ && !w_->current_game_id_.empty()) {
    for (const auto &p : w_->plugin_loader_->plugins()) {
      if (p.game_id == w_->current_game_id_)
        return QString::fromStdString(p.nexus_domain);
    }
  }
  return {};
}

SourceVisitInfo ModListController::source_visit_info(const QString &source_type,
                                                     const QString &source_id,
                                                     const QString &page_url) const {
  if (source_type == "steam") {
    return {tr("Visit on Workshop"),
            QString("https://steamcommunity.com/sharedfiles/filedetails/?id=%1")
                .arg(source_id)};
  }
  if (source_type == "nexus") {
    // The game domain comes from the plugin identity (e.g.
    // "skyrimspecialedition") - NEVER the mod id, and there is no
    // "nexus_domain" knowledge hook to read. Empty domain = disabled Visit.
    const QString domain = current_nexus_domain();
    if (domain.isEmpty())
      return {tr("Visit on Nexus"), QString()};
    return {tr("Visit on Nexus"),
            QString("https://www.nexusmods.com/%1/mods/%2").arg(domain, source_id)};
  }
  if (source_type == "loverslab") {
    // The stored page URL (the download link minus its ?do=download query)
    // wins - the slug cannot be reconstructed from the file id alone.
    QString url = page_url;
    if (url.isEmpty() && !source_id.isEmpty())
      url = QString("https://www.loverslab.com/files/file/%1/").arg(source_id);
    return {tr("Visit on LoversLab"), url};
  }
  if (source_type == "moddb") {
    return {tr("Visit on ModDB"),
            QString("https://www.moddb.com/mods/%1").arg(source_id)};
  }
  if (source_type == "modpub") {
    // The stored page URL (carries the game-slug and the slug-suffix) wins
    // - the slug cannot be reconstructed from the bare mod id alone.
    // Fall back to the bare https://mod.pub/<id>/ form when only the id
    // is known (panel lazy init, no page URL yet).
    QString url = page_url;
    if (url.isEmpty() && !source_id.isEmpty())
      url = QString("https://mod.pub/mods/%1/").arg(source_id);
    return {tr("Visit on ModPub"), url};
  }
  auto label = source_type;
  if (!label.isEmpty()) {
    label[0] = label[0].toUpper();
  }
  return {tr("Visit on %1").arg(label), QString()};
}

void ModListController::visit_selected_mod_source() {
  const QStringList ids = selected_mod_ids();
  if (ids.isEmpty())
    return;
  const auto *entry_p = w_->mod_model_->find_mod(ids.first());
  if (!entry_p)
    return;
  const auto &entry = *entry_p;
  if (entry.is_overwrite || entry.is_separator || entry.is_game_native)
    return;
  const auto src =
      source_visit_info(entry.source_type, entry.source_id, entry.source_page_url);
  if (src.url.isEmpty())
    return;
  WebLink::open(src.url);
}

QString ModListController::create_separator_named(const QString &name,
                                                  const QString &color) {
  return mod_actions_->create_separator_named(name, color);
}

void ModListController::create_separator() {
  mod_actions_->create_separator();
}

void ModListController::create_empty_mod() {
  mod_actions_->create_empty_mod();
}

void ModListController::import_archives(const QStringList &paths) {
  if (w_->current_instance_root_.empty())
    return;
  auto dl_dir = w_->downloads_dir_path();
  std::error_code ec;
  std::filesystem::create_directories(dl_dir, ec);

  QStringList skipped;
  for (const auto &path : paths) {
    QFileInfo fi(path);
    auto dest = dl_dir / fi.fileName().toStdString();

    // A name collision is not proof that the existing file is this archive.
    // Never mark an unrelated download complete or replace it implicitly.
    const auto target = QString::fromStdString(dest.string());
    if (QFile::exists(target)) {
      w_->right_panel_->show_downloads_tab();
      if (fi != QFileInfo(target))
        skipped.append(fi.fileName());
      continue;
    }
    if (!QFile::copy(path, target)) {
      skipped.append(fi.fileName());
      continue;
    }

    // Match the directory scanner's key, including the archive extension.
    const auto id = fi.fileName().toStdString();
    if (auto *dt = w_->right_panel_->ensure_downloads_tab()) {
      if (dt->add_download(id, fi.completeBaseName().toStdString(), "Manual", dest))
        dt->mark_complete(id, true);
      w_->right_panel_->show_downloads_tab();
    }
  }
  if (!skipped.isEmpty())
    QMessageBox::warning(w_, tr("Import archives"),
                         tr("These files already exist in Downloads or could not be copied:\n%1")
                             .arg(skipped.join('\n')));
}

void ModListController::export_modlist() {
  if (w_->current_game_id_.empty())
    return;
  const QString path = FileDialogMemory::get_save_file_name(
      "export-modlist", w_, tr("Export Modlist"), QString(),
      tr("CSV files (*.csv);;All files (*)"));
  if (path.isEmpty())
    return;

  QFile f(path);
  if (!f.open(QIODevice::WriteOnly)) {
    QMessageBox::warning(w_, tr("Export Modlist"), tr("Failed to write file."));
    return;
  }

  auto write_row = [&](const QStringList &fields) {
    QStringList escaped;
    escaped.reserve(fields.size());
    for (const auto &field : fields)
      escaped << csv_escape(field);
    f.write(escaped.join(",").toUtf8());
    f.write("\n");
  };

  write_row({QStringLiteral("type"), QStringLiteral("priority"), QStringLiteral("name"),
             QStringLiteral("source_link"), QStringLiteral("color"),
             QStringLiteral("modid"), QStringLiteral("folder_name")});

  const auto &mods = w_->mod_model_->mods();
  int exported     = 0;
  for (int i = 0; i < mods.size(); ++i) {
    const auto &m = mods[i];
    if (m.is_overwrite || m.is_merged)
      continue;
    if (m.is_separator) {
      write_row({QStringLiteral("separator"), QString::number(i), m.name, QString(),
                 m.separator_color, QString(), m.id});
    } else {
      QString source;
      if (!m.source_type.isEmpty())
        source = source_visit_info(m.source_type, m.source_id, m.source_page_url).url;
      write_row({QStringLiteral("mod"), QString::number(i), m.name, source, QString(),
                 m.source_id, m.id});
    }
    ++exported;
  }
  f.close();
  engine::Logger::instance().info("Modlist exported: " + std::to_string(exported) +
                                  " entries");
}

void ModListController::import_modlist() {
  if (w_->current_game_id_.empty())
    return;
  const QString path = FileDialogMemory::get_open_file_name(
      "import-modlist", w_, tr("Import Modlist"), QString(),
      tr("CSV files (*.csv);;All files (*)"));
  if (path.isEmpty())
    return;

  QFile f(path);
  if (!f.open(QIODevice::ReadOnly)) {
    QMessageBox::warning(w_, tr("Import Modlist"), tr("Failed to open file."));
    return;
  }
  auto rows = parse_csv(f.readAll());
  f.close();

  if (rows.empty()) {
    QMessageBox::warning(w_, tr("Import Modlist"), tr("Invalid modlist file."));
    return;
  }

  // Skip the header row if present
  size_t start = 0;
  if (rows[0].value(0).trimmed() == QLatin1String("type"))
    start = 1;

  // Match by strict priority: modid > folder name > display name. Each
  // criterion gets its own full pass so an early name collision can't
  // shadow a later, stronger folder/modid match.
  auto find_row = [this](const QString &modid, const QString &folder_name,
                         const QString &name, bool want_separator) -> int {
    const auto &mods = w_->mod_model_->mods();
    auto match_any   = [&mods, want_separator](const QString &key,
                                               QString ModEntry::*field) -> int {
      if (key.isEmpty())
        return -1;
      for (int i = 0; i < mods.size(); ++i) {
        const auto &m = mods[i];
        if (m.is_overwrite || m.is_merged)
          continue;
        if (m.is_separator != want_separator)
          continue;
        if ((m.*field).compare(key, Qt::CaseInsensitive) == 0)
          return i;
      }
      return -1;
    };
    int idx = match_any(modid, &ModEntry::source_id);
    if (idx < 0)
      idx = match_any(folder_name, &ModEntry::id);
    if (idx < 0)
      idx = match_any(name, &ModEntry::name);
    return idx;
  };

  // Batch the reorder with disk syncs suppressed; persist once at the end.
  w_->loading_ = true;
  int placed   = 0;
  int created  = 0;
  int missing  = 0;
  int cursor   = 0;
  for (size_t r = start; r < rows.size(); ++r) {
    const auto &row     = rows[r];
    QString type        = row.value(0).trimmed().toLower();
    QString name        = row.value(2).trimmed();
    QString modid       = row.value(5).trimmed();
    QString folder_name = row.value(6).trimmed();
    bool is_separator   = (type == QLatin1String("separator"));

    int idx = is_separator ? find_row(QString(), folder_name, name, true)
                           : find_row(modid, folder_name, name, false);
    if (idx < 0 && is_separator && !name.isEmpty()) {
      QString color = row.value(4).trimmed();
      if (create_separator_named(name, color.isEmpty() ? QString() : color).isEmpty()) {
        ++missing;
        continue;
      }
      ++created;
      idx = find_row(QString(), QString(), name, true);
    }
    if (idx < 0) {
      ++missing;
      continue;
    }

    const auto &mods = w_->mod_model_->mods();
    if (idx != cursor)
      w_->mod_model_->move_mod(mods[idx].id, cursor);
    ++cursor;
    ++placed;
  }
  w_->loading_ = false;

  save_order();
  sync_priorities();
  sync_separator_ids();
  apply_mod_filter();

  // Bulk reorder - conflict winners changed, rescan (debounced, Workspace-x78q).
  recompute_conflicts();

  const int total = static_cast<int>(rows.size() - start);
  engine::Logger::instance().info("Modlist import: " + std::to_string(placed) + " of " +
                                  std::to_string(total) + " placed, " +
                                  std::to_string(created) + " separators created, " +
                                  std::to_string(missing) + " missing");
  QMessageBox::information(w_, tr("Import Modlist"),
                           tr("Placed %1 of %2 entries in order. %3 "
                              "separator(s) created. %4 not found.")
                               .arg(placed)
                               .arg(total)
                               .arg(created)
                               .arg(missing));
}

void ModListController::open_folder(ui::FolderKind kind) {
  std::filesystem::path target;
  switch (kind) {
  case ui::FolderKind::Game:
    target = w_->current_game_dir_;
    break;
  case ui::FolderKind::MyGames:
  case ui::FolderKind::Inis:
    // INIs live in the profile folder when local INIs are on, else in the
    // game's My Games folder (MO2's openIniFolder semantics).
    if (kind == ui::FolderKind::Inis && Settings::instance().local_inis()) {
      target = w_->profiles_dir_path() / w_->current_profile_name_;
    } else {
      target = w_->game_mygames_dir();
    }
    break;
  case ui::FolderKind::Instance:
    target = w_->current_instance_root_;
    break;
  case ui::FolderKind::Mods:
    target = w_->mods_dir_path();
    break;
  case ui::FolderKind::Profile:
    target = w_->profiles_dir_path() / w_->current_profile_name_;
    break;
  case ui::FolderKind::Downloads:
    target = w_->downloads_dir_path();
    break;
  case ui::FolderKind::Install:
    target = QCoreApplication::applicationDirPath().toStdString();
    break;
  case ui::FolderKind::Plugins:
    target =
        std::filesystem::path(QCoreApplication::applicationDirPath().toStdString()) /
        "plugins";
    break;
  case ui::FolderKind::Themes:
    target =
        engine::theme_search_dirs(QCoreApplication::applicationDirPath().toStdString())
            .front();
    break;
  case ui::FolderKind::Logs:
    // The directory the logger was pointed at, i.e. the one holding
    // gamemodmanager.log - not the crash-dump cache beside it. They are
    // different directories on every platform.
    target = engine::Logger::instance().log_dir();
    break;
  }

  if (target.empty())
    return;

  std::error_code ec;
  if (!std::filesystem::exists(target, ec))
    std::filesystem::create_directories(target, ec);
  QDesktopServices::openUrl(
      QUrl::fromLocalFile(QString::fromStdString(target.string())));
}

void ModListController::create_separator_at_row(int row) {
  mod_actions_->create_separator_at_row(row);
}

void ModListController::rename_mod_inline(int row) {
  mod_actions_->rename_mod_inline(row);
}

void ModListController::apply_rename(int row, const QString &name) {
  mod_actions_->apply_rename(row, name);
}

void ModListController::delete_separator(int row) {
  mod_actions_->delete_separator(row);
}

void ModListController::select_color_for_selected() {
  mod_actions_->select_color_for_selected();
}

void ModListController::reset_color_for_selected() {
  mod_actions_->reset_color_for_selected();
}

void ModListController::save_order() {
  if (w_->current_instance_root_.empty())
    return;

  const auto toml_path = w_->current_instance_root_ / "instance.toml";
  // A repaired file may contain pins and legacy state we never loaded.
  if (toml_path == failed_order_load_)
    return;

  const auto update = [&](toml::table &tbl) {
    // Drop legacy keys only after their replacements have been saved.
    if (!legacy_order_pending_)
      tbl.erase("mod_order");
    if (ui_migration_complete_ && ui_state_dir_ == w_->mods_dir_path()) {
      for (const char *legacy : {"folded_separators", "folded_mods", "mod_parents"})
        tbl.erase(legacy);
    }
    tbl.erase("toolbar_shortcut_icons");

    // Pins reference executables by game-relative path (Issue #34).
    toml::array shortcuts;
    for (const auto &path : w_->toolbar_shortcut_paths_)
      shortcuts.push_back(path.toStdString());
    tbl.insert_or_assign("toolbar_shortcuts", std::move(shortcuts));
  };

  // Avoid rewriting on every model signal. For a real change, apply the
  // same edit to a fresh read so a profile switch cannot be overwritten
  // by a cached table. The writer invalidates even on a failed directory sync.
  if (auto tbl = engine::parse_instance_toml(toml_path)) {
    const auto original = engine::serialize_instance_toml(*tbl);
    update(*tbl);
    if (engine::serialize_instance_toml(*tbl) == original)
      return;
  }
  if (!engine::mutate_instance_toml(toml_path, update))
    engine::Logger::instance().error("Failed to save mod list settings to " +
                                     toml_path.string());
}

void ModListController::load_order() {
  restore_order(*w_->mod_model_, nullptr);
  sync_mod_ui_state();
  sync_separator_ids();
}

void ModListController::restore_order(ModList &model, const MetadataBatch *batch) {
  QScopedValueRollback<bool> loading(w_->loading_, true);
  saved_ui_state_.clear();
  legacy_order_pending_ = false;
  ui_state_dir_ = w_->mods_dir_path();
  ui_migration_complete_ = false;
  if (w_->current_instance_root_.empty())
    return;

  const auto toml_path = w_->current_instance_root_ / "instance.toml";
  auto tbl = engine::parse_instance_toml(toml_path);
  failed_order_load_.clear();
  if (!tbl) {
    std::error_code ec;
    if (std::filesystem::symlink_status(toml_path, ec).type() !=
        std::filesystem::file_type::not_found) {
      failed_order_load_ = toml_path;
      engine::Logger::instance().error(
          "Cannot read mod list settings. Repair and reload before saving: " +
          toml_path.string());
    }
    // Still restore priorities, folds and parent links from per-mod metadata.
    tbl.emplace();
  }

  std::vector<std::string> order;  // migrated from mod_order (for backward compat)
  std::vector<std::string> folded_names;
  std::vector<std::string> folded_mod_names;  // visual nesting (folded mods)
  std::vector<std::pair<std::string, std::string>> parent_links;  // "child" -> "parent"
  std::vector<std::string> toolbar_paths;
  std::vector<std::string> toolbar_icons;

  // Legacy mod_order: array of folder names (strings; tolerate numeric ids
  // from very old files).
  if (auto arr = (*tbl)["mod_order"].as_array()) {
    for (const auto &e : *arr) {
      if (auto s = e.value<std::string>()) {
        order.push_back(*s);
      } else if (auto i = e.value<int64_t>()) {
        order.push_back(std::to_string(*i));
      }
    }
  }
  if (auto arr = (*tbl)["folded_separators"].as_array()) {
    for (const auto &e : *arr) {
      if (auto s = e.value<std::string>())
        folded_names.push_back(*s);
    }
  }
  if (auto arr = (*tbl)["folded_mods"].as_array()) {
    for (const auto &e : *arr) {
      if (auto s = e.value<std::string>())
        folded_mod_names.push_back(*s);
    }
  }
  // Legacy mod_parents: array of "child=parent" strings.
  if (auto arr = (*tbl)["mod_parents"].as_array()) {
    for (const auto &e : *arr) {
      if (auto s = e.value<std::string>()) {
        auto eq = s->find('=');
        if (eq != std::string::npos && eq != 0 && eq != s->size() - 1)
          parent_links.emplace_back(s->substr(0, eq), s->substr(eq + 1));
      }
    }
  }
  if (auto arr = (*tbl)["toolbar_shortcuts"].as_array()) {
    for (const auto &e : *arr) {
      if (auto s = e.value<std::string>())
        toolbar_paths.push_back(*s);
    }
  }
  if (auto arr = (*tbl)["toolbar_shortcut_icons"].as_array()) {
    for (const auto &e : *arr) {
      if (auto s = e.value<std::string>())
        toolbar_icons.push_back(*s);
    }
  }


  auto mods = model.mods();
  if (mods.isEmpty()) {
    return;
  }

  // --- Per-mod UI state: manager sidecar primary, legacy instance.toml
  // fallback (one-release read-compat) ---
  //
  // folded + parent_id live in the manager sidecar
  // (in-folder meta.ini, [GameModManager] section, with legacy fallback).
  // Legacy instance.toml keys (folded_separators/folded_mods/mod_parents)
  // are only consulted when a sidecar lacks the new key, and are migrated
  // into the sidecar here (self-healing). save_order() strips the legacy
  // keys on the next write. Pseudo-rows (Overwrite/MERGED/game-native)
  // never persist fold/parent.
  auto mods_dir = w_->mods_dir_path();
  // id -> {folded, parent_id} effective values (sidecar wins, legacy fills
  // the gaps for one release).
  QHash<QString, std::pair<bool, QString>> ui_state;
  bool state_read_failed = false;
  for (auto &m : mods) {
    if (m.is_overwrite || m.is_merged || m.is_game_native)
      continue;
    SidecarUiState st;
    if (batch) {
      auto it = batch->states.constFind(m.id);
      if (it == batch->states.cend()) {
        state_read_failed = true;
        continue;
      }
      st = *it;
    } else {
      const auto files = engine::ManagerMetadata::resolve(
          mods_dir, w_->current_instance_root_, m.id.toStdString(),
          m.content_dir.toStdString());
      engine::ModMeta meta;
      if (!files.read(meta)) {
        state_read_failed = true;
        continue;
      }
      st = sidecar_ui_state(meta);
    }
    bool folded = false;
    QString parent;
    saved_ui_state_.insert(m.id, {st.folded, st.parent_id});
    if (st.has_folded) {
      folded = st.folded;
    } else {
      // Legacy fallback: folded_separators/folded_mods are name-keyed (same
      // matching as the old apply_fold).
      const auto &names = m.is_separator ? folded_names : folded_mod_names;
      for (const auto &fn : names) {
        if (m.name.toStdString() == fn) {
          folded = true;
          break;
        }
      }
    }
    if (st.has_parent) {
      parent = st.parent_id;
    } else {
      // Legacy fallback: mod_parents is id-keyed ("child=parent").
      for (const auto &[child, par] : parent_links) {
        if (child == m.id.toStdString()) {
          parent = QString::fromStdString(par);
          break;
        }
      }
    }
    ui_state.insert(m.id, {folded, parent});
  }

  // Apply fold state from the effective map (sidecar primary; legacy filled
  // the gaps above). The flag is reset first so a stale sidecar entry can't
  // resurrect a fold that was later unfolded.
  auto apply_fold = [&ui_state](ModEntry &m) {
    auto it  = ui_state.constFind(m.id);
    m.folded = (it != ui_state.constEnd()) ? it->first : false;
  };

  // Id-based nesting links from the effective parent map.
  QHash<QString, QString> parent_map;
  for (auto it = ui_state.constBegin(); it != ui_state.constEnd(); ++it) {
    if (!it->second.isEmpty())
      parent_map.insert(it.key(), it->second);
  }

  {
    // Migrate old folder lists through the same slot assignment. Keep the
    // original list until the replacement snapshot is safely on disk.
    if (!order.empty()) {
      legacy_order_pending_ = true;
      QHash<QString, int> rows;
      int rank = 0;
      for (int i = 0; i < mods.size(); ++i) {
        if (mods[i].is_overwrite || mods[i].is_merged) {
          if (model.is_conflict_order_reversed())
            ++rank;
          continue;
        }
        rows.insert(mods[i].id, i);
        mods[i].priority = -1;
        if (!is_phantom_row(mods[i]))
          model.mark_priority_dirty(mods[i].id);
      }
      for (const auto &folder : order) {
        auto it = rows.find(QString::fromStdString(folder));
        if (it != rows.end()) {
          mods[it.value()].priority = rank++;
          rows.erase(it);
        }
      }
    }

    // Reserve separator slots before assigning the native band. All rows
    // then compare by one key, even if stale user ranks overlap that band.
    QVector<ModEntry> sorted = mods;
    const bool reversed = model.is_conflict_order_reversed();
    int slot = 0;
    std::set<int> separators;
    for (const auto &m : sorted) {
      if (reversed && (m.is_overwrite || m.is_merged))
        ++slot;
      if (m.is_separator && m.priority >= 0)
        separators.insert(m.priority);
    }
    for (auto &m : sorted) {
      if (!m.is_game_native)
        continue;
      while (separators.count(slot))
        ++slot;
      m.priority = slot++;
    }
    auto key = [slot, reversed](const ModEntry &m) -> std::pair<int, int> {
      if (m.is_overwrite)
        return {reversed ? -2 : 4, 0};
      if (m.is_merged)
        return {reversed ? -1 : 3, 0};
      if (m.priority < 0)
        return {2, 0};
      if (m.is_game_native || (m.is_separator && m.priority < slot))
        return {0, m.priority};
      return {1, m.priority};
    };
    std::stable_sort(sorted.begin(), sorted.end(),
                     [&key](const ModEntry &a, const ModEntry &b) {
                       if (key(a) != key(b))
                         return key(a) < key(b);
                       return a.id.toStdString() < b.id.toStdString();
                     });
    bool needs_sort = legacy_order_pending_;
    for (int i = 0; i < mods.size(); ++i) {
      if (mods[i].id != sorted[i].id) {
        needs_sort = true;
        break;
      }
    }
    if (needs_sort) {
      for (auto &m : sorted)
        apply_fold(m);
      model.reset_with_order(sorted);
    } else {
      // Stale or missing ranks still need normalization on an ordered list.
      model.renumber_priorities();
      // Apply fold states directly to model
      for (int i = 0; i < model.mods().size(); ++i) {
        ModEntry copy = model.mods()[i];
        apply_fold(copy);
        model.set_folded(i, copy.folded);
      }
    }
  }

  // Reorder only managed slots. Pinned rows, native rows and separators
  // keep their placement, and absent profile entries keep their file slots.
  if (w_->active_profile_) {
    auto rows = model.mods();
    QHash<QString, ModEntry> managed;
    for (const auto &row : rows)
      if (!row.is_separator && !row.is_game_native && !row.is_overwrite && !row.is_merged)
        managed.insert(row.id, row);
    auto slot = rows.begin();
    for (const auto &pm : w_->active_profile_->mods()) {
      auto entry = managed.constFind(QString::fromStdString(pm.mod_id));
      if (entry == managed.constEnd())
        continue;
      while (slot != rows.end() && !managed.contains(slot->id))
        ++slot;
      if (slot == rows.end())
        break;
      *slot++ = entry.value();
    }
    if (slot != rows.end() && std::any_of(slot, rows.end(), [&](const ModEntry &row) {
          return managed.contains(row.id);
        })) {
      engine::Logger::instance().warn("Profile order incomplete after scan");
    } else {
      model.reset_with_order(rows);
    }
  }

  // Restore persisted visual-nesting parent links and re-validate them
  // (sanitize_parent_links clears dangling / kind-mismatched / cyclic links,
  // e.g. a child whose parent was deleted or renamed out of existence).
  model.restore_parent_links(parent_map);

  // Ensure apply_fold_state() reflects current flags
  model.apply_fold_state();

  // Restore toolbar shortcuts (Issue #34): pins are game-relative paths
  // referencing the executables list. Legacy pre-#34 files stored absolute
  // paths (and a parallel toolbar_shortcut_icons array) - migrate absolute
  // pins to game-relative refs when they resolve under the game dir, keep the
  // legacy icon as a fallback until materialize_toolbar_shortcuts folds it
  // into the referenced Executables::Entry.
  engine::Logger::instance().begin_group(engine::LogLevel::Debug,
                                         "Restored toolbar shortcuts");
  for (size_t i = 0; i < toolbar_paths.size(); ++i) {
    auto pin = QString::fromStdString(toolbar_paths[i]);
    if (!pin.isEmpty() && QFileInfo(pin).isAbsolute()) {
      const auto rel = to_game_relative_path(w_->current_game_dir_, pin);
      if (!rel.isEmpty() && !QFileInfo(rel).isAbsolute())
        pin = rel;
    }
    // "-" was the persisted empty-icon sentinel in legacy files (see the old
    // save_order); newer files have no icons array at all.
    auto icon = (i < toolbar_icons.size() && toolbar_icons[i] != "-")
                    ? QString::fromStdString(toolbar_icons[i])
                    : QString();
    w_->launch_->add_toolbar_shortcut_from_path(pin, icon);
  }
  engine::Logger::instance().end_group();

  // Commit one batch after validation, so a legacy dangling parent is
  // never written and a stale sidecar link is cleared on its own row.
  ui_migration_complete_ = !mods_dir.empty() && !state_read_failed;
}

void ModListController::sync_separator_ids() {
  if (w_->current_instance_root_.empty())
    return;
  auto mods_dir = w_->mods_dir_path();
  if (mods_dir.empty())
    return;

  const auto &mods = w_->mod_model_->mods();
  QString current_sep_id;
  for (int i = 0; i < mods.size(); ++i) {
    const auto &m = mods[i];
    if (m.is_separator) {
      current_sep_id = m.id;
      w_->mod_model_->set_separator_id(m.id, m.id);
    } else if (is_phantom_row(m)) {
      w_->mod_model_->set_separator_id(m.id, m.is_game_native ? current_sep_id : QString());
    } else {
      QString new_sid = current_sep_id.isEmpty() ? QString() : current_sep_id;
      if (m.separator_id != new_sid) {
        w_->mod_model_->set_separator_id(m.id, new_sid);
        // Persist to meta.ini
        if (is_phantom_row(m))
          continue;
        const auto files = engine::ManagerMetadata::resolve(
            mods_dir, w_->current_instance_root_, m.id.toStdString(),
            m.content_dir.toStdString());
        engine::ModMeta meta;
        if (!files.read(meta) || meta.sections().empty())
          continue;
        meta.set_separator_id(new_sid.toStdString());
        files.save(meta);
      }
    }
  }
}

void ModListController::sync_mod_ui_state() {
  if (w_->loading_)
    return;
  if (w_->current_instance_root_.empty())
    return;
  auto mods_dir = w_->mods_dir_path();
  if (mods_dir.empty())
    return;

  if (ui_state_dir_ != mods_dir) {
    saved_ui_state_.clear();
    ui_state_dir_ = mods_dir;
    ui_migration_complete_ = false;
  }
  // Diff in memory first. Read the latest metadata only for changed IDs,
  // preserving unrelated fields written since the initial scan.
  QHash<QString, std::pair<bool, QString>> snapshot;
  QStringList dirty;
  for (const auto &m : w_->mod_model_->mods()) {
    if (is_phantom_row(m))
      continue;
    const auto state = std::make_pair(m.folded, m.parent_id);
    snapshot.insert(m.id, state);
    const auto old = saved_ui_state_.constFind(m.id);
    if (old == saved_ui_state_.constEnd() || old.value() != state)
      dirty.append(m.id);
  }
  for (const auto &id : dirty) {
    const std::filesystem::path folder(id.toStdString());
    if (folder.empty() || folder.has_root_path() || folder.has_parent_path() ||
        folder == "." || folder == "..") {
      snapshot.remove(id);
      ui_migration_complete_ = false;
      engine::Logger::instance().warn("Skipping invalid mod folder ID for UI state");
      continue;
    }
    const auto [folded, parent] = snapshot.value(id);
    const int row = w_->mod_model_->row_of(id);
    if (row < 0) {
      snapshot.remove(id);
      ui_migration_complete_ = false;
      continue;
    }
    const auto files = engine::ManagerMetadata::resolve(
        mods_dir, w_->current_instance_root_, id.toStdString(),
        w_->mod_model_->mods()[row].content_dir.toStdString());
    engine::ModMeta meta;
    if (!files.read(meta)) {
      snapshot.remove(id);
      ui_migration_complete_ = false;
      continue;
    }
    const auto st = sidecar_ui_state(meta);
    if (st.folded == folded && st.parent_id == parent)
      continue;
    if (meta.sections().empty() && !w_->mod_model_->mods()[row].is_separator) {
      // Do not turn an incidental folder into a managed mod during migration.
      snapshot.remove(id);
      ui_migration_complete_ = false;
      continue;
    }
    meta.set_folded(folded);
    if (parent.isEmpty())
      meta.unset("GameModManager", "parent_id");
    else
      meta.set_parent_id(parent.toStdString());
    if (!files.save(meta)) {
      snapshot.remove(id);  // Retry on the next change, keep legacy data.
      ui_migration_complete_ = false;
      engine::Logger::instance().error("Failed to persist UI state sidecar for " +
                                       id.toStdString());
    }
  }
  saved_ui_state_.swap(snapshot);
}

void ModListController::group_mods_by_separator() {
  const auto &mods = w_->mod_model_->mods();
  if (mods.isEmpty())
    return;
  auto mods_dir = w_->mods_dir_path();
  if (mods_dir.empty())
    return;

  // Collect separators first (in their current order)
  QVector<ModEntry> separators;
  QVector<ModEntry> ungrouped;
  QMap<QString, QVector<ModEntry>> grouped;  // separator_id → mods

  ModEntry overwrite_entry;
  bool has_overwrite = false;

  for (const auto &m : mods) {
    if (m.is_separator) {
      separators.append(m);
    } else if (m.is_overwrite) {
      overwrite_entry = m;
      has_overwrite   = true;
    } else {
      const auto &sid = m.separator_id;
      if (!sid.isEmpty()) {
        grouped[sid].append(m);
      } else {
        ungrouped.append(m);
      }
    }
  }

  // Rebuild: separators with their grouped mods, then ungrouped, then Overwrite
  // at bottom
  QVector<ModEntry> reordered;

  for (const auto &sep : separators) {
    reordered.append(sep);
    auto it = grouped.find(sep.id);
    if (it != grouped.end()) {
      for (auto &m : it.value()) {
        m.separator_id = sep.id;
        reordered.append(m);
      }
      grouped.erase(it);
    }
  }

  // Any remaining grouped mods whose separator no longer exists → append
  // ungrouped
  for (auto it = grouped.begin(); it != grouped.end(); ++it) {
    for (auto &m : it.value()) {
      m.separator_id.clear();
      ungrouped.append(m);
    }
  }

  for (auto &m : ungrouped)
    reordered.append(m);

  // Overwrite always at bottom
  if (has_overwrite)
    reordered.append(overwrite_entry);

  w_->loading_ = true;
  w_->mod_model_->reset_with_order(reordered);
  w_->loading_ = false;

  engine::Logger::instance().debug("Grouped mods by separator (fallback order)");
}

void ModListController::apply_mod_filter() {
  if (!w_->mod_model_ || !w_->mod_view_)
    return;

  // Start from a clean fold state
  w_->mod_model_->apply_fold_state();

  const QString group = w_->filter_bar_->current_group();
  // Read once here, not per row: filter_text() is a widget query and this
  // runs on every keystroke.
  const QString raw_text = w_->filter_bar_->filter_text().trimmed();
  const auto &mods       = w_->mod_model_->mods();

  // Category filter: with any category checked, a mod matches when it carries
  // at least one checked category id (MO2 OR semantics). No checked categories
  // = no category filter.
  const QSet<int> checked_categories =
      w_->category_filter_panel_ ? w_->category_filter_panel_->checked_category_ids()
                                 : QSet<int>();
  const bool category_filter_active = !checked_categories.isEmpty();

  // Special filters (MO2's CategoryFactory::SpecialCategories rows) and the
  // AND/OR mode that joins them with the filters above. Read once here, not
  // per row: filter_mode() is a widget query and this runs on every keystroke.
  const QSet<CategoryFilterPanel::Special> checked_specials =
      w_->category_filter_panel_ ? w_->category_filter_panel_->checked_specials()
                                 : QSet<CategoryFilterPanel::Special>();
  const bool special_filter_active = !checked_specials.isEmpty();
  const engine::filter::Mode mode  = w_->category_filter_panel_
                                         ? w_->category_filter_panel_->filter_mode()
                                         : engine::filter::Mode::And;

  // Fold-hidden set (pure model computation): a folded separator band scope
  // or a folded mod subtree. Filtered-out rows inside a fold scope must stay
  // hidden and must never be re-shown by the ancestor propagation below.
  QVector<bool> fold_hidden(mods.size(), false);
  for (int row = 0; row < mods.size(); ++row)
    // A plugin's tree folds for itself: GMM's bands are not its groups.
    fold_hidden[row] = (!w_->sort_proxy_ ||
                        w_->sort_proxy_->sourceModel() == w_->mod_model_) &&
                       w_->mod_model_->is_row_fold_hidden(row);

  // First pass: compute visibility for each mod row
  QVector<bool> visible(mods.size(), false);
  // The pure filter verdict, captured before the fold override below folds
  // it away: the bulk Enable/Disable All (ModActions::toggle_all_mods) must
  // reach mods inside folded separators, so it reads this instead of the
  // view's isRowHidden, which conflates the filter with folding (MO2
  // setAllMatchingModsEnabled walks the model, modlistviewactions.cpp:214).
  QVector<bool> filter_visible(mods.size(), false);
  for (int row = 0; row < mods.size(); ++row) {
    const auto &m = mods[row];

    // Separators: determined in second pass
    if (m.is_separator)
      continue;

    // Settings > Mod List > "Display foreign mods (DLC, Creation Club)": the
    // game-native rows a scan synthesizes for content the game manages itself
    // (declared vanilla plugins, stray plugin files in the game's Data dir,
    // registered unmanaged mod folders). With the setting off they leave the
    // list, exactly like a filtered-out row - and since separators only show
    // when a child shows, a band left with nothing in it goes too. This is a
    // display setting, not a filter, so it gates the row on its own and never
    // takes part in the AND/OR combination.
    const bool foreign_match =
        Settings::instance().display_foreign() || !m.is_game_native;

    // Text filter: MO2 keyword grammar (space = AND, ";" / "|" / "OR" = OR,
    // "*" / "?" wildcards). Empty/malformed query matches everything.
    // raw_text is trimmed once at the top of apply_mod_filter; the helper
    // does its own lowercasing.
    const bool text_match = mod_list_text_matches(raw_text, m.name, m.id);

    // Group filter
    bool group_match = true;
    if (group == "Enabled")
      group_match = m.enabled;
    else if (group == "Disabled")
      group_match = !m.enabled;
    else if (group == "Conflicts")
      group_match = (m.conflict_wins > 0 || m.conflict_losses > 0);
    else if (group == "FOMOD")
      group_match = m.is_fomod;
    else if (group == "Separators")
      group_match = false;  // regular mods hidden when viewing separators only

    // Category filter (OR semantics): the mod matches when any of its
    // category ids is checked.
    bool category_match = true;
    if (category_filter_active) {
      category_match = false;
      for (int cid : m.category_ids) {
        if (checked_categories.contains(cid)) {
          category_match = true;
          break;
        }
      }
    }

    // Special filters (OR semantics within the group, like the category
    // rows): the mod matches when it satisfies any ticked special filter.
    bool special_match = true;
    if (special_filter_active) {
      special_match = false;
      for (auto special : checked_specials) {
        if ((special == CategoryFilterPanel::Special::Active && m.enabled) ||
            (special == CategoryFilterPanel::Special::Conflict &&
             (m.conflict_wins > 0 || m.conflict_losses > 0)) ||
            (special == CategoryFilterPanel::Special::HiddenFiles &&
             m.has_hidden_files)) {
          special_match = true;
          break;
        }
      }
    }

    // AND/OR join. An untouched criterion stays out of it, so an empty
    // filter box and an "All" group never read as filters that matched
    // nothing.
    const engine::filter::Criterion criteria[] = {
        {!raw_text.isEmpty(), text_match},
        {group != "All", group_match},
        {category_filter_active, category_match},
        {special_filter_active, special_match},
    };
    visible[row] =
        foreign_match && engine::filter::matches(mode, criteria, std::size(criteria));
    filter_visible[row] = visible[row];

    // If an active fold scope (folded separator band or folded mod subtree)
    // hides w_ row, hide it too - fold overrides search.
    if (visible[row] && group == "All" && fold_hidden[row]) {
      visible[row] = false;
    }
  }

  // Second pass: separators are shown only if at least one child mod is visible
  for (int row = 0; row < mods.size(); ++row) {
    if (!mods[row].is_separator)
      continue;

    if (group == "Separators") {
      visible[row] = true;
    } else if (raw_text.isEmpty() && !category_filter_active &&
               !special_filter_active &&
               (group == "All" || group == "Enabled" || group == "Disabled" ||
                group == "Conflicts")) {
      visible[row] = true;
    } else {
      // Scan children for any visible mod
      visible[row] = false;
      for (int j = row + 1; j < mods.size() && !mods[j].is_separator; ++j) {
        if (visible[j]) {
          visible[row] = true;
          break;
        }
      }
    }

    // A separator inside a folded scope (a folded parent's band or a
    // folded mod subtree) must STAY hidden: apply_fold_state() hid it and
    // the force-show branches above would otherwise re-show it (the bug
    // was nested separators staying visible under a folded parent).
    // Mirrors the fold-overrides-search rule applied to mod rows (which
    // only overrides when group == "All").
    if (visible[row] && group == "All" && fold_hidden[row]) {
      visible[row] = false;
    }
  }

  // Nesting: a filtered-out ancestor (mod parent or separator) stays visible
  // while any of its subtree members matches, so the tree never breaks
  // mid-level under a filter. Fold-hidden rows are never re-shown (the fold
  // override above already hid their visible members, so they can't re-show
  // via a descendant either - the check keeps it airtight).
  if (w_->mod_model_->nesting_enabled()) {
    bool changed = true;
    while (changed) {
      changed = false;
      for (int row = 0; row < mods.size(); ++row) {
        if (visible[row] || fold_hidden[row])
          continue;
        if (w_->mod_model_->has_visible_descendant(row, visible)) {
          visible[row] = true;
          changed      = true;
        }
      }
    }
  }

  // Publish the verdicts for the bulk toggle (see filter_visible above).
  w_->mod_model_->set_filter_visible(filter_visible);

  // Publish final visibility to the sort proxy (presentation-only). Gate the
  // invalidate on an actual change so mid-drag churn does not re-sort.
  const bool vis_changed = (w_->mod_model_->view_visible() != visible);
  w_->mod_model_->set_view_visible(visible);
  if (vis_changed && w_->sort_proxy_)
    w_->sort_proxy_->invalidate();
}

// ---------------------------------------------------------------------------
// mod_list_text_matches: MO2 keyword grammar for the mod-list text filter.
// MO2 reference: references/modorganizer/src/modlistsortproxy.cpp:458-512
// (filterMatchesMod). Grammar:
//   - space separates AND terms (all must match)
//   - ";" or "|" or "OR" separates OR segments (any segment may match)
//   - "*" / "?" wildcards (full-string glob, case-insensitive) when present
//   - plain terms use case-insensitive substring (contains) match
//   - empty / operator-only query matches everything (no-op)
// Matching is against name OR id per term (MO2 checks name first then others).
// ---------------------------------------------------------------------------
namespace {
  // Case-insensitive glob match of `pattern` against `text`. Supports '*' (zero
  // or more) and '?' (exactly one). No escape handling (matches MO2 GlobPattern
  // which has no escape).
  bool wildcard_match(const QString &pattern, const QString &text) {
    // Iterative dynamic-ish two-pointer glob.
    const int plen = pattern.size();
    const int tlen = text.size();
    int pi = 0, ti = 0;
    int star_pi = -1, star_ti = -1;
    while (ti < tlen) {
      const QChar pc = (pi < plen) ? pattern[pi].toLower() : QChar();
      const QChar tc = text[ti].toLower();
      if (pi < plen && (pc == tc || pc == QChar('?'))) {
        ++pi;
        ++ti;
      } else if (pi < plen && pc == QChar('*')) {
        star_pi = pi;
        star_ti = ti;
        ++pi;
      } else if (star_pi != -1) {
        pi = star_pi + 1;
        ++star_ti;
        ti = star_ti;
      } else {
        return false;
      }
    }
    while (pi < plen && pattern[pi] == QChar('*'))
      ++pi;
    return pi == plen;
  }

  bool term_matches(const QString &term, const QString &name, const QString &id) {
    const QString t = term.trimmed();
    if (t.isEmpty())
      return true;  // empty term never narrows
    const bool has_wild = t.contains(QChar('*')) || t.contains(QChar('?'));
    if (has_wild) {
      return wildcard_match(t, name) || wildcard_match(t, id);
    }
    const QString tl = t.toLower();
    return name.toLower().contains(tl) || id.toLower().contains(tl);
  }
}  // namespace

bool mod_list_text_matches(const QString &query, const QString &name,
                           const QString &id) {
  const QString q = query.trimmed();
  if (q.isEmpty())
    return true;  // empty query = no filter

  // Malformed: unbalanced double quotes -> no-op (match all).
  if (q.count(QChar('"')) % 2 != 0)
    return true;

  // MO2: replace "||" -> ";" then "OR" -> ";" then "|" -> ";".
  QString copy = q;
  copy.replace(QStringLiteral("||"), QStringLiteral(";"));
  copy.replace(QStringLiteral("OR"), QStringLiteral(";"));
  copy.replace(QStringLiteral("|"), QStringLiteral(";"));
  const QStringList or_segments = copy.split(QChar(';'), Qt::SkipEmptyParts);

  // Malformed: no segments with content -> no-op (match all).
  if (or_segments.isEmpty())
    return true;

  bool any_segment_good = false;
  for (const QString &seg : or_segments) {
    const QStringList and_terms = seg.split(QChar(' '), Qt::SkipEmptyParts);
    // An OR segment with no terms is skipped (not a failure).
    if (and_terms.isEmpty())
      continue;
    bool segment_good = true;
    for (const QString &kw : and_terms) {
      if (!term_matches(kw, name, id)) {
        segment_good = false;
        break;
      }
    }
    if (segment_good) {
      any_segment_good = true;
      break;
    }
  }

  // If no segment had any terms at all, treat as no-op.
  // (Already handled by or_segments empty above; but guard anyway.)
  return any_segment_good;
}

void ModListController::match_tree_to_folds() {
  if (!w_->sort_proxy_ || w_->sort_proxy_->sourceModel() == w_->mod_model_)
    return;
  // Copied first: the view reports each change back into the model.
  QList<QPair<QModelIndex, bool>> wanted;
  const auto &mods = w_->mod_model_->mods();
  for (int row = 0; row < mods.size(); ++row) {
    if (!mods[row].is_separator)
      continue;
    const QModelIndex node = w_->sort_proxy_->mapFromMods(
        w_->mod_model_->index(row, ModList::Priority)).siblingAtColumn(0);
    if (node.isValid())
      wanted.append({node, !mods[row].folded});
  }
  for (const auto &[node, open] : wanted)
    w_->mod_view_->setExpanded(node, open);
}

void ModListController::toggle_separator(const QModelIndex &idx, int row) {
  if (w_->sort_proxy_ && w_->sort_proxy_->sourceModel() != w_->mod_model_) {
    const QModelIndex node = idx.siblingAtColumn(0);
    w_->mod_view_->setExpanded(node, !w_->mod_view_->isExpanded(node));
    return;
  }
  const bool folded = w_->mod_model_->mods()[row].folded;
  w_->mod_model_->set_folded(row, !folded);
}

}  // namespace ui

#include "moc_mod_list_controller.cpp"
