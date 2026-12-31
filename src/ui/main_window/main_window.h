#pragma once

#include <QByteArray>
#include <QHash>
#include <QMainWindow>
#include <QPointer>
#include <QString>
#include <QStringList>
#include <QVector>
#include <cctype>
#include <filesystem>
#include <functional>
#include <memory>
#include <optional>
#include <sstream>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "engine/instance/instance.h"
#include "engine/pipeline/pipeline.h"
#include "engine/trace/trace_recorder.h"
#include "engine/deploy/interface.h"
#include "engine/deploy/launch/proton_tools.h"
#include "engine/game/esp/plugin_database.h"
#include "engine/game/registry/game_knowledge.h"
#include "engine/index/conflict_engine.h"
#include "engine/mod/meta/mod_meta.h"
#include "engine/profile/profile.h"
#include "engine/uri/router.h"
#include "platform/platform.h"
#include "ui/ui_locker.h"

class QSplitter;
class QToolBar;
class QMenu;
class QKeyEvent;
class QLabel;
class QLCDNumber;
class QPushButton;
class QCheckBox;
class QTreeWidget;
class QTimer;

namespace engine::Uri {
struct NxmLink;
}
namespace engine {
class GameKnowledge;
class PluginLoader;
class ManagedGames;
class NxmIpcServer;
using NxmLink = Uri::NxmLink;
struct ConflictStats;
class StyleManager;
class Platform;
namespace Sorter {
  namespace Loot {
    struct Result;
  }
}  // namespace Sorter
struct LaunchParams;
}  // namespace engine

namespace ui {

class DebugWindow;
class ModList;
class ModListSortProxy;
class ModView;
class ColumnToggleHeaderView;
class MainToolbar;
class ProfileBar;
class ModFilterBar;
class CategoryFilterPanel;
class RightPanel;
class MainTabContainer;
class DeployThread;
class GamePathBanner;
class SystemTrayManager;

// Issue #16 controller split: the controllers own the behavior that used to
// live in the 7211-line main_window.cpp; MainWindow is the composer (<300
// lines) that owns the widgets and connects the controllers. They are friends
// so they can reach the shared members below through w_->.
class ModListController;
class LaunchController;
class OverwriteController;
class QueueController;
class SettingsController;
class DownloadsController;
class TabModeController;
class ModActions;
class ModStore;
class ModContextMenu;
class BackupActions;

// Forward-declared: fully defined in ui/widgets/profile_bar.h, which owns the
// FolderKind enum and is included before any use in .cpp files.
enum class FolderKind;
class ConsolePanel;
class StatusBar;
class PipelineThread;
class PipelineWorker;
class AppMenuBar;
class PipelineWindow;
class PluginsTab;
class DataTab;
class ModInfoDialog;
class InstallProgressDialog;
class LootSortThread;
class ConflictScanThread;
class ModScanThread;
class SourceUpdateThread;
class PluginDbLoadThread;
struct ModInfoData;
struct ModEntry;
struct ConflictScanResult;
struct ConflictScanRequest;
struct ModScanResult;
struct ModScanRequest;
struct PluginDbLoadRequest;
namespace preview {
  class PreviewWindow;
}

// Both queues carry the row's content_dir alongside the id (Workspace-8tqw):
// the on-disk sentinel must be written next to the real source
// (<game_dir>/mods/<id> for Isaac-style external mods), not into the instance
// stub/backup. Captured at enqueue time so a source that disappears before the
// flush still resolves sanely.
struct PendingToggle {
  QString mod_id;
  bool enabled = false;
  QString content_dir;
};

// One deferred disable/enable operation for a delayed_disable game (e.g.
// Isaac's Direct deploy mode). The engine skips the immediate on-disk sentinel
// write on toggle and records the desired state here instead; the queue is
// flushed synchronously in launch_with_executable before the deploy worker
// starts, so the deploy (which reads on-disk sentinels) sees the reconciled
// state. Latest-wins per mod_id; a profile switch queues the FULL desired
// profile state (idempotent, self-healing).
struct DeferredDisable {
  std::string mod_id;
  bool enabled = false;
  std::string content_dir;
};

class MainWindow : public QMainWindow {
  Q_OBJECT
public:
  explicit MainWindow(QWidget *parent = nullptr);
  // Out-of-line so the unique_ptr controller members (ModListController,
  // SettingsController, ...) are destroyed where their complete types are
  // visible (main_window.cpp includes every controller header).
  ~MainWindow() override;

  void set_game_info(const std::string &game_id, const std::string &game_display_name,
                     const std::string &profile_name            = "Default",
                     const std::filesystem::path &game_dir      = {},
                     const std::filesystem::path &instance_root = {});

  // Opens the game-directory picker, persists the choice to instance.toml
  // (read-before-write) and reloads through set_game_info. Returns true
  // when a game dir is now set. Shared by the banner (Workspace-tnj) and
  // the launch/deploy guards (Workspace-wk8).
  bool prompt_for_game_path();

  void set_game_knowledge(engine::GameKnowledge *knowledge) { knowledge_ = knowledge; }
  void set_plugin_loader(engine::PluginLoader *loader) { plugin_loader_ = loader; }
  void set_managed_games(engine::ManagedGames *mg) { managed_games_ = mg; }
  void set_style_manager(engine::StyleManager *sm) { style_manager_ = sm; }
  void set_platform(engine::Platform *platform) { platform_ = platform; }

  // The only sanctioned way to replace the active ProfileManager.
  // DebugWindow caches a non-owning ProfileManager* and reads it from its
  // populators, so replacing active_profile_ behind its back frees the
  // object it still points at; the next populate then locks a destroyed
  // std::mutex and aborts. Re-binding here keeps the two in step no matter
  // which caller replaces the profile (instance switch or profile switch).
  void set_active_profile(std::unique_ptr<engine::profile::ProfileManager> profile);

  // The QApplication's initial (native platform) style name, captured before
  // any user-selected style is applied. Used to restore "Default (system)"
  // after a built-in Qt style was picked in Settings.
  void set_native_style_name(const QString &name) { native_style_name_ = name; }

  // NXM download routing - call when an nxm:// link is received. Delegates
  // to the DownloadsController (Issue #16); kept on MainWindow as the
  // public entry point used by main.cpp.
  void handle_nxm_download(const engine::NxmLink &link);

  // modl:// download routing - call when a modl:// link is received. Same
  // delegation pattern as handle_nxm_download.
  void handle_modl_download(const engine::Uri::ModlLink &link);

  [[nodiscard]] ModView *mod_view() const { return mod_view_; }
  [[nodiscard]] QSplitter *console_splitter() const { return console_splitter_; }

  // The game the current instance is bound to, empty when no game is set.
  // The mod update check needs it to ask the mod update database about the
  // game whose mod was just installed.
  [[nodiscard]] const std::string &current_game_id() const { return current_game_id_; }

  // True while a mod scan / install pipeline stage owns the UI state
  // (loading_ flag). Tests and controllers use it to defer disk-effect
  // assertions until the async instance scan has landed.
  [[nodiscard]] bool is_loading() const { return loading_; }

  // The generation a source update result must carry to be accepted;
  // ModListController::on_source_update_finished() drops anything else as
  // stale. Readable so a test can hand that slot a result of its own: the
  // branch order in that slot is the feature, and the only results that can
  // expose it (a refusal that also counts updates) are ones the sweeps do
  // not currently produce.
  [[nodiscard]] quint64 source_update_generation() const {
    return source_update_generation_;
  }

  // The install worker, so a test can emit the real install_complete signal and
  // be answered by the real DownloadsController lambda. The worker is created
  // without a QObject parent (PipelineThread owns it), so findChild cannot
  // reach it, and the branch under test - which download row an install marks
  // Installed - lives in that lambda, not in anything the panel exposes.
  [[nodiscard]] ui::PipelineWorker *pipeline_worker() const;

  // The instance/app shell controller, so a test can drive the real
  // switch_to_instance() through its restart seam (set_restart_hook) without
  // going through the menu. Same pattern as pipeline_worker() above.
  [[nodiscard]] ui::SettingsController *settings_controller() const {
    return settings_.get();
  }

  // Marks the next close() as a process restart (instance switch): closeEvent
  // must quit, never hide to the tray, and must not ask about cancelling
  // downloads - the switch has already paused them deliberately and they
  // survive the relaunch. Without this, minimize-to-tray turns the switch's
  // close() into a hide - the app disappears and nothing switches. The flag
  // is the same one the tray Quit uses, so a vetoed close un-latches it
  // exactly as for a tray quit.
  void begin_restart() {
    quitting_   = true;
    restarting_ = true;
  }
  // True between begin_restart() and the close it describes (consumed by
  // closeEvent, so it applies to exactly one close).
  [[nodiscard]] bool is_restarting() const { return restarting_; }

  // Lock or unlock the whole mod manager interface. Locking blocks user
  // interaction (mouse + keyboard) across the main window and greys it out,
  // so long-running operations like archive installs can't race the user.
  // The reason decides whether Settings::lock_gui() is honoured; see
  // ui::LockReason. Always unlock when the operation finishes or cancels -
  // every path that locks must unlock on completion/failure.
  //
  // lock_ui returns whether the lock actually engaged. Only unlock_ui() then:
  // there is one shared Locker, and its unlock() is unconditional, so a caller
  // unlocking a lock its own call declined would lift somebody else's.
  bool lock_ui(LockReason reason);
  void unlock_ui();

  // Apply saved window geometry after show() - needed for Wayland where
  // restoreGeometry() before platform-window creation is silently ignored.
  void apply_initial_geometry();

  // Bring the window back on screen and take focus, whatever put it away:
  // the tray icon, the tray menu, or another instance asking us to come
  // forward over the single-instance socket. Safe to call when the window is
  // already visible - it is then just a raise and an activate.
  void restore_window();

  // Startup hooks for the command line (MO2 CommandLine::pick/profile).
  // show_instance_switcher() opens the modal instance selector - the same
  // path the Settings menu item takes. switch_profile() runs the normal
  // profile switch (save current, load target, re-scan), so a -p at startup
  // is indistinguishable from picking the profile by hand afterwards.
  void show_instance_switcher();
  void switch_profile(const QString &profile);

protected:
  void closeEvent(QCloseEvent *event) override;
  bool eventFilter(QObject *obj, QEvent *event) override;
  void resizeEvent(QResizeEvent *event) override;
  // MO2 MainWindow::keyReleaseEvent (references/modorganizer/src/mainwindow.cpp:4054-4068):
  // a hidden menu bar is brought back on an Alt key RELEASE. Without this the
  // View > Show Menu Bar toggle is a one-way door - the only way out is the
  // window manager's own Alt behaviour, which not every WM provides.
  void keyReleaseEvent(QKeyEvent *event) override;
  // .gmmpack/.zip drops anywhere on the window open the Import Modpack
  // flow with the file pre-selected (Workspace-pi2p).
  void dragEnterEvent(QDragEnterEvent *event) override;
  void dragLeaveEvent(QDragLeaveEvent *event) override;
  void dropEvent(QDropEvent *event) override;

private slots:
  void on_notification(const QString &title, const QString &message);

private:
  void update_title();
  // MO2 setFilterShortcuts (references/modorganizer/src/mainwindow.cpp:204-232):
  // Ctrl+F focuses + selects the active filter input, Escape clears it.
  // `left_pane` and the right panel each get their own Ctrl+F / Escape pair
  // (see add_filter_shortcuts). Called once, after both panes exist.
  void setup_filter_shortcuts(QWidget *left_pane);
  // `pane` is the widget the firing shortcut was scoped to. It names which of
  // the two bars is the active filter, so it - not "whichever bar happens to
  // hold focus" - decides where Ctrl+F goes and what Escape clears.
  void focus_active_filter(QWidget *pane);
  void clear_active_filter(QWidget *pane);
  // One Ctrl+F / Escape pair scoped to `owner` and its children (MO2's
  // setFilterShortcuts, which registers the pair on the list widget and its
  // filter edit with WidgetWithChildrenShortcut). Scoping them to the pane
  // rather than the window is what keeps Escape from clearing a filter the
  // user is nowhere near.
  void add_filter_shortcuts(QWidget *owner);

  // --- Shared state owned by the composer, used by the controllers ---
  AppMenuBar *menu_bar_     = nullptr;
  QToolBar *toolbar_area_   = nullptr;
  MainToolbar *toolbar_     = nullptr;
  ProfileBar *profile_bar_  = nullptr;
  ModFilterBar *filter_bar_ = nullptr;
  // MO2-style category filter panel (checkable category tree + Clear/Edit).
  // Hidden by default; the << / >> toggle in the filter bar shows/hides it.
  CategoryFilterPanel *category_filter_panel_ = nullptr;
  ModView *mod_view_                          = nullptr;
  // MO2-style digital counter above the mod list (enabled mod count),
  // right-aligned; updated by ModListController on list/toggle changes.
  QLCDNumber *mod_count_enabled_      = nullptr;
  ColumnToggleHeaderView *mod_header_ = nullptr;
  ModList *mod_model_                 = nullptr;
  ModListSortProxy *sort_proxy_ = nullptr;
  RightPanel *right_panel_            = nullptr;
  QSplitter *main_splitter_           = nullptr;
  QSplitter *console_splitter_        = nullptr;
  // Central widget: tab 0 holds console_splitter_ (the Main tab); dynamic
  // view tabs (Settings, Pipeline, ...) are added by TabModeController when
  // Full UI mode is ON.
  MainTabContainer *main_tab_container_ = nullptr;
  ConsolePanel *console_                = nullptr;
  StatusBar *status_bar_                = nullptr;
  // "Set Game Path" banner (Workspace-tnj): visible while a game-less
  // instance is loaded; lives at the top of the main area.
  GamePathBanner *game_path_banner_    = nullptr;
  QPointer<QWidget> close_after_modal_;
  bool install_pending_ = false;
  // Hands plugins' file mappings to the deploy that is about to run.
  std::function<void()> refresh_plugin_mappings_;
  // Plugin installers, asked on the UI thread about each extracted archive.
  QString reinstall_archive_;  // set while Reinstall runs, for plugin installers
  std::function<engine::InstallerOutcome(const std::filesystem::path &,
                                         const std::filesystem::path &,
                                         const std::string &)>
      plugin_installers_;
  // Asked before a program starts (binary, working dir, arguments); false vetoes.
  std::function<bool(const QString &, const QString &, const QString &)> launch_guard_;
  PipelineThread *pipeline_thread_     = nullptr;
  engine::GameKnowledge *knowledge_    = nullptr;
  engine::PluginLoader *plugin_loader_ = nullptr;
  engine::ManagedGames *managed_games_ = nullptr;
  QString native_style_name_;
  engine::StyleManager *style_manager_ = nullptr;
  engine::Platform *platform_          = nullptr;
  engine::NxmIpcServer *nxm_ipc_       = nullptr;
  std::unique_ptr<Deploy::Interface> deploy_strategy_;
  bool nxm_handler_check_done_ = false;

  std::string current_game_id_;
  std::string current_game_name_;
  std::string current_profile_name_ = "Default";
  std::filesystem::path current_game_dir_;
  quint64 instance_generation_ = 0;
  std::filesystem::path current_instance_root_;
  bool loading_ = false;
  // The active profile's engine model (modlist.txt state). Owned by the
  // window; created on instance load, replaced on profile switch. The UI's
  // ModList is converged with it after every scan
  // (on_mod_scan_finished) and every toggle (sync_mod_enable_state), so the
  // profile's modlist.txt is the per-profile source of truth for enabled
  // state - never the global on-disk disable.it marker.
  std::unique_ptr<engine::profile::ProfileManager> active_profile_;
  // Plugin database driving the Plugins tab (empty until a plugin-capable
  // game is loaded). Rebuilt on refresh; toggles/moves save the profile.
  engine::PluginDb::Database plugins_db_;
  ui::PluginsTab *plugins_tab_widget_ = nullptr;
  // Long-lived LOOT sort worker thread (created on first use, reused).
  ui::LootSortThread *loot_sort_thread_ = nullptr;
  // Data tab context-menu targets. data_tab_widget_ is set by set_game_info()
  // after each right-panel rebuild; preview_window_ is lazily created on the
  // first preview request and kept across rebuilds.
  ui::DataTab *data_tab_widget_               = nullptr;
  ui::preview::PreviewWindow *preview_window_ = nullptr;
  // Selection-highlight indexes, rebuilt once per plugin refresh (O(P)); the
  // per-selection work is then lookups only, so huge mod lists stay cheap.
  // owner_mod -> plugin names the mod owns; name -> row in plugins_db_.
  QHash<QString, QVector<QString>> plugin_owner_index_;
  QHash<QString, int> plugin_row_by_name_;
  // Toolbar shortcut pins: game-relative executable paths referencing the
  // executables list (Issue #34). The icon, args/cwd/env, output mod and
  // title are inherited from the referenced Executables::Entry at click time.
  QStringList toolbar_shortcut_paths_;
  std::vector<std::string> saved_executables_;
  std::string pending_nxm_url_;
  // In-flight/known Nexus downloads keyed by "<mod_id>-<file_id>", kept so a
  // paused download can be resumed with its original NXM link.
  std::unordered_map<std::string, engine::NxmLink> nxm_links_;
  // In-flight/known modl:// downloads keyed by the download id, kept so a
  // paused download can be resumed with its original modl link.
  std::unordered_map<std::string, engine::Uri::ModlLink> modl_links_;
  // In-flight/known LoversLab downloads keyed by the download id, kept so a
  // paused download can be resumed with its original ?do=download URL.
  std::unordered_map<std::string, std::string> url_downloads_;
  int64_t running_process_pid_ = -1;
  // wait() status of the launched root process, set by whichever watchdog
  // tick reaps it; -1 while it has not been reaped.
  int running_root_wait_status_ = -1;
  QTimer *process_watch_timer_ = nullptr;
  bool overlay_launched_       = false;
  bool capture_overlay_        = false;  // requested strategy, before fallback
  std::filesystem::path capture_instance_;
  std::string
      cgroup_path_;  // cgroup v2 path for process tracking (empty = unavailable)
  std::filesystem::file_time_type launch_time_;
  std::filesystem::path
      staging_dir_;  // non-empty when OverlayFS deploy strategy is active
  // "Output to mod" session: scratch capture dir + target mod folder.
  // Both empty = default Overwrite capture.
  std::filesystem::path output_session_scratch_;
  std::filesystem::path output_mod_dir_;
  std::filesystem::path conflict_cache_path_;  // path to conflict cache JSON
  engine::PathRegistry last_conflict_registry_;
  // Conflict recompute machinery (P8.1): debounce timer coalesces rapid
  // toggle/reorder requests; the scan runs on ConflictScanThread with at most
  // one in flight (conflict_scan_running_); requests arriving mid-scan queue
  // a fresh scan (conflict_scan_pending_); generation drops stale results;
  // invalidations of the quick-token cache are applied by the worker before
  // it scans. Follow-ups run on the main thread after the results land.
  QTimer *conflict_debounce_timer_              = nullptr;
  ui::ConflictScanThread *conflict_scan_thread_ = nullptr;
  bool conflict_scan_running_                   = false;
  bool conflict_scan_pending_                   = false;
  quint64 conflict_scan_generation_             = 0;
  std::unordered_set<std::string> conflict_invalidate_pending_;
  std::vector<std::function<void()>> conflict_scan_pending_follow_ups_;
  std::vector<std::function<void()>> conflict_scan_active_follow_ups_;
  // Mod scan machinery (P8.2): load_mods_from_game() launches the scan on
  // ModScanThread; generation drops a stale result (refresh or instance
  // switch superseded it). No reentrancy flag needed - the model is only
  // touched from on_mod_scan_finished on the main thread, and the worker
  // thread serializes queued scans.
  ui::ModScanThread *mod_scan_thread_ = nullptr;
  quint64 mod_scan_generation_        = 0;
  // Source mod-update sweep machinery: ModListController::check_mod_updates()
  // runs every registered provider's check_updates() on SourceUpdateThread
  // (gmm-source-update). One sweep in flight (source_update_running_); a
  // second request while it runs is refused rather than queued, because the
  // sweep answers from persisted page state - asking twice in a row cannot
  // find anything the first did not, and every request costs the sources'
  // rate-limit budget. generation drops a result that a game switch
  // superseded. NO timer drives this: a settled library costs one request a
  // sweep and the verdict lives in each meta.ini, so a re-check is a user
  // action, never an automatic poll.
  ui::SourceUpdateThread *source_update_thread_ = nullptr;
  bool source_update_running_                   = false;
  quint64 source_update_generation_             = 0;
  // Plugin-DB preload machinery (P8.5/T6): launch_plugin_db_preload() runs
  // the plugin-DB disk load concurrently with the mod scan on
  // PluginDbLoadThread (gmm-plugin-db). plugin_db_generation_ drops a stale
  // load (instance switch bumps it); preload_pending_ is true only between a
  // launch and its consumption - either adoption by refresh_plugins_tab() or
  // a synchronous fallback read (which discards the pending preload so it
  // can't land late and clobber fresher data).
  ui::PluginDbLoadThread *plugin_db_load_thread_ = nullptr;
  quint64 plugin_db_generation_                  = 0;
  bool preload_pending_                          = false;
  std::optional<engine::PluginDb::Database> preloaded_plugin_db_;
  std::filesystem::path preloaded_plugin_db_game_dir_;
  // Launch deploy machinery (P8.4): launch_with_executable() builds a
  // LaunchPrepRequest snapshot and runs prepare_launch_params on DeployThread
  // (gmm-deploy); launch_game() only ever runs from on_launch_params_prepared
  // after the deploy finished, so the game provably never starts before
  // .gmm_staging is fully populated. launch_prep_pending_ re-entry-guards the
  // gap; a stale result (instance switched mid-deploy) is dropped.
  ui::DeployThread *launch_deploy_thread_ = nullptr;
  quint64 launch_context_generation_ = 0;
  bool launch_prep_pending_               = false;
  engine::Instance
      current_instance_;  // loaded per-folder overrides for the active instance
  QPointer<ui::ModInfoDialog> modinfo_dialog_;  // alive while the dialog is open
  // Keep the validated directories together across metadata-only TOML reloads.
  engine::Instance::Paths instance_paths_;
  // --- Path helpers (inlined: the composer stays thin, Issue #16) ---
  // NOTE: per-mod meta.ini lives in-folder at mods/{folder}/meta.ini
  // (MO2-compatible); there is no meta_dir_path() anymore.
  std::filesystem::path mods_dir_path() const {
    if (current_instance_root_.empty() && current_game_dir_.empty())
      return {};
    // MO2-style: mods managed from instance root (even if mods_subpath is set)
    if (!current_instance_root_.empty())
      return instance_paths_.mods;
    auto subpath =
        knowledge_ ? knowledge_->get(current_game_id_, "mods_subpath", "") : "";
    if (!subpath.empty())
      return current_game_dir_ / subpath;
    return current_game_dir_;
  }
  std::filesystem::path downloads_dir_path() const {
    if (current_instance_root_.empty())
      return {};
    return instance_paths_.downloads;
  }
  std::filesystem::path cache_dir_path() const {
    if (current_instance_root_.empty())
      return {};
    return instance_paths_.cache;
  }
  std::filesystem::path cache_thumbnails_dir_path() const {
    if (current_instance_root_.empty())
      return {};
    return instance_paths_.cache / "thumbnails";
  }
  std::filesystem::path profiles_dir_path() const {
    if (current_instance_root_.empty())
      return {};
    return instance_paths_.profiles;
  }
  std::filesystem::path overwrite_dir_path() const {
    if (current_instance_root_.empty())
      return {};
    return instance_paths_.overwrite;
  }
  // Game's My Games folder (MO2's documentsDirectory): native games resolve
  // under the host Documents dir, Proton games inside the prefix. Empty when
  // the game declares no My Games folder or no prefix / appid exists.
  std::filesystem::path game_mygames_dir() const {
    if (!platform_ || !knowledge_ || current_game_id_.empty())
      return {};
    return engine::resolve_mygames_dir(current_game_id_, *knowledge_, platform_,
                                       game_uses_windows_exe());
  }
  // True when the game only ships Windows executables (every entry in the
  // plugin's "executables" hook ends in .exe): on a non-Windows host it
  // runs under Proton. Mixed/native games (Isaac ships a .app too) run
  // natively. The saves/open-folder location depends on the launched binary,
  // which these call sites do not know - this is the documented heuristic.
  bool game_uses_windows_exe() const {
    if (!knowledge_ || current_game_id_.empty())
      return false;
    const auto csv = knowledge_->get(current_game_id_, "executables", "");
    if (csv.empty())
      return false;
    std::string entry;
    std::istringstream csv_stream(csv);
    bool any = false;
    while (std::getline(csv_stream, entry, ',')) {
      const auto first = entry.find_first_not_of(" \t");
      if (first == std::string::npos)
        continue;
      const auto last        = entry.find_last_not_of(" \t");
      const std::string name = entry.substr(first, last - first + 1);
      any                    = true;
      if (name.size() < 4)
        return false;
      std::string ext = name.substr(name.size() - 4);
      for (auto &c : ext)
        c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
      if (ext != ".exe")
        return false;
    }
    return any;
  }
  // The mod folder a row's game-visible writes (priority prefix, enable/disable
  // sentinel) must land in. content_dir_str is the row's content_dir and is
  // NOT defaulted on purpose: an external mod's real source is
  // <game_dir>/mods/<id>, and the instance folder is a stub or a backup that
  // the game never reads. A caller that forgets content_dir resolves to the
  // instance folder and the write silently no-ops or lands in the backup
  // (Workspace-8tqw) - so every call site must pass the row explicitly.
  std::filesystem::path resolve_mod_folder(const std::string &mod_id,
                                           const std::string &mods_subpath,
                                           const std::string &content_dir_str) const {
    // If the mod has an explicit content_dir (external mods: Isaac
    // game_dir/mods/), use it directly. The content_dir IS the mod folder.
    // A vanished external source must fail at its own path. Falling back
    // would mutate an unrelated instance stub or backup during queue flush.
    if (!content_dir_str.empty())
      return std::filesystem::path(content_dir_str);
    auto folder = mods_dir_path() / mod_id;
    if (std::filesystem::exists(folder))
      return folder;
    if (!mods_subpath.empty()) {
      auto fallback = current_game_dir_ / mods_subpath / mod_id;
      if (std::filesystem::exists(fallback))
        return fallback;
    }
    return folder;  // return the instance path even if it doesn't exist
  }
  // Game-native mods dir: the instance.toml "game_mods_dir" override when
  // set (Workspace-6up), else the plugin-declared "game_mods_dir" hook
  // (Workspace-otx). Empty when it equals the instance mods dir or no game
  // is loaded. Workspace-s3hn removed the mods_subpath / game_dir fallbacks
  // from resolve_game_mods_dir, so for a game with no explicit hook or
  // override this returns empty - the mod scan uses the instance mods dir
  // alone.
  std::filesystem::path current_game_mods_dir() const {
    std::filesystem::path game_mods_dir;
    if (knowledge_)
      game_mods_dir = engine::resolve_game_mods_dir(
          current_game_id_, current_game_dir_, *knowledge_,
          current_instance_.info().game_mods_dir.string());
    // Only pass as extra dir if it differs from the instance mods dir
    if (!game_mods_dir.empty() && game_mods_dir == mods_dir_path())
      game_mods_dir.clear();
    return game_mods_dir;
  }
  std::filesystem::path app_state_path() const {
    if (current_instance_root_.empty())
      return {};
    return current_instance_root_ / "config" / "app_state.dat";
  }
  // LEGACY download state. Superseded by the per-file "<archive>.meta" that
  // MO2 uses (DownloadManager::createMetaFile, downloadmanager.cpp:1771-1799)
  // and written by DownloadsController::save_download_manifest. This path is
  // read exactly once more, by load_download_manifest, to migrate its entries
  // into metas; it is deleted only after every meta has landed.
  std::filesystem::path legacy_download_manifest_path() const {
    if (current_instance_root_.empty())
      return {};
    return downloads_dir_path() / ".download_manifest.json";
  }
  QByteArray pending_geometry_;
  // Restored app state, applied once the widgets are ready
  int icon_size_ = 24;              // toolbar icon size (small/medium/large)
  QString pending_exec_selection_;  // last selected executable path, per instance

  // Konami code easter egg
  DebugWindow *debug_window_                = nullptr;
  PipelineWindow *pipeline_window_          = nullptr;
  int konami_state_                         = 0;
  static constexpr int konami_sequence_[10] = {
      Qt::Key_Up,    Qt::Key_Up,   Qt::Key_Down,  Qt::Key_Down, Qt::Key_Left,
      Qt::Key_Right, Qt::Key_Left, Qt::Key_Right, Qt::Key_B,    Qt::Key_A};

  // Pending changes queue (deferred until game exits)
  std::vector<PendingToggle> pending_changes_;
  QLabel *pending_queue_label_ = nullptr;

  // Deferred disable/enable queue for delayed_disable games (see
  // DeferredDisable above). Distinct from pending_changes_: this queue is
  // flushed at the next Run (launch_with_executable), never at game exit.
  std::vector<DeferredDisable> deferred_disable_queue_;

  // Drag-and-drop highlight for .gmmpack imports. Lazily created, shown
  // while a pack file is dragged over the window, hidden on leave/drop.
  QLabel *drop_overlay_ = nullptr;
  void route_dropped_files(const QStringList &paths);
  void set_drop_overlay_visible(bool visible);

  // Game-lock overlay
  QWidget *game_lock_overlay_       = nullptr;
  QLabel *game_lock_label_          = nullptr;
  QPushButton *unlock_button_       = nullptr;
  QPushButton *kill_button_         = nullptr;
  QCheckBox *process_tree_checkbox_ = nullptr;
  QTreeWidget *process_tree_        = nullptr;
  int64_t locked_pid_               = -1;
  // Workspace-k53a: latched true when the overlay is shown and stays true
  // through a normal game exit. Drives the game-finished saves rescan - a
  // game that never showed the overlay (silent launch, instant crash) does
  // not trigger a redundant scan.
  bool had_lock_overlay_  = false;
  bool show_process_tree_ = false;

  // Install-progress popup state. Lazily created on the first install;
  // kept across installs within the session. install_progress_show_timer_
  // defers the first show by ~300ms so a fast install never flashes the
  // dialog; active_install_progress_id_ tracks which install the dialog
  // belongs to so a new install resets it.
  ui::InstallProgressDialog *install_progress_dialog_ = nullptr;
  QTimer *install_progress_show_timer_                = nullptr;
  std::string active_install_progress_id_;
  // OutputRequired spans both Downloads installs and mod-list reinstalls.
  std::optional<std::filesystem::path> install_instance_root_;
  std::string install_game_id_;
  bool install_matches_instance() const;

  // Issue #16 controllers - the composer delegates behavior to these.
  friend class ModListController;
  friend class LaunchController;
  friend class OverwriteController;
  friend class QueueController;
  friend class SettingsController;
  friend class DownloadsController;
  friend class TabModeController;
  friend class ModActions;
  friend class ModStore;
  friend class ModContextMenu;
  friend class BackupActions;
  friend class PluginV3Backend;

  // A fresh install pipeline for the loaded instance. The argument, when set,
  // receives the stage list.
  std::function<std::unique_ptr<engine::Pipeline>(std::vector<engine::TraceStage> *)>
      make_install_pipeline_;

  // Set by the v3 backend when plugins are loaded; commits the launch's plugin
  // list through the game's GamePlugins feature, or the built-in writer.
  std::function<bool(const engine::PluginDb::LaunchOrder &, std::string &)>
      commit_game_plugins_;

  // UI Locker for disabling/enabling the interface during operations
  friend class Locker;
  std::unique_ptr<ModListController> mod_list_;
  std::unique_ptr<LaunchController> launch_;
  std::unique_ptr<OverwriteController> overwrite_;
  std::unique_ptr<QueueController> queue_;
  std::unique_ptr<SettingsController> settings_;
  std::unique_ptr<DownloadsController> downloads_;
  // Full-UI tab host (central widget) and its mode router. Created with the
  // other controllers; the Main tab is added once the console splitter
  // exists.
  std::unique_ptr<TabModeController> tab_mode_;
  // UI Locker instance for disabling/enabling the interface during operations
  std::unique_ptr<Locker> locker_;

  // System tray. Null-equivalent to "no tray on this system": the icon still
  // exists, is_available() reports false, and closeEvent then quits rather
  // than hides, so the app is never left with no way to reach it.
  SystemTrayManager *tray_ = nullptr;
  // EventBus token for the kGameFinished auto-restore. The bus outlives this
  // window, so the subscription has to be dropped in the destructor or a
  // dispatch during shutdown would call through a dangling pointer.
  uint64_t game_finished_sub_ = 0;
  bool draining_pipeline_ = false;
  bool close_confirmed_   = false;
  // Set for the duration of a deliberate shutdown (tray Quit). Keeps
  // closeEvent from treating the shutdown as a close-to-tray request, and
  // still routes it through the normal close path so the manifest, settings
  // and mod order are saved.
  bool quitting_   = false;
  bool restarting_ = false;
};

}  // namespace ui
