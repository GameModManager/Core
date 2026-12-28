#pragma once

#include <QList>
#include <QObject>
#include <QModelIndex>
#include <QString>
#include <QStringList>
#include <filesystem>
#include <functional>
#include <utility>

namespace ui {

class MainWindow;
class TaskDialog;
class ModStore;
struct ModEntry;

// Testable seam for the Remove Mods confirmation (Workspace-52hc): fills a
// TaskDialog with the Remove Mods title, the selected-mod count as the main
// text, the mod list in the details pane, a Question icon, and Yes/No
// command links. Shared between the controller and the dialog tests.
void configure_remove_mods_dialog(TaskDialog &dlg, const QStringList &mod_names);

// Mod::Actions - extracted action methods for mod operations (remove, move,
// toggle, create separator, rename, color, etc.).
//
// Each action operates on the model via MainWindow's mod_model_ and mod_view_.
// Callbacks are provided for cross-controller calls that stay in
// ModListController.
class ModActions {
public:
  explicit ModActions(MainWindow *w);

  // The ids of the selected mod rows, resolved ONCE through the sort proxy.
  // Selection actions must work on these ids, never on QModelIndex values or
  // source rows: both go stale as soon as the first mutation changes the model.
  [[nodiscard]] QStringList selected_mod_ids() const;

  // Every removal of a mod goes through the store (see mod_store.h).
  void set_mod_store(ModStore *store) { store_ = store; }

  // Set callbacks for cross-controller operations that remain in
  // ModListController.
  void set_sync_mod_enable_state(std::function<void(const QString &, bool)> cb);
  void set_sync_mod_enable_batch(std::function<void(const QStringList &, bool)> cb) {
    sync_mod_enable_batch_cb_ = std::move(cb);
  }
  void set_refresh_data_tab(std::function<void()> cb);
  void set_apply_mod_filter(std::function<void()> cb);
  void set_to_source_row(std::function<int(const QModelIndex &)> cb);
  void set_load_mods_from_game(std::function<void()> cb);

  // Context-menu actions.
  void remove_selected_mods();
  void move_to_separator(const QString &mod_id, const QString &sep_id);
  void send_to_separator(const QString &mod_id);
  void send_selected_to_separator(const QStringList &mod_ids);
  void send_to_highest_priority(const QString &id);
  void send_to_lowest_priority(const QString &id);
  void send_to_highest_in_separator(const QString &id);
  void send_to_lowest_in_separator(const QString &id);
  // MO2 "Send to First/Last Conflict": move the mod to the lowest priority
  // among the mods it wins against, or the highest among the mods that win
  // against it. No-op when it conflicts with nothing in that direction.
  void send_to_first_conflict(const QString &id);
  void send_to_last_conflict(const QString &id);
  void priority_move_selected(int step);
  void toggle_selected_mods(bool enabled);
  // MO2 ModListGlobalContextMenu "Enable all"/"Disable all"
  // (modlistcontextmenu.cpp:80-92): every mod the filter matches, walked on
  // the MODEL (modlistviewactions.cpp:214 via flatIndex) so mods inside
  // folded separators are reached even though the view hides them. The
  // verdict comes from ModList::is_row_filter_visible, recorded by
  // apply_mod_filter before the fold override.
  void toggle_all_mods(bool enabled);
  // MO2's global "Refresh" (modlistcontextmenu.cpp:96): re-read the mods dir.
  void reload_mod_list();
  void toggle_root_override(const QStringList &ids, bool on);

  // Mirror/backup for external mods (Workspace-0pi5). mirror_mod copies the
  // external source folder into instance/mods/ and stamps [Mirror] only
  // in the backup. Re-mirroring compares nested content, excluding root
  // meta.ini. unmirror_mod deletes the backup and clears any legacy
  // source marker. The batch variants run over the current view
  // selection and report a single counted status message.
  void mirror_mod(const QString &mod_id);
  void unmirror_mod(const QString &mod_id);
  void mirror_selected_mods();
  void refresh_selected_mirrors();
  void unmirror_selected_mods();

  // Reinstall: re-run the install pipeline on the archive this mod was
  // installed from (MO2 ModListViewActions::reinstallMod). Reports why when
  // there is no archive to reinstall from.
  void reinstall_mod(const QString &mod_id);

  // MO2 ModListViewActions::restoreHiddenFiles (modlistviewactions.cpp:1053):
  // strip the hidden suffix from every file under each of `mod_ids` and
  // refresh the mod list flags. Confirms first, MO2's exact wording.
  void restore_hidden_files(const QStringList &mod_ids);

  // Per-mod directory backup (MO2 ModListViewActions::createBackup /
  // restoreBackup, modlistviewactions.cpp:1041-1051 / :1313-1343). Copy the
  // mod's own folder to `<id>_backup[N]` next to itself; restore puts that
  // folder back under the name it was made from, removing whatever is in the
  // way once the user has confirmed. `mod_id` is a mod the user picked, not a
  // name to type.
  void create_mod_backup(const QString &mod_id);
  void restore_mod_backup(const QString &mod_id);
  void restore_install_backup(const QString &mod_id);

  // Resolve the live external source folder for a mod row: content_dir
  // when it is still a directory, else the game's external mods dir.
  // Empty when neither exists (not an external mod, or its source is
  // gone). Shared with the context menu's Open in File Manager so both
  // target the real source, never the instance stub.
  std::filesystem::path mirror_source_for(const ModEntry &entry);

  // Separator creation.
  void create_separator_at_row(int row);
  QString create_separator_named(const QString &name, const QString &color);
  void create_separator();
  void create_empty_mod();
  // Creates and lists an empty mod; its id, or empty with *error set.
  QString create_mod(const QString &name, QString *error);

  // Rename.
  void rename_mod_inline(int row);
  void apply_rename(int row, const QString &name);
  void delete_separator(int row);

  // Color.
  void select_color_for_selected();
  void reset_color_for_selected();

private:
  enum class MirrorAction { Create, Refresh, Remove };
  void start_mirrors(const QStringList &ids, MirrorAction action);
  QObject mirror_context_;
  bool mirror_busy_ = false;
  void set_action_status(const QString &text);
  void restore_backup_folder(const std::filesystem::path &mods_dir,
                             const std::filesystem::path &backup_dir,
                             const QString &restored_name);

  MainWindow *w_ = nullptr;
  ModStore *store_ = nullptr;

  // Callbacks for cross-controller operations.
  std::function<void(const QStringList &, bool)> sync_mod_enable_batch_cb_;
  std::function<void()> refresh_data_tab_cb_;
  std::function<void()> apply_mod_filter_cb_;
  std::function<void()> load_mods_from_game_cb_;
  std::function<int(const QModelIndex &)> to_source_row_cb_;
};

}  // namespace ui
