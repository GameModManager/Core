#include "ui/controllers/mod_context_menu.h"
#include "engine/backup/backup_service.h"
#include "engine/instance/instance_utils.h"
#include "engine/mod/meta/categories.h"
#include "engine/mod/meta/mod_meta.h"
#include "engine/mod/overwrite/overwrite_utils.h"
#include "engine/plugin_host/category_factory.h"
#include "engine/source/nexus/update_check.h"
#include "ui/controllers/mod_actions.h"
#include "ui/controllers/mod_list_controller.h"
#include "ui/controllers/overwrite_controller.h"
#include "ui/main_window/main_window.h"
#include "ui/settings/settings.h"
#include "ui/widgets/mod_list_model.h"
#include "ui/widgets/mod_list_sort_proxy.h"
#include "ui/widgets/mod_table_view.h"
#include "ui/widgets/web_link.h"

#include <QActionGroup>
#include <QDesktopServices>
#include <QMenu>
#include <QMessageBox>
#include <QStyle>
#include <filesystem>
#include <system_error>

#include "engine/game/detect/mod_scanner.h"
#include "ui/theme/icon_manager.h"
#include "ui/widgets/category_filter_panel.h"
#include "ui/widgets/mod_filter_bar.h"

namespace ui {

// Whether a mod row has a live external source folder to mirror from:
// content_dir while it is still a directory, else the game's external mods
// dir (Workspace-0pi5 menu gating).
bool ModContextMenu::has_live_external_source(MainWindow *w, const ModEntry &m) {
  std::error_code ec;
  if (!m.content_dir.isEmpty() &&
      std::filesystem::is_directory(std::filesystem::path(m.content_dir.toStdString()),
                                    ec))
    return true;
  const auto game_mods = w->current_game_mods_dir();
  if (!game_mods.empty() &&
      std::filesystem::is_directory(game_mods / m.id.toStdString(), ec))
    return true;
  return false;
}

ModContextMenu::ModContextMenu(MainWindow *w, ModActions *actions)
    : w_(w), actions_(actions) {}

void ModContextMenu::add_global_actions(QMenu &menu) {
  // Create empty mod / Create separator (MO2 modlistcontextmenu.cpp:49-64).
  menu.addAction(engine::IconManager::instance().resolve_icon("folder-new"),
                 QObject::tr("Create Empty Mod"), w_, [this]() {
                   actions_->create_empty_mod();
                 });
  menu.addAction(engine::IconManager::instance().resolve_icon("view-sort"),
                 QObject::tr("Create Separator"), w_, [this]() {
                   actions_->create_separator();
                 });

  // Collapse/Expand all (modlistcontextmenu.cpp:67-70), offered only when
  // the list actually has separators - MO2 gates on hasCollapsibleSeparators().
  bool any_folded   = false;
  bool any_unfolded = false;
  for (const auto &mod : w_->mod_model_->mods()) {
    if (!mod.is_separator)
      continue;
    if (mod.folded)
      any_folded = true;
    else
      any_unfolded = true;
  }
  menu.addSeparator();
  auto *collapse_all = menu.addAction(QObject::tr("Collapse All Separators"), [this]() {
    w_->mod_model_->set_all_separators_folded(true);
    w_->mod_list_->match_tree_to_folds();
  });
  collapse_all->setEnabled(any_unfolded);
  auto *expand_all = menu.addAction(QObject::tr("Expand All Separators"), [this]() {
    w_->mod_model_->set_all_separators_folded(false);
    w_->mod_list_->match_tree_to_folds();
  });
  expand_all->setEnabled(any_folded);

  // Enable/Disable all (modlistcontextmenu.cpp:73-87). MO2 swaps in the
  // "... matching mods" wording when a filter is active and acts on the
  // filtered set. Reads the same four inputs
  // ModListController::apply_mod_filter turns into per-row visibility; the
  // row set itself is never taken from here, ModActions reads it back off
  // the view, so only the wording depends on this predicate.
  auto *panel    = w_->category_filter_panel_;
  bool filtering = panel && (panel->has_active_filter() || panel->has_active_special());
  auto *bar      = w_->filter_bar_;
  if (bar && (!bar->filter_text().trimmed().isEmpty() ||
              bar->current_group() != QLatin1String("All"))) {
    filtering = true;
  }
  menu.addSeparator();
  menu.addAction(engine::IconManager::instance().resolve_icon("dialog-ok"),
                 filtering ? QObject::tr("Enable All Matching Mods")
                           : QObject::tr("Enable All"),
                 w_, [this]() {
                   actions_->toggle_all_mods(true);
                 });
  menu.addAction(engine::IconManager::instance().resolve_icon("dialog-cancel"),
                 filtering ? QObject::tr("Disable All Matching Mods")
                           : QObject::tr("Disable All"),
                 w_, [this]() {
                   actions_->toggle_all_mods(false);
                 });

  // Refresh (modlistcontextmenu.cpp:96) - MO2's OrganizerCore::refresh.
  menu.addSeparator();
  auto reload = engine::IconManager::instance().resolve_icon("view-refresh",
                                                             QStyle::SP_BrowserReload);
  menu.addAction(reload, QObject::tr("Refresh"), w_, [this]() {
    actions_->reload_mod_list();
  });

  // Check for Nexus mod updates (MO2 ModListViewActions::checkModsForUpdates,
  // modlistviewactions.cpp:223-228, reached from the same global menu). This
  // is the ONLY caller of the sweep and the only thing that spends a request:
  // deliberately an action, not a timer. The sources meter their requests hard
  // (a client that keeps exceeding their limits is banned), a settled library
  // already costs one request a check, and the verdict persists in each mod's
  // meta.ini - so the badge the user needs is on screen without ever polling
  // for it. Clicking this always reports something: a reason it did not run, a
  // count, or a warning.
  menu.addAction(engine::IconManager::instance().resolve_icon("update-available"),
                 QObject::tr("Check for Mod Updates"), w_, [this]() {
                   w_->mod_list_->check_mod_updates();
                 });
}

void ModContextMenu::add_all_mods_menu(QMenu &parent) {
  auto add       = engine::IconManager::instance().resolve_icon("list-add");
  auto *all_mods = parent.addMenu(add, QObject::tr("All Mods"));
  add_global_actions(*all_mods);
}

void ModContextMenu::set_on_data_mod_info(
    std::function<void(const QString &, int)> cb) {
  on_data_mod_info_cb_ = std::move(cb);
}

void ModContextMenu::set_source_visit_info(
    std::function<SourceVisitInfo(const QString &, const QString &, const QString &)>
        cb) {
  source_visit_info_cb_ = std::move(cb);
}

void ModContextMenu::setup_mod_list_context_menu() {
  w_->mod_view_->setContextMenuPolicy(Qt::CustomContextMenu);

  QObject::connect(
      w_->mod_view_, &QWidget::customContextMenuRequested, w_,
      [this](const QPoint &pos) {
        const auto global_pos = w_->mod_view_->viewport()->mapToGlobal(pos);
        auto idx              = w_->mod_view_->indexAt(pos);

        QMenu menu;

        if (!idx.isValid()) {
          // A click that misses every row lands on the whole-list menu, the
          // same menu MO2 installs on the view (modlistcontextmenu.cpp:24-29)
          // and shows for a context-menu request with no model index.
          add_global_actions(menu);
          menu.exec(global_pos);
          return;
        }

        int row = idx.row();
        if (w_->sort_proxy_)
          row = w_->sort_proxy_->mapToMods(idx).row();
        if (row < 0 || row >= w_->mod_model_->mods().size()) {
          add_global_actions(menu);
          menu.exec(global_pos);
          return;
        }
        const auto &entry = w_->mod_model_->mods()[row];

        // MO2 ModListContextMenu ctor (modlistcontextmenu.cpp:230-234): the
        // whole-list menu is the first entry of EVERY row menu, whichever
        // type the row is - it is added before the type dispatch.
        add_all_mods_menu(menu);
        menu.addSeparator();

        if (entry.is_overwrite) {
          // MO2 ModListContextMenu::addOverwriteActions. The move/sync/clear
          // actions only make sense when Overwrite has content; Open in
          // Explorer and Information always apply. Gating mirrors MO2's
          // `QDir(...).count() > 2` via overwrite_is_empty().
          auto ow_subpath = w_->knowledge_ ? w_->knowledge_->get(w_->current_game_id_,
                                                                 "mods_subpath", "")
                                           : std::string();
          const bool has_content =
              !engine::overwrite_is_empty(w_->overwrite_dir_path(), ow_subpath);

          auto *sync_act =
              menu.addAction(engine::IconManager::instance().resolve_icon("merge"),
                             QObject::tr("Sync to Mods..."), w_, [this]() {
                               w_->overwrite_->sync_overwrite_to_mods();
                             });
          auto *create_act = menu.addAction(
              engine::IconManager::instance().resolve_icon("document-new"),
              QObject::tr("Create Mod..."), w_, [this]() {
                w_->overwrite_->create_mod_from_overwrite();
              });
          auto *move_act =
              menu.addAction(engine::IconManager::instance().resolve_icon("go-down"),
                             QObject::tr("Move content to Mod..."), w_, [this]() {
                               w_->overwrite_->move_overwrite_content_to_mod();
                             });
          auto *clear_act =
              menu.addAction(engine::IconManager::instance().resolve_icon("edit-clear"),
                             QObject::tr("Clear Overwrite..."), w_, [this]() {
                               w_->overwrite_->clear_overwrite();
                             });
          for (auto *act : {sync_act, create_act, move_act, clear_act})
            act->setEnabled(has_content);

          menu.addAction(engine::IconManager::instance().resolve_icon("folder"),
                         QObject::tr("Open in File Manager"), w_, [this]() {
                           w_->overwrite_->open_overwrite_in_file_manager();
                         });

          menu.addSeparator();
          menu.addAction(
              engine::IconManager::instance().resolve_icon("dialog-information"),
              QObject::tr("Information..."), w_, [this]() {
                w_->overwrite_->show_overwrite_info_dialog();
              });

          menu.exec(w_->mod_view_->viewport()->mapToGlobal(pos));
          return;
        }

        if (entry.is_separator) {
          // MO2's separator context menu (modlistcontextmenu.cpp:381-409):
          // Rename (inline edit) / Remove / Select Color / Reset Color.
          menu.addAction(engine::IconManager::instance().resolve_icon("document-edit"),
                         QObject::tr("Rename Separator..."), w_, [this, row]() {
                           actions_->rename_mod_inline(row);
                         });
          menu.addAction(engine::IconManager::instance().resolve_icon("edit-delete"),
                         QObject::tr("Remove Separator..."), w_, [this, row]() {
                           actions_->delete_separator(row);
                         });
          menu.addSeparator();
          menu.addAction(engine::IconManager::instance().resolve_icon("color-picker"),
                         QObject::tr("Select Color..."), w_, [this]() {
                           actions_->select_color_for_selected();
                         });
          if (!entry.separator_color.isEmpty()) {
            menu.addAction(engine::IconManager::instance().resolve_icon("edit-clear"),
                           QObject::tr("Reset Color"), w_, [this]() {
                             actions_->reset_color_for_selected();
                           });
          }
          menu.addSeparator();
          bool any_folded   = false;
          bool any_unfolded = false;
          for (const auto &mod : w_->mod_model_->mods()) {
            if (!mod.is_separator)
              continue;
            if (mod.folded)
              any_folded = true;
            else
              any_unfolded = true;
          }
          auto *expand_action =
              menu.addAction(QObject::tr("Expand All Separators"), [this]() {
                w_->mod_model_->set_all_separators_folded(false);
                w_->mod_list_->match_tree_to_folds();
              });
          expand_action->setEnabled(any_folded);
          auto *collapse_action =
              menu.addAction(QObject::tr("Collapse All Separators"), [this]() {
                w_->mod_model_->set_all_separators_folded(true);
                w_->mod_list_->match_tree_to_folds();
              });
          collapse_action->setEnabled(any_unfolded);
          // MO2's per-row "Collapse others"
          // (modlistcontextmenu.cpp:240-243): fold every separator but the one
          // that was right-clicked, which stays open as the viewer's anchor.
          auto *collapse_others_action =
              menu.addAction(QObject::tr("Collapse Other Separators"), [this, row]() {
                w_->mod_model_->set_all_separators_folded_except(true, row);
                w_->mod_list_->match_tree_to_folds();
              });
          collapse_others_action->setEnabled(any_unfolded && !entry.folded);
          menu.exec(w_->mod_view_->viewport()->mapToGlobal(pos));
          return;
        }

        // --- Mod rows below ---
        const QStringList sel_ids = actions_->selected_mod_ids();
        const bool multi          = sel_ids.size() > 1;

        if (multi) {
          menu.addAction(engine::IconManager::instance().resolve_icon("dialog-ok"),
                         QObject::tr("Enable Selected"), w_, [this]() {
                           actions_->toggle_selected_mods(true);
                         });
          menu.addAction(engine::IconManager::instance().resolve_icon("dialog-cancel"),
                         QObject::tr("Disable Selected"), w_, [this]() {
                           actions_->toggle_selected_mods(false);
                         });
          // Tweaks submenu: applies to every selected mod. Checked only when
          // ALL of them share the state; clicking applies the inverse.
          // Mirror/backup (Workspace-0pi5): external mods mirror into
          // instance/mods/, mirrored ones drop the backup. A mixed
          // mirrored/unmirrored selection offers both actions (regular
          // actions, not checkable).
          {
            QStringList root_ids;
            bool any_on         = false;
            bool any_off        = false;
            bool any_mirrorable = false;
            bool any_mirrored   = false;
            bool any_refreshable = false;
            for (const QString &sid : sel_ids) {
              const auto *mp = w_->mod_model_->find_mod(sid);
              if (!mp)
                continue;
              const auto &m = *mp;
              if (m.is_separator || m.is_overwrite || m.is_merged || m.is_game_native)
                continue;
              root_ids << sid;
              if (m.root_override)
                any_on = true;
              else
                any_off = true;
              if (m.is_mirrored) {
                any_mirrored = true;
                if (has_live_external_source(w_, m))
                  any_refreshable = true;
              } else if (has_live_external_source(w_, m))
                any_mirrorable = true;
            }
            auto *tweaks = menu.addMenu(
                engine::IconManager::instance().resolve_icon("preferences-other"),
                QObject::tr("Tweaks"));
            auto *root_act = tweaks->addAction(QObject::tr("Treat mod as root dir"));
            root_act->setCheckable(true);
            const bool all_on = any_on && !any_off;
            root_act->setChecked(all_on);
            root_act->setEnabled(!root_ids.isEmpty());
            QObject::connect(root_act, &QAction::triggered, w_, [this, root_ids, all_on]() {
              actions_->toggle_root_override(root_ids, !all_on);
            });
            if (any_mirrorable)
              tweaks->addAction(QObject::tr("Mirror selected mods to instance"), w_,
                                [this]() {
                                  actions_->mirror_selected_mods();
                                });
            if (any_refreshable)
              tweaks->addAction(QObject::tr("Refresh selected mirror backups"), w_,
                                [this]() { actions_->refresh_selected_mirrors(); });
            if (any_mirrored)
              tweaks->addAction(QObject::tr("Un-mirror selected mods from instance"),
                                w_, [this]() {
                                  actions_->unmirror_selected_mods();
                                });
          }
          // Send to Separator: only available when the selection contains
          // purely mods (no separators, overwrites, merged, or native).
          {
            bool has_separator = false;
            QStringList mod_ids;
            for (const QString &sid : sel_ids) {
              const auto *mp = w_->mod_model_->find_mod(sid);
              if (!mp)
                continue;
              const auto &m = *mp;
              if (m.is_separator || m.is_overwrite || m.is_merged || m.is_game_native) {
                has_separator = true;
                break;
              }
              mod_ids << m.id;
            }
            // Check if any separators exist at all in the list.
            bool any_seps = false;
            for (const auto &m : w_->mod_model_->mods()) {
              if (m.is_separator) {
                any_seps = true;
                break;
              }
            }
            menu.addSeparator();
            auto *sep_act = menu.addAction(
                engine::IconManager::instance().resolve_icon("view-sort"),
                QObject::tr("Send to Separator..."), w_, [this, mod_ids]() {
                  actions_->send_selected_to_separator(mod_ids);
                });
            sep_act->setEnabled(any_seps && !has_separator && mod_ids.size() > 1);
          }
          menu.addSeparator();
          menu.addAction(engine::IconManager::instance().resolve_icon("edit-delete"),
                         QObject::tr("Remove"), w_, [this]() {
                           actions_->remove_selected_mods();
                         });
          menu.exec(w_->mod_view_->viewport()->mapToGlobal(pos));
          return;
        }

        // Single mod - full menu
        auto mod_id = entry.id;

        // Send to... submenu (MO2 modlistcontextmenu.cpp:285-338): priority
        // moves + the separator picker. The separator picker opens the shared
        // ListDialog (MO2 sendModsToSeparator, listdialog.ui) instead of an
        // inline submenu entry per separator - a submenu with many separators
        // (or long names) grew to cover the whole screen.
        auto *send_to =
            menu.addMenu(engine::IconManager::instance().resolve_icon("view-sort"),
                         QObject::tr("Send to..."));
        send_to->addAction(engine::IconManager::instance().resolve_icon("go-top"),
                           QObject::tr("Send to Highest Priority"), w_,
                           [this, mod_id]() {
                             actions_->send_to_highest_priority(mod_id);
                           });
        send_to->addAction(engine::IconManager::instance().resolve_icon("go-bottom"),
                           QObject::tr("Send to Lowest Priority"), w_,
                           [this, mod_id]() {
                             actions_->send_to_lowest_priority(mod_id);
                           });
        bool any_seps = false;
        for (const auto &m : w_->mod_model_->mods())
          if (m.is_separator) {
            any_seps = true;
            break;
          }
        auto *sep_act = send_to->addAction(
            engine::IconManager::instance().resolve_icon("view-sort"),
            QObject::tr("Separator..."), w_, [this, mod_id]() {
              actions_->send_to_separator(mod_id);
            });
        sep_act->setEnabled(any_seps);
        if (!entry.separator_id.isEmpty() &&
            w_->mod_model_->has_conflicts_within_separator(mod_id)) {
          send_to->addAction(engine::IconManager::instance().resolve_icon("go-up"),
                             QObject::tr("Send to Highest in Separator"), w_,
                             [this, mod_id]() {
                               actions_->send_to_highest_in_separator(mod_id);
                             });
          send_to->addAction(engine::IconManager::instance().resolve_icon("go-down"),
                             QObject::tr("Send to Lowest in Separator"), w_,
                             [this, mod_id]() {
                               actions_->send_to_lowest_in_separator(mod_id);
                             });
        }
        // First/Last Conflict (MO2 modlistcontextmenu.cpp:326-334) are offered
        // only when the mod actually has partners in that direction - MO2
        // gates on its overwrite/overwritten sets being non-empty, and an
        // action that could not move the row would be a dead control. The
        // gate asks the same mapper the action uses, so a partner the model
        // does not list cannot produce a visible-but-inert entry.
        auto conflict_target = [&](bool first) {
          const auto &pairs = w_->mod_model_->conflict_pairs();
          auto it           = pairs.constFind(mod_id);
          if (it == pairs.constEnd())
            return -1;
          auto *model = w_->mod_model_;
          return conflict_send_target(
              *it,
              [model](const QString &other) {
                return model->priority_of(other);
              },
              first);
        };
        if (conflict_target(true) >= 0)
          send_to->addAction(engine::IconManager::instance().resolve_icon("go-up"),
                             QObject::tr("Send to First Conflict"), w_,
                             [this, mod_id]() {
                               actions_->send_to_first_conflict(mod_id);
                             });
        if (conflict_target(false) >= 0)
          send_to->addAction(engine::IconManager::instance().resolve_icon("go-down"),
                             QObject::tr("Send to Last Conflict"), w_,
                             [this, mod_id]() {
                               actions_->send_to_last_conflict(mod_id);
                             });

        menu.addAction(engine::IconManager::instance().resolve_icon("list-add"),
                       QObject::tr("Create Separator"), w_, [this, row]() {
                         actions_->create_separator_at_row(row);
                       });

        // MO2's "Change Categories" (checkboxes) + "Primary Category" (radio
        // buttons) submenus (modlistcontextmenu.cpp:341-379). Both edit the
        // mod's [General] "category" CSV (primary first) in the manager
        // sidecar meta and refresh the mod list filter on change.
        add_category_menus(menu, mod_id);

        // MO2's "Ignore missing data" (modlistcontextmenu + modlistviewactions
        // ignoreMissingData): offered only on flagged rows (no valid game data
        // and/or no manager metadata). Persists [General] validated=true in the
        // mod's own meta.ini so the flags stay cleared on rescan.
        if (entry.invalid_data || entry.no_metadata) {
          menu.addSeparator();
          menu.addAction(
              engine::IconManager::instance().resolve_icon("dialog-ok"),
              QObject::tr("Ignore missing data"), w_,
              [this, mod_id, content = entry.content_dir]() {
                const auto files = engine::ManagerMetadata::resolve(
                    w_->mods_dir_path(), w_->current_instance_root_,
                    mod_id.toStdString(), content.toStdString());
                engine::ModMeta meta;
                const bool readable = files.read(meta);
                meta.set("General", "validated", "true");
                if (readable && files.save(meta)) {
                  w_->mod_model_->set_invalid_data(mod_id, false);
                  w_->mod_model_->set_no_metadata(mod_id, false);
                } else {
                  QMessageBox::warning(
                      w_, QObject::tr("Ignore missing data"),
                      QObject::tr("Could not mark %1 as validated. Check that "
                                  "its meta.ini is valid and writable.")
                          .arg(mod_id));
                }
              });
        }

        // MO2 ModInfoRegular::ignoreUpdate (modinforegular.cpp:330-338) and its
        // "Stop ignoring this version" counterpart, reached from the row menu
        // exactly as MO2 reaches them. Gated on the same predicate the badge
        // uses, so the entry appears in precisely the two states it can act on
        // and is never a visible-but-inert control.
        {
          const bool shows_update = engine::Source::Nexus::UpdateCheck::update_visible(
              entry.update_available, entry.newest_version.toStdString(),
              entry.ignored_version.toStdString());
          if (shows_update || !entry.ignored_version.isEmpty()) {
            const bool ignoring = shows_update;
            menu.addAction(engine::IconManager::instance().resolve_icon(
                               ignoring ? "dialog-information" : "edit-clear"),
                           ignoring ? QObject::tr("Ignore This Update")
                                    : QObject::tr("Stop Ignoring This Version"),
                           w_, [this, mod_id, ignoring]() {
                             w_->mod_list_->set_mod_update_ignored(mod_id, ignoring);
                           });
          }
        }

        // MO2 addBackupActions "Restore Backup" (modlistcontextmenu.cpp:413-415) and
        // "Restore hidden files" (:520-526). The backup action is offered only
        // on a mod whose name is a backup of another one, which is exactly how
        // MO2 decides (its regex over the mod name,
        // modlistviewactions.cpp:1315). Both sit in MO2's backup-row menu, and
        // GMM has no backup row type, so they sit with the other "this mod's
        // files need attention" actions.
        const std::string backup_of =
            engine::backup::restored_mod_name(mod_id.toStdString());
        if (!backup_of.empty()) {
          auto *restore_backup =
              menu.addAction(engine::IconManager::instance().resolve_icon("edit-undo"),
                             QObject::tr("Restore Backup"), w_, [this, mod_id]() {
                               actions_->restore_mod_backup(mod_id);
                             });
          restore_backup->setStatusTip(
              QObject::tr("Put this backup back in place of \"%1\", removing that "
                          "mod if it is still there")
                  .arg(QString::fromStdString(backup_of)));
        }
        // Keep Backup copies are outside the mod list. Pick one from the
        // installed mod's row, never from an external source or mirror.
        if (!entry.is_separator && !entry.is_overwrite && !entry.is_merged &&
            !entry.is_game_native && !entry.is_mirrored && entry.content_dir.isEmpty()) {
          menu.addAction(engine::IconManager::instance().resolve_icon("edit-undo"),
                         QObject::tr("Restore Install Backup..."), w_, [this, mod_id]() {
                           actions_->restore_install_backup(mod_id);
                         });
        }
        if (entry.has_hidden_files) {
          auto *restore =
              menu.addAction(engine::IconManager::instance().resolve_icon("edit-clear"),
                             QObject::tr("Restore Hidden Files"), w_, [this, mod_id]() {
                               actions_->restore_hidden_files({mod_id});
                             });
          restore->setStatusTip(
              QObject::tr("Strip the hidden suffix from every hidden file in the "
                          "selected mod(s), making them visible to the game again."));
        }

        menu.addSeparator();
        menu.addAction(engine::IconManager::instance().resolve_icon("dialog-ok"),
                       QObject::tr("Enable Selected"), w_, [this]() {
                         actions_->toggle_selected_mods(true);
                       });
        menu.addAction(engine::IconManager::instance().resolve_icon("dialog-cancel"),
                       QObject::tr("Disable Selected"), w_, [this]() {
                         actions_->toggle_selected_mods(false);
                       });

        menu.addSeparator();
        menu.addAction(engine::IconManager::instance().resolve_icon("document-edit"),
                       QObject::tr("Rename Mod..."), w_, [this, row]() {
                         actions_->rename_mod_inline(row);
                       });

        // MO2 modlistcontextmenu.cpp:509-511: "Reinstall Mod" sits directly
        // under Rename. Re-runs the install pipeline on the archive this mod
        // was installed from; the pipeline's overwrite query then offers
        // Merge/Replace. Reports why when there is no archive. view-refresh is
        // MO2's own key for this action (it ships in the MO2 pack); the
        // standard reload icon is the fallback for themes without it.
        menu.addAction(engine::IconManager::instance().resolve_icon(
                           "view-refresh", QStyle::SP_BrowserReload),
                       QObject::tr("Reinstall Mod"), w_, [this, mod_id]() {
                         actions_->reinstall_mod(mod_id);
                       });

        // MO2 modlistcontextmenu.cpp:518: "Create Backup" copies the mod's own
        // directory to <name>_backup[N] next to itself, where it becomes a new
        // mod row (generateBackupName, installationmanager.cpp:361-374).
        // Pseudo-rows have no directory of their own to copy.
        if (!entry.is_separator && !entry.is_overwrite && !entry.is_merged &&
            !entry.is_game_native) {
          auto *backup = menu.addAction(
              engine::IconManager::instance().resolve_icon("document-save"),
              QObject::tr("Create Backup"), w_, [this, mod_id]() {
                actions_->create_mod_backup(mod_id);
              });
          backup->setStatusTip(
              QObject::tr("Copy this mod's folder to a new backup mod next to it"));
        }

        // Tweaks submenu - per-mod deploy options (MO2's per-mod tweaks).
        // Mirror/backup (Workspace-0pi5): "Mirror to instance" checkbox for
        // external mods (checked when mirrored). Pseudo-rows never mirror.
        {
          auto *tweaks = menu.addMenu(
              engine::IconManager::instance().resolve_icon("preferences-other"),
              QObject::tr("Tweaks"));
          auto *root_act = tweaks->addAction(QObject::tr("Treat mod as root dir"));
          root_act->setCheckable(true);
          root_act->setChecked(entry.root_override);
          root_act->setEnabled(!entry.is_separator && !entry.is_overwrite &&
                               !entry.is_merged && !entry.is_game_native);
          root_act->setStatusTip(QObject::tr("Deploy the mod's files to the game root "
                                             "instead of the data dir"));
          QObject::connect(root_act, &QAction::triggered, w_, [this, id = entry.id]() {
            const auto *m = w_->mod_model_->find_mod(id);
            if (m)
              actions_->toggle_root_override({id}, !m->root_override);
          });
          const bool is_pseudo = entry.is_separator || entry.is_overwrite ||
                                 entry.is_merged || entry.is_game_native;
          if (!is_pseudo &&
              (entry.is_mirrored || has_live_external_source(w_, entry))) {
            if (entry.is_mirrored && has_live_external_source(w_, entry))
              tweaks->addAction(QObject::tr("Refresh mirror backup"), w_,
                                [this, mod_id]() { actions_->mirror_mod(mod_id); });
            auto *mirror_act = tweaks->addAction(QObject::tr("Mirror to instance"));
            mirror_act->setCheckable(true);
            mirror_act->setChecked(entry.is_mirrored);
            QObject::connect(mirror_act, &QAction::triggered, w_,
                             [this, mod_id](bool checked) {
                               if (checked)
                                 actions_->mirror_mod(mod_id);
                               else
                                 actions_->unmirror_mod(mod_id);
                             });
          }
        }

        menu.addSeparator();
        if (!entry.source_type.isEmpty() && source_visit_info_cb_) {
          auto src = source_visit_info_cb_(entry.source_type, entry.source_id,
                                           entry.source_page_url);
          if (!src.label.isEmpty()) {
            auto *visit_act = menu.addAction(
                engine::IconManager::instance().resolve_icon("text-html"), src.label,
                w_, [src]() {
                  if (!src.url.isEmpty())
                    WebLink::open(src.url);
                });
            visit_act->setEnabled(!src.url.isEmpty());
          }
        }
        menu.addAction(
            engine::IconManager::instance().resolve_icon("folder"),
            QObject::tr("Open in File Manager"), w_, [this, mod_id, entry]() {
              // External mods (Isaac game_dir/mods/): open the real source
              // folder, not the instance stub. mirror_source_for prefers
              // the row's content_dir, then the game's external mods dir;
              // empty when the source is gone - then the instance folder
              // (backup/stub) is the right target.
              auto folder = actions_->mirror_source_for(entry);
              if (folder.empty()) {
                folder = w_->mods_dir_path() / mod_id.toStdString();
                std::error_code ec;
                if (!std::filesystem::exists(folder, ec)) {
                  // Fall back to game's native mods directory
                  auto game_mods_subpath =
                      w_->knowledge_ ? w_->knowledge_->get(w_->current_game_id_,
                                                           "mods_subpath", "")
                                     : "";
                  auto fallback = w_->current_game_dir_;
                  if (!game_mods_subpath.empty())
                    fallback /= game_mods_subpath;
                  folder = fallback / mod_id.toStdString();
                }
              }
              QDesktopServices::openUrl(
                  QUrl::fromLocalFile(QString::fromStdString(folder.string())));
            });

        menu.addSeparator();
        menu.addAction(engine::IconManager::instance().resolve_icon("edit-delete"),
                       QObject::tr("Remove"), w_, [this]() {
                         actions_->remove_selected_mods();
                       });

        // MO2 puts Information last (modlistcontextmenu.cpp:267-273), the
        // default action after all per-type actions.
        menu.addSeparator();
        menu.addAction(
            engine::IconManager::instance().resolve_icon("dialog-information"),
            QObject::tr("Information..."), w_, [this, mod_id]() {
              if (on_data_mod_info_cb_)
                on_data_mod_info_cb_(mod_id, -1);
            });

        menu.exec(w_->mod_view_->viewport()->mapToGlobal(pos));
      });
}

void ModContextMenu::add_category_menus(QMenu &menu, const QString &mod_id) {
  const auto mods_dir = w_->mods_dir_path();
  if (mods_dir.empty())
    return;

  // Current [General] "category" CSV (primary first) from the mod's
  // in-folder meta.ini. Re-read on every toggle so sequential checkbox
  // changes accumulate instead of each overwriting the menu-open snapshot
  // (MO2 mutates the mod info object directly; the meta.ini is our
  // equivalent source of truth).
  QString content;
  for (const auto &row : w_->mod_model_->mods()) {
    if (row.id == mod_id) {
      content = row.content_dir;
      break;
    }
  }
  auto resolve = [mods_dir, root = w_->current_instance_root_, mod_id, content] {
    return engine::ManagerMetadata::resolve(mods_dir, root, mod_id.toStdString(),
                                            content.toStdString());
  };
  auto load_current = [resolve]() {
    engine::ModMeta meta;
    if (!resolve().read(meta))
      return QVector<int>{};
    QVector<int> ids;
    const QString csv = QString::fromStdString(meta.get("General", "category"));
    for (const auto &part : csv.split(QLatin1Char(','), Qt::SkipEmptyParts)) {
      bool ok      = false;
      const int id = part.toInt(&ok);
      if (ok && id > 0 && !ids.contains(id))
        ids.append(id);
    }
    return ids;
  };

  // Persist a new CSV (primary first), update the Category column + filter
  // ids, and re-apply the mod filter so a category-filtered list reacts
  // immediately (MO2 refreshFilter parity).
  auto apply = [this, resolve, mod_id](const QVector<int> &ids) {
    QStringList parts;
    for (int id : ids)
      parts << QString::number(id);
    const auto files = resolve();
    engine::ModMeta meta;
    if (!files.read(meta))
      return;
    meta.set("General", "category", parts.join(QLatin1Char(',')).toStdString());
    if (!files.save(meta))
      return;

    QString primary_name;
    if (!ids.isEmpty()) {
      if (const auto *cat =
              engine::Category::Factory::instance().categoryById(ids.first()))
        primary_name = QString::fromStdString(cat->name);
    }
    w_->mod_model_->set_category(mod_id, primary_name);
    w_->mod_model_->set_category_ids(mod_id, ids);
    // Re-apply the filter via ModListController callback.
    // This is a bit awkward - we need ModListController to call
    // apply_mod_filter. For now, we'll emit a signal or use a callback.
    // TODO: This should be wired through ModListController.
  };

  const QVector<int> current = load_current();

  // "Change Categories": one checkable action per category, alphabetized like
  // the filter panel (MO2's flat category list). Checking appends the id
  // (first checked becomes primary); unchecking removes it and the first
  // remaining id becomes primary.
  auto *change_menu =
      menu.addMenu(engine::IconManager::instance().resolve_icon("preferences-other"),
                   QObject::tr("Change Categories"));
  std::vector<const engine::Category::Factory::Entry *> cats;
  for (const auto &[id, cat] : engine::Category::Factory::instance().categories())
    if (id != 0)
      cats.push_back(&cat);
  std::sort(cats.begin(), cats.end(), [](const auto *a, const auto *b) {
    return QString::fromStdString(a->name).compare(QString::fromStdString(b->name),
                                                   Qt::CaseInsensitive) < 0;
  });
  for (const auto *cat : cats) {
    auto *act = change_menu->addAction(QString::fromStdString(cat->name));
    act->setCheckable(true);
    act->setChecked(current.contains(cat->id));
  }

  // MO2 ModListContextMenu::addCategoryContextMenus
  // (modlistcontextmenu.cpp:344-346) applies on aboutToHide, not on click:
  // the checkbox states are the edit, and the submenu closing commits them.
  // Checking three categories therefore writes one CSV, not three, and the
  // user can undo a tick by ticking it again before leaving.
  // The id order is the CSV order, primary first: an id already in the CSV
  // keeps its slot and a newly checked id lands after the ones already there.
  // MO2 has no such order to keep - it holds the categories in a
  // std::set<int> (modlistcontextmenu.cpp:136) and the primary separately via
  // setPrimaryCategory, applying per-id membership in setCategories
  // (modlistviewactions.cpp:1235-1241) - so this primary-first CSV, and the
  // ordering it must preserve, are ours alone.
  QObject::connect(change_menu, &QMenu::aboutToHide, w_,
                   [this, current, cats, apply, change_menu]() {
                     // `cats` order matches the actions added above, one for one.
                     // Seed from `current` (the CSV's own primary-first order)
                     // and apply only the deltas. Rebuilding from `cats` would
                     // re-sort every id into the alphabetized menu order, so a
                     // mod whose primary is not alphabetically first would have
                     // its primary silently flipped by a menu that was only
                     // opened and closed.
                     QVector<int> ids = current;
                     const auto acts  = change_menu->actions();
                     for (size_t i = 0;
                          i < cats.size() && i < static_cast<size_t>(acts.size());
                          ++i) {
                       if (acts.at(static_cast<qsizetype>(i))->isChecked()) {
                         if (!ids.contains(cats[i]->id))
                           ids.append(cats[i]->id);
                       } else {
                         ids.removeAll(cats[i]->id);
                       }
                     }
                     if (ids != current)
                       apply(ids);
                   });

  // "Primary Category": radio buttons for the checked categories only (MO2
  // parity). Selecting one moves it to the front of the CSV. MO2 commits on
  // aboutToHide (modlistcontextmenu.cpp:351-355) and only when a radio is
  // actually checked, so opening the menu and leaving it alone writes nothing.
  auto *primary_menu =
      menu.addMenu(engine::IconManager::instance().resolve_icon("view-sort"),
                   QObject::tr("Primary Category"));
  if (current.isEmpty()) {
    primary_menu->setEnabled(false);
  } else {
    auto *group = new QActionGroup(primary_menu);
    for (int id : current) {
      const auto *cat = engine::Category::Factory::instance().categoryById(id);
      auto *act       = primary_menu->addAction(cat ? QString::fromStdString(cat->name)
                                                    : QString::number(id));
      act->setCheckable(true);
      act->setChecked(id == current.first());
      act->setData(id);
      group->addAction(act);
    }
    QObject::connect(primary_menu, &QMenu::aboutToHide, w_,
                     [current, apply, primary_menu]() {
                       for (const auto *act : primary_menu->actions()) {
                         if (!act->isChecked())
                           continue;
                         const int id = act->data().toInt();
                         if (id == current.first())
                           return;  // unchanged: the menu was opened and left alone
                         QVector<int> ids = current;
                         ids.removeAll(id);
                         ids.prepend(id);
                         apply(ids);
                         return;
                       }
                     });
  }
}

}  // namespace ui
