#pragma once

#include <QJsonObject>
#include <QObject>
#include <QString>
#include <QStringList>
#include <filesystem>
#include <functional>
#include <optional>
#include <string>

#include "engine/instance/instance.h"
#include "engine/modpack/model.h"
#include "ui/game_selection/game_card.h"
#include "ui/main_window/main_window.h"

namespace engine::Uri {
struct NxmLink;
}  // namespace engine::Uri

namespace ui {

class TaskDialog;

void show_plugin_discovery(QWidget *parent, engine::PluginLoader &loader);
void add_discovery_guidance(QWidget *parent, engine::PluginLoader *loader);

// Testable seam for the instance-switch restart confirmation
// (Workspace-nef3, MO2 U044 parity): fills a TaskDialog with the restart
// title, the must-restart main/content text, a Question icon, and
// Restart(Yes) plus either Continue(No, "Some things might be weird.") or
// Cancel command links. allow_continue is only true when the
// restart-on-instance-switch setting is OFF - with it on, a live switch is
// exactly what the setting exists to avoid, so the only alternative to
// restarting is cancelling. No remember row - MO2 asks every time here.
// Shared between the controller and the dialog tests.
void configure_instance_restart_dialog(TaskDialog &dlg, bool allow_continue = true);

// App/instance shell: loading a game instance (set_game_info), app-state
// persistence, the settings dialog, instance switcher/statistics, pipeline
// window, NXM protocol registration, and the menu bar wiring. Split out of the
// 7211-line main_window.cpp (Issue #16).
class SettingsController : public QObject {
  Q_OBJECT
public:
  explicit SettingsController(MainWindow *w, QObject *parent = nullptr);

  quint64 instance_generation() const { return instance_generation_; }

  // Test seam for the relaunch: replaces ui::restart_application() on the
  // switch path, so a test can drive the real switch_to_instance() and assert
  // the relaunch arguments without a process ever being started. Empty by
  // default - production always relaunches for real.
  void set_restart_hook(std::function<void(const QStringList &)> hook) {
    restart_hook_ = std::move(hook);
  }

  // Builds the menu bar and connects its actions to the controllers. Called
  // from the MainWindow ctor (the composer owns the toolbar; the wiring
  // lives here so main_window.cpp stays under 300 lines).
  void setup_menu_bar();
  void connect_menu_actions();

  bool choose_download_instance(const std::string &game_id,
                                const engine::Uri::NxmLink &link);
  static bool restart_for_download(const QString &instance, const std::string &url);
  static std::string take_restart_download();

  bool can_change_instance(bool allow_pause = false) const;

public slots:
  void set_game_info(const std::string &game_id, const std::string &game_display_name,
                     const std::string &profile_name            = "Default",
                     const std::filesystem::path &game_dir      = {},
                     const std::filesystem::path &instance_root = {});
  void save_app_state();
  void restore_app_state();
  QJsonObject read_app_state_extra() const;
  void restore_exec_selection();
  void show_settings_dialog();
  // Re-apply settings that may have changed in the settings dialog (icons,
  // nesting, scrollbar policy, compact downloads, nexus queue). Called after
  // the dialog closes in popup mode and after the settings tab closes in
  // Full UI tab mode.
  void apply_settings_changes();
  // Apply the per-instance "Nested mod list" setting to the model. Called on
  // scan finish (before load_order so folds/links render correctly) and after
  // the settings dialog closes.
  void apply_nesting_setting();
  void show_instance_statistics();
  void show_pipeline_window();
  // Shows the DEBUG panel (DebugWindow) for the current instance. Lazily
  // creates the window owned by MainWindow the first time it is requested.
  // Exposed as a slot so the Diagnostics tab button can wire to it.
  void show_debug_window();
  void show_instance_switcher();
  bool switch_to_instance(const QString &name);
  // Runs the "Create new instance" flow: detects installed games, shows the
  // GameSelectionWidget picker, creates the instance and switches to it.
  // Returns true when an instance was created and loaded, false when the user
  // cancelled the picker or creation failed. Shared by the popup switcher
  // (after the dialog's create button) and the Full UI tab-mode switcher.
  bool create_new_instance();
  // Guided wizard variant (Workspace-ffei). Used when the global setting
  // instance_creation_wizard is on. Returns true on creation+switch.
  bool create_instance_wizard(const GameEntry *preselected = nullptr);
  void refresh_recent_instances();
  void prompt_nxm_registration();
  void ensure_nxm_handler_default();

  // Global event filter (installed on QApplication by MainWindow): the Konami
  // code easter egg toggles the debug window. Returns true when the event was
  // consumed; MainWindow::eventFilter falls through to QMainWindow otherwise.
  bool handle_global_event(QObject *obj, QEvent *event);

  // File > Import Modpack flow: import dialog -> instance selection ->
  // install wizard. Each step cancels the rest when dismissed.
  // preset_file pre-selects a .gmmpack in the import dialog (used by the
  // main-window drag-and-drop handler); empty keeps the dialog untouched.
  void import_modpack(const QString &preset_file = {});

  // An nxm:// COLLECTION link clicked in a browser. A collection names a list
  // of mods for one game and no file, so it cannot go into the download queue
  // the way a mod link does - it needs a home first. Asks which: append to the
  // active instance (only when that instance is for the collection's game), a
  // named instance of that game, or a brand new one. Nothing is fetched before
  // that answer, so cancelling costs nothing at all.
  void handle_collection_link(const engine::Uri::NxmLink &link,
                              const std::string &game_id);

  // File > Export Modpack: capture instance snapshot, open export wizard,
  // produce a .gmmpack archive.
  void export_modpack();

private:
  bool activate_live(std::string game_id, std::string display_name,
                     std::string profile, std::filesystem::path game_dir,
                     std::filesystem::path root, std::string selected = {},
                     std::optional<engine::Uri::NxmLink> pending = std::nullopt);
  void apply_game_info(const std::string &game_id, const std::string &display_name,
                       const std::string &profile, const std::filesystem::path &game_dir,
                       const std::filesystem::path &root);
  bool instance_available(bool allow_pause) const;
  bool switch_instance(const QString &name, const engine::Uri::NxmLink *pending);
  void offer_nxm_registration(const std::string &runtime_default);
  // Constructs the DebugWindow (parented to MainWindow) and wires the
  // late-bound pointers (game knowledge, profile manager) so the Info tab
  // has the metadata it needs. Centralized so every DebugWindow creation
  // site gets the same wiring.
  class DebugWindow *create_debug_window();

  // Run the import dialog over a collection URL and hand back the converted
  // pack. Nothing is fetched until this is called, which is what lets a
  // cancelled choice cost nothing. Empty when the dialog was dismissed or the
  // collection could not be read.
  std::optional<engine::gmmpack::Gmmpack> fetch_collection_pack(const std::string &url);

  // Hand a fetched pack to the install wizard, seeded with the target
  // instance's own directories so an append has somewhere real to land.
  // create_new keeps the wizard's Paths step; an append skips it.
  void install_pack_into(engine::gmmpack::Gmmpack pack, const engine::Instance &target,
                         bool create_new);

  MainWindow *w_ = nullptr;
  bool switching_ = false;
  quint64 instance_generation_ = 0;
  // Test-injected relaunch target; empty means the real restart_application.
  std::function<void(const QStringList &)> restart_hook_;
};

}  // namespace ui