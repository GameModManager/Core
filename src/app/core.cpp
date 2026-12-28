#include "app/core.h"
#ifdef GMM_PLUGIN_API_V3
#include "ui/controllers/plugin_v3_backend.h"
#include "plugin_v3/host.h"
#endif

#include <QCommandLineParser>
#include <QCryptographicHash>
#include <QDialog>
#include <QFile>
#include <QFileInfo>
#include <QLockFile>
#include <QSaveFile>
#include <QUuid>
#include <QDir>
#include <QEventLoop>
#include <QFileOpenEvent>
#include <QUrl>
#include <QHBoxLayout>
#include <QIcon>
#include <QLabel>
#include <QMessageBox>
#include <QMessageLogContext>
#include <QPushButton>
#include <QStackedWidget>
#include <QThread>
#include <QStyle>
#include <QStyleFactory>
#include <QDateTime>
#include <QTimer>
#include <QTranslator>
#include <QVBoxLayout>

#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "cli/headless_launcher.h"
#include "engine/deploy/launch/executable_kind.h"
#include "engine/deploy/launch/launcher.h"
#include "engine/instance/instance.h"
#include "engine/instance/instance_utils.h"
#include "engine/instance/masterlist_fetch.h"
#include "engine/log/crash_handler.h"
#include "engine/log/logger.h"
#include "engine/game/detect/game_detector.h"
#include "engine/plugin_host/plugin_loader.h"
#include "engine/plugin_host/python_loader.h"
#include "engine/source/game_catalog.h"
#include "engine/source/loverslab/provider.h"
#include "engine/source/modpub/provider.h"
#include "engine/source/nexus/provider.h"
#include "engine/source/registry.h"
#include "engine/source/steam/provider.h"
#include "engine/source/update/mod_update_db_client.h"
#include "engine/theme/theme_manager.h"
#include "engine/source/loverslab/auth.h"
#include "engine/source/nexus/auth.h"
#include "engine/source/managed_games.h"
#include "engine/uri/router.h"
#include "platform/platform.h"
#include "ui/app/multi_process.h"
#include "ui/controllers/settings_controller.h"
#include "ui/update/update_controller.h"
#include "ui/game_selection/game_selection_widget.h"
#include "ui/controllers/settings_controller.h"
#include "ui/main_window/main_window.h"
#include "ui/nxm/nxm_ipc.h"
#include "ui/settings/instance_settings.h"
#include "ui/settings/settings.h"
#include "ui/theme/icon_manager.h"
#include "ui/theme/style_manager.h"
#include "ui/widgets/error_popup.h"
#include "ui/widgets/event_filter.h"
#include "ui/widgets/file_dialog_memory.h"
#include "ui/widgets/game_icon_cache.h"

#ifdef GMM_HAS_QTKEYCHAIN
#include "engine/keyring/qtkeychain_keyring.h"
#endif

namespace fs = std::filesystem;

namespace {

std::string data_dir() {
  return engine::safe_home_dir().string() + "/.local/share/GameModManager";
}

// Startup precedes the instance lock. Serialize attempts per library so a
// concurrent URL handler cannot mistake a live registration for a crash.
bool guarded_load(engine::PluginLoader &loader, const std::string &path,
                  const std::function<bool()> &load) {
  using Kind = engine::DiscoveryResult::Kind;
  const auto dir = QString::fromStdString(data_dir()) + "/plugin-recovery";
  const auto key = QDir::cleanPath(QString::fromStdString(path)).toUtf8();
  const auto hash = QCryptographicHash::hash(key, QCryptographicHash::Sha256).toHex();
  const auto marker = dir + "/" + QString::fromLatin1(hash) + ".pending";
  const auto lock_path = marker + ".lock";
  auto unavailable = [&] {
    loader.report({Kind::Unavailable, path,
                   "Skipped. Check write access and concurrent loads at " +
                       marker.toStdString()});
    engine::Logger::instance().warn("Plugin recovery state unavailable: " + path);
    return false;
  };
  QLockFile lock(lock_path);
  lock.setStaleLockTime(0);
  if (!QDir().mkpath(dir) || QFileInfo(dir).isSymLink() || !lock.tryLock(1000) ||
      QFileInfo(marker).isSymLink())
    return unavailable();

  const auto prefix = QByteArray("GMM plugin load v1\n") + key + "\n";
  if (QFile::exists(marker)) {
    QFile file(marker);
    if (!QFileInfo(file).isFile() || !file.open(QIODevice::ReadOnly))
      return unavailable();
    const auto saved = file.read(prefix.size() + 17);
    if (!saved.startsWith(prefix) || saved.size() != prefix.size() + 16)
      return unavailable();

    // A stale dialog must never clear a later attempt's marker.
    auto retry = [dir, marker, lock_path, saved] {
      QLockFile retry_lock(lock_path);
      retry_lock.setStaleLockTime(0);
      QFile current(marker);
      if (QFileInfo(dir).isSymLink() || !retry_lock.tryLock() ||
          QFileInfo(current).isSymLink() || !QFileInfo(current).isFile() ||
          !current.open(QIODevice::ReadOnly) || current.read(saved.size() + 1) != saved)
        return false;
      return current.remove();
    };
    loader.report({Kind::Interrupted, path,
                   "Previous load interrupted. Skipped until you choose Retry on next launch.",
                   retry});
    engine::Logger::instance().warn("Interrupted plugin skipped: " + path +
                                    ". Retry from Settings > Plugin discovery.");
    return false;
  }

  const auto attempt = prefix + QUuid::createUuid().toRfc4122();
  QSaveFile file(marker);
  if (!file.open(QIODevice::WriteOnly) || file.write(attempt) != attempt.size() ||
      !file.commit())
    return unavailable();

  // An exception can leave callbacks in several registries. Unwind startup
  // with the marker intact instead of running with partial registration.
  bool loaded = false;
  try {
    loaded = load();
  } catch (...) {
    engine::Logger::instance().error("Plugin threw during startup: " + path);
    throw;
  }
  QFile current(marker);
  if (QFileInfo(dir).isSymLink() || QFileInfo(current).isSymLink() ||
      !QFileInfo(current).isFile() || !current.open(QIODevice::ReadOnly) ||
      current.read(attempt.size() + 1) != attempt || !current.remove())
    loader.report({Kind::Unavailable, path,
                   "Could not clear recovery state. Next startup may skip this plugin."});
  return loaded;
}

void print_plugin_issues(const engine::PluginLoader &loader) {
  for (const auto &result : loader.discovery())
    if (result.kind != engine::DiscoveryResult::Kind::Loaded)
      fprintf(stderr, "%s: %s\n", result.path.c_str(), result.detail.c_str());
}

std::string log_path() {
  return data_dir() + "/gamemodmanager.log";
}

void qt_message_filter(QtMsgType type, const QMessageLogContext &ctx,
                       const QString &msg) {
  // Suppress noisy Qt platform/theme messages
  if (msg.contains("grabbing the mouse") || msg.contains("This plugin supports"))
    return;
  // Forward everything else to the default handler
  fprintf(stderr, "%s\n", qPrintable(msg));
  Q_UNUSED(type);
  Q_UNUSED(ctx);
}

// Mirror of the GUI instance resolution in Application::run()
// (Workspace-jagw): which instance the coming session will load, so the
// constructor can already apply its per-instance settings. Returns empty
// when no loadable instance is known yet (first run).
fs::path resolve_startup_instance_root(const cli::ParsedArgs &args) {
  // --pick opens the selector: no instance is chosen yet, so nothing may be
  // pre-applied for one.
  if (args.pick)
    return {};
  if (args.headless) {
    if (args.instance_name.isEmpty())
      return {};
    return engine::resolve_instance_path(args.instance_name.toStdString());
  }
  std::string name;
  if (!args.instance_name.isEmpty()) {
    name = args.instance_name.toStdString();
  } else {
    name = engine::read_last_instance();
    if (name.empty() || engine::resolve_instance_path(name).empty()) {
      const auto existing = engine::scan_instances();
      name                = existing.empty() ? std::string() : existing[0];
    }
  }
  if (name.empty())
    return {};
  const fs::path root = engine::resolve_instance_path(name);
  if (root.empty() || !fs::exists(root / "instance.toml"))
    return {};
  return root;
}

// Small monitoring window used by `gmm -c --launcher`. It does not open the
// main window: the launch itself is the same HeadlessLauncher path, the popup
// only shows the PID and lets the user kill the game or hide the window while
// it keeps running.
class LauncherPopup final : public QDialog {
public:
  LauncherPopup(cli::HeadlessLauncher &launcher, const QString &title,
                QWidget *parent = nullptr)
      : QDialog(parent), launcher_(launcher) {
    setWindowTitle(QObject::tr("Game running"));
    setMinimumWidth(320);
    auto *layout = new QVBoxLayout(this);
    label_       = new QLabel(title, this);
    status_      = new QLabel(this);
    layout->addWidget(label_);
    layout->addWidget(status_);
    auto *buttons = new QHBoxLayout();
    kill_         = new QPushButton(QObject::tr("Kill game"), this);
    auto *close   = new QPushButton(QObject::tr("Close"), this);
    buttons->addWidget(kill_);
    buttons->addWidget(close);
    layout->addLayout(buttons);
    QObject::connect(kill_, &QPushButton::clicked, this, [this]() {
      kill_game();
    });
    QObject::connect(close, &QPushButton::clicked, this, [this]() {
      hide();
    });
  }

  int exec_launch() {
    if (engine::uses_launch_supervisor) {
      status_->setText(QObject::tr("Starting game…"));
      kill_->setEnabled(false);
      show();
      run_with_events([this] { started_ = launcher_.start(); });
    } else {
      started_ = launcher_.start();
      show();
    }
    if (started_.pid <= 0) {
      if (!started_.recovery.empty()) {
        QMessageBox warning(QMessageBox::Warning, QObject::tr("Game launch"),
                            QObject::tr("GMM could not confirm whether the game started."),
                            QMessageBox::Ok, this);
        warning.setTextFormat(Qt::PlainText);
        warning.setInformativeText(QString::fromStdString(started_.recovery));
        warning.exec();
      }
      return 3;
    }
    kill_->setEnabled(true);
    status_->setText(QObject::tr("PID: %1").arg(started_.pid));

    QEventLoop loop;
    QTimer timer;
    bool tracking_error = false;
    QObject::connect(&timer, &QTimer::timeout, this, [&]() {
      if (engine::uses_launch_supervisor) {
        const auto supervisor = engine::supervisor_state(started_.pid);
        const auto members = engine::session_membership(supervisor, {started_.cgroup_path});
        if (members == engine::Membership::Unknown) {
          if (!tracking_error) {
            tracking_error = true;
            status_->setText(QObject::tr("Cannot verify game exit. Changes are on hold.\n"
                                         "Close the game and all helpers manually before restarting GMM."));
            show();
          }
          return;
        }
        if (tracking_error) {
          tracking_error = false;
          status_->setText(QObject::tr("Monitoring game session"));
        }
        if (supervisor == engine::SupervisorState::Running ||
            members == engine::Membership::Populated) {
          if (supervisor == engine::SupervisorState::Signaled)
            status_->setText(QObject::tr("Launch supervisor failed. Waiting for game processes to exit."));
          return;
        }
      }
      int status = 0;
      if (cli::HeadlessLauncher::poll_for_exit(started_.pid, status)) {
        timer.stop();
        kill_->setEnabled(false);
        status_->setText(QObject::tr("Collecting game changes…"));
        if (engine::uses_launch_supervisor)
          run_with_events([this, status] { exit_code_ = launcher_.finish(started_, status); });
        else
          exit_code_ = launcher_.finish(started_, status);
        loop.quit();
      }
    });
    timer.start(500);
    loop.exec();
    return exit_code_;
  }

private:
  // Keep the popup responsive through setup and delayed capture. Join before
  // accessing the result or releasing the stack-owned launcher.
  template <typename Work>
  void run_with_events(Work work) {
    QEventLoop events;
    auto *worker = QThread::create([work] {
      try {
        work();
      } catch (const std::exception &) {
        engine::Logger::instance().error("Launcher popup operation failed.");
      }
    });
    QObject::connect(worker, &QThread::finished, &events, &QEventLoop::quit);
    worker->start();
    events.exec();
    worker->wait();
    delete worker;
  }

  void kill_game() {
    if (started_.pid <= 0)
      return;
    const auto error = engine::request_launch_stop(started_.pid, {started_.cgroup_path});
    if (!error.empty()) {
      status_->setText(QString::fromStdString(error));
      return;
    }
    status_->setText(QObject::tr("PID: %1 (stopping)").arg(started_.pid));
  }

  cli::HeadlessLauncher &launcher_;
  cli::HeadlessLauncher::StartedLaunch started_;
  QPushButton *kill_ = nullptr;
  QLabel *label_  = nullptr;
  QLabel *status_ = nullptr;
  int exit_code_  = 3;
};

}  // namespace

namespace Core {

// LaunchServices delivers scheme opens to QApplication, including on an
// already running bundle. Keep nested modl query values percent-encoded.
static void deliver_link(ui::MainWindow &window, const QString &url) {
  const auto raw = url.toStdString();
  if (url.startsWith("modl://"))
    window.handle_modl_download(engine::Uri::Router::parse_modl(raw));
  else
    window.handle_nxm_download(engine::Uri::Router::parse(raw));
}

bool Application::DesktopApplication::event(QEvent *event) {
  if (event->type() != QEvent::FileOpen)
    return QApplication::event(event);
  const auto url = static_cast<QFileOpenEvent *>(event)->url();
  if (!url.isValid() || (url.scheme() != "nxm" && url.scheme() != "gmm" &&
                         url.scheme() != "modl"))
    return QApplication::event(event);

  QString link = url.toString(QUrl::FullyEncoded);
  const auto prefix = QStringLiteral("gmm://nexus/");
  if (link.startsWith(prefix))
    link.replace(0, prefix.size(), "nxm://");
  const auto raw = link.toStdString();
  if (url.scheme() == "modl" ? !engine::Uri::Router::parse_modl(raw).valid()
                             : !engine::Uri::Router::parse(raw).valid())
    return true;

  if (links.contains(link))
    return true;
  links.append(link);
  if (target_ && links.size() == 1) {
    // Defer modal download UI until the native open event has returned.
    QTimer::singleShot(0, target_.data(), [this] {
      target_->restore_window();
      drain_links();
    });
  }
  return true;
}

void Application::DesktopApplication::attach(ui::MainWindow &window) {
  target_ = &window;
  drain_links();
}

void Application::DesktopApplication::drain_links() {
  // Keep the current link queued while a handler runs a nested event loop.
  while (target_ && !links.isEmpty()) {
    const auto link = links.first();
    deliver_link(*target_, link);
    links.removeFirst();
  }
}

Application::Application(int &argc, char **argv)
    : app_(argc, argv), command_line_(argc, argv) {
  pending_url_ = ui::SettingsController::take_restart_download();
  // Install the cross-platform crash handler as early as possible, before any
  // UI or engine setup, so crashes during startup are captured too.
  engine::install_crash_handler();
  engine::CrashHandler::prune_old_dumps(Settings::instance().max_core_dumps());

  // One application-wide guard, before anything builds a widget: the wheel must
  // never change a closed dropdown's selection anywhere in the app. Installed
  // per combo this misses every combo that is not one of the two it was written
  // for, including every combo added later.
  ui::install_combo_wheel_guard(&app_);

  // MO2 MainWindow's constructor (mainwindow.cpp:249-257) turns five UI
  // effects off before it builds anything, because the desktop's "fade or
  // slide menus into view" setting makes menu, combo and tooltip transitions
  // feel like the window is lagging. Those effects are the same on every
  // platform here, and the app is built around immediate menus, so they are
  // off by default rather than left to the desktop.
  QApplication::setEffectEnabled(Qt::UI_FadeMenu, false);
  QApplication::setEffectEnabled(Qt::UI_AnimateMenu, false);
  QApplication::setEffectEnabled(Qt::UI_AnimateCombo, false);
  QApplication::setEffectEnabled(Qt::UI_AnimateTooltip, false);
  QApplication::setEffectEnabled(Qt::UI_FadeTooltip, false);

  app_.setApplicationName("GameModManager");
  app_.setApplicationVersion(VERSION);

  // Store secrets in the OS keyring (QtKeychain: Secret Service / KWallet)
  // when available, falling back to insecure file storage with a warning
  // otherwise. Must run on the main thread - do it now, before any download
  // worker can touch the key.
#ifdef GMM_HAS_QTKEYCHAIN
  engine::Source::Nexus::Auth::instance().set_keyring(
      std::make_unique<engine::QtKeychainKeyring>());
  engine::Source::LoversLab::Auth::instance().set_keyring(
      std::make_unique<engine::QtKeychainKeyring>());
#endif

  // Load translations. The language comes from settings ("language", a
  // language-COUNTRY tag like "en_US" or "de_DE"); English is the source
  // language and ships as a no-op translation, so every .qm lives at
  // :/i18n/<language_COUNTRY>.qm (named after the .ts, e.g. en_US.qm).
  QTranslator translator;
  const QString language = Settings::instance().language();
  if (translator.load(":/i18n/" + language + ".qm"))
    app_.installTranslator(&translator);

  // Last-used directory per named file dialog (MO2 FileDialogMemory::restore,
  // mainwindow.cpp:478). Read before any widget opens a dialog.
  ui::FileDialogMemory::restore();

  // Suppress noisy Qt platform/theme messages (e.g. "grabbing the mouse" on
  // Wayland)
  qInstallMessageHandler(qt_message_filter);

  // Parse command line
  if (!command_line_.parse())
    return;  // --help was printed

  // Report a failed log open without blocking unattended commands on a dialog.
  const auto &args = command_line_.args();
  if (!engine::Logger::instance().set_log_file(log_path())) {
    const QString warning =
        QObject::tr("Failed to open the log file %1. The user account probably "
                    "lacks permission. Logging is off until restart.")
            .arg(QString::fromStdString(log_path()));
    if (args.list_games || (args.cli && !args.launcher))
      fprintf(stderr, "GameModManager: %s\n", qPrintable(warning));
    else
      ui::critical_on_top(warning);
  }
  engine::Logger::instance().info("GameModManager v" + std::string(VERSION) +
                                  " started");

  // Platform services (Steam/Proton discovery, prefix resolution, user dirs).
  platform_ = engine::make_platform();

  // Apply app settings that affect startup behavior.
  auto &settings              = Settings::instance();
  const QString instances_dir = settings.instances_dir();
  if (!instances_dir.isEmpty())
    engine::set_instances_dir_override(instances_dir.toStdString());
  // Resolve the coming session's instance now so theme/icons/disabled
  // plugins below use its effective (per-instance with global fallback)
  // settings (Workspace-jagw).
  startup_instance_root_  = resolve_startup_instance_root(args);
  const QString log_level = settings.log_level();
  if (log_level == "debug")
    engine::Logger::instance().set_level(engine::LogLevel::Debug);
  else if (log_level == "warn")
    engine::Logger::instance().set_level(engine::LogLevel::Warn);
  else if (log_level == "error")
    engine::Logger::instance().set_level(engine::LogLevel::Error);
  // "info" is the default.

  // Initialize theme system - default uses palette() so desktop colors apply.
  // Capture the native (platform) style name in canonical QStyleFactory
  // casing before any user-selected style is applied.
  native_style_name_ = app_.style()->objectName();
  for (const auto &key : QStyleFactory::keys()) {
    if (key.compare(native_style_name_, Qt::CaseInsensitive) == 0) {
      native_style_name_ = key;
      break;
    }
  }
  theme_manager_ = std::make_unique<engine::ThemeManager>();
  theme_manager_->discover_themes(QApplication::applicationDirPath().toStdString());
  style_manager_ = std::make_unique<engine::StyleManager>(*theme_manager_);
  apply_effective_appearance(startup_instance_root_);

  // Central icon resolution (icon packs), using the effective per-instance
  // icon pack / theme. Set up before the window icon so the app icon itself
  // resolves through the pack chain.
  {
    auto &icon_mgr = engine::IconManager::instance();
    icon_mgr.set_platform(platform_.get());
    icon_mgr.discover_packs(QCoreApplication::applicationDirPath().toStdString());
    icon_mgr.set_mode(ui::effective_icon_pack(startup_instance_root_).toStdString());
    icon_mgr.set_current_theme(
        ui::effective_theme(startup_instance_root_).toStdString());
  }

  // App window icon: the PNG (the SVG renderer mis-renders on some setups).
  app_.setWindowIcon(engine::IconManager::instance().resolve_icon("gmm-logo"));

  // Compute pending URL from parsed args. Mutual exclusion: at most one
  // --handle-* flag per invocation. A combination (--handle-nxm ... --handle-
  // modl ...) silently dropping the second URL is the kind of footgun the
  // user notices three days later. Set the early-exit flag here and let
  // run() handle the actual return code (constructors can't return values).
  const int handle_count = (args.handle_nxm ? 1 : 0) + (args.handle_gmm ? 1 : 0) +
                           (args.handle_modl ? 1 : 0);
  if (handle_count > 1) {
    engine::Logger::instance().error(
        "Cannot combine multiple --handle-* flags; pass exactly one.");
    fprintf(stderr, "GameModManager: cannot combine --handle-nxm/--handle-gmm/"
                    "--handle-modl. Pass exactly one.\n");
    early_exit_      = true;
    early_exit_code_ = 1;
    return;
  }
  if (args.handle_nxm) {
    pending_url_ = args.nxm_url.toStdString();
  } else if (args.handle_gmm) {
    std::string raw                     = args.gmm_url.toStdString();
    static const std::string gmm_prefix = "gmm://nexus/";
    if (raw.compare(0, gmm_prefix.size(), gmm_prefix) == 0) {
      pending_url_ = "nxm://" + raw.substr(gmm_prefix.size());
    } else {
      engine::Logger::instance().warn("Unknown gmm:// scheme");
    }
  } else if (args.handle_modl) {
    pending_url_ = args.modl_url.toStdString();
  }

  // Ensure data directories exist
  std::error_code ec;
  const auto workshop_dir = engine::configured_data_dir();
  if (workshop_dir != fs::path(data_dir()))
    fs::create_directories(fs::path(data_dir()), ec);
  fs::create_directories(workshop_dir, ec);
  if (ec)
    engine::Logger::instance().error("Cannot create Workshop data directory: " +
                                     ec.message());
  fs::create_directories(engine::default_instances_dir(), ec);

  // Load plugins - needed for both headless and GUI modes. The disabled
  // set is the effective per-instance list (Workspace-jagw).
  plugin_loader_ = std::make_unique<engine::PluginLoader>();
  std::vector<std::string> disabled;
  for (const auto &name : ui::effective_disabled_plugins(startup_instance_root_))
    disabled.push_back(name.toStdString());
  plugin_loader_->set_disabled_plugins(disabled);

  auto app_dir            = QApplication::applicationDirPath();
  QStringList plugin_dirs = {
      app_dir + "/plugins",
      app_dir + "/../plugins",
  };
#ifdef GMM_PLUGIN_API_V3
  v3_backend_ = std::make_unique<ui::PluginV3Backend>();
  v3_host_    = std::make_unique<plugin_v3::Host>(*v3_backend_);
  plugin_loader_->set_foreign_loader(
      [this](engine::PluginLoader &loader, const std::string &path) {
        return v3_host_->load(loader, path);
      });
#endif
  plugin_loader_->set_load_guard([this](const std::string &path, const auto &load) {
    return guarded_load(*plugin_loader_, path, load);
  });
  try {
    for (const auto &dir : plugin_dirs) {
      if (QDir(dir).exists() && !plugin_loader_->load_directory(dir.toStdString()))
        engine::Logger::instance().warn("No plugins loaded from " + dir.toStdString());
    }
  } catch (...) {
    engine::Logger::instance().error("Plugin discovery interrupted. Restart GameModManager.");
    fprintf(stderr, "Plugin discovery interrupted. Restart GameModManager.\n");
    early_exit_ = true;
    early_exit_code_ = 1;
    return;
  }
  if (plugin_loader_->discovery().empty())
    plugin_loader_->report({engine::DiscoveryResult::Kind::Unavailable,
                            plugin_dirs.join(", ").toStdString(),
                            "No plugins found. Check the installation directories."});

  // Prefetch masterlists for all registered games on a background thread so
  // startup never blocks on the network. This runs after plugin loading so
  // the masterlist_url hooks are registered. Consumers read through
  // read_cached_masterlist(), which returns empty until the fetch lands - a
  // missing cache is always "not yet available", never an error. The thread
  // is detached: it only touches the cache files and the thread-safe logger,
  // so outliving the Application during shutdown is harmless (worst case a
  // cache file finishes writing after exit).
  //
  // --list-games is a pure query: it must answer offline, so it never
  // reaches the network on the way out.
  if (!args.list_games) {
    std::vector<std::pair<std::string, std::string>> pending;
    for (const auto &game_id : plugin_loader_->knowledge().registered_games()) {
      std::string url =
          engine::masterlist_url_for(plugin_loader_->knowledge(), game_id);
      if (!url.empty())
        pending.emplace_back(game_id, std::move(url));
    }
    std::thread([pending = std::move(pending)] {
      for (const auto &[game_id, url] : pending) {
        std::string error;
        if (!engine::ensure_masterlist_cached(game_id, url, error)) {
          engine::Logger::instance().warn("Masterlist fetch failed for " + game_id +
                                          ": " + error);
        } else {
          engine::Logger::instance().debug("Masterlist cached for " + game_id);
        }
      }
    }).detach();
  }
}

#ifdef GMM_PLUGIN_API_V3
void Application::attach_plugins(ui::MainWindow &window) {
  v3_backend_->attach(&window, v3_host_.get());
}

void Application::plugins_ui_ready(ui::MainWindow &window) {
  v3_host_->userInterfaceInitialized(&window);
}
#endif

Application::~Application() {
  // run() has destroyed the windows and joined their workers. Drop loader
  // callbacks before releasing Python providers on the startup thread.
  plugin_loader_.reset();
  engine::python_shutdown();
  ui::FileDialogMemory::save();
  engine::CrashHandler::uninstall();
}

void Application::apply_effective_appearance(
    const std::filesystem::path &instance_root) {
  const QString qt_style   = ui::effective_style(instance_root);
  const QString theme_name = ui::effective_theme(instance_root);
  if (!qt_style.isEmpty()) {
    if (QStyle *st = QStyleFactory::create(qt_style)) {
      app_.setStyle(st);
      engine::Logger::instance().info("Applied Qt style: " + qt_style.toStdString());
      return;
    }
    engine::Logger::instance().warn("Unknown Qt style: " + qt_style.toStdString());
  }
  if (style_manager_)
    style_manager_->apply_theme(theme_name.toStdString());
}

int Application::run() {
  // If --help was printed during construction, exit early
  if (command_line_.should_exit())
    return command_line_.exit_code();
  // If the constructor rejected conflicting --handle-* flags, exit early
  // with the recorded code (the QApplication ctor is not allowed to
  // return a value itself).
  if (early_exit_)
    return early_exit_code_;

  auto args = command_line_.args();

  // Both the standalone pack wizard and MainWindow can start download workers.
  // Finish registration before either UI (or the CLI catalog) sees the registry.
  auto &registry = engine::Source::Registry::instance();
  registry.register_provider(std::make_unique<engine::Source::Nexus::Provider>());
  registry.register_provider(std::make_unique<engine::Source::LoversLab::Provider>());
  registry.register_provider(std::make_unique<engine::Source::ModPub::Provider>());
  registry.register_provider(std::make_unique<engine::Source::Steam::Provider>(
      engine::workshop_cache_path(),
      Settings::instance().workshop_rate_limit_per_hour()));
  engine::update::ModUpdateDbClient::instance().configure_games(
      plugin_loader_->knowledge());

  // --list-games: a pure query. Answer from what is already loaded and exit,
  // before the single-instance guard, before instance scanning and before any
  // URL handling - nothing below it can add a game the catalog cannot see.
  if (args.list_games) {
    engine::ManagedGames managed_games(fs::path(data_dir()) / "managed_games.json");
    managed_games.load();
    fprintf(stdout, "%s\n",
            engine::build_supported_games(*plugin_loader_, managed_games, registry)
                .dump(2)
                .c_str());
    return 0;
  }

  // --logs (MO2 CommandLine::runEarly): duplicate the log stream to stdout.
  // Applied before the guard so a second instance's "another instance running"
  // line is visible too.
  if (args.logs)
    engine::Logger::instance().enable_console();

  // Drain launch events before a second process can take the focus-only
  // exit. Route the first link through the same instance selection as argv.
  if (!args.headless && !args.cli) {
    app_.processEvents();
    if (!pending_url_.empty()) {
      app_.links.removeAll(QUrl(QString::fromStdString(pending_url_))
                               .toString(QUrl::FullyEncoded));
    } else if (!app_.links.isEmpty()) {
      const auto first = app_.links.takeFirst();
      pending_url_ = first.toStdString();
      args.handle_modl = first.startsWith("modl://");
      args.handle_nxm = !args.handle_modl;
    }
  }

  auto forward_remaining = [this] {
    while (!app_.links.isEmpty()) {
      if (!engine::send_url_to_running_instance(app_.links.takeFirst()))
        return 1;
    }
    return 0;
  };

  // -- Single-instance fast path (plain GUI launch only) ------------------
  // Probe the singleton lock BEFORE instance scanning / URL handling so a
  // second plain launch exits in milliseconds via requestFocus(). Headless
  // mode skips the guard entirely, --multiple skips it deliberately, and
  // --handle-* launches skip it here:
  // they must forward the URL to the running instance first and only fall
  // through to the guard below when no instance is listening.
  engine::MultiProcess instance_guard;
  const bool needs_url_forwarding =
      args.handle_nxm || args.handle_gmm || args.handle_modl;
  if (!args.headless && !args.multiple && !needs_url_forwarding) {
    // A relaunch (instance switch) races the parent's teardown: the parent
    // still holds the lock while it exits, so a plain probe loses, the child
    // requests focus and exits, and the switch lands nowhere. When --instance
    // names a target, this process IS the switch - wait for the parent's lock
    // instead of treating it as a second plain launch. The wait is bounded:
    // a parent that never releases within it (hung teardown) still falls
    // through to the focus request below.
    const bool relaunched = !args.instance_name.isEmpty();
    if (!instance_guard.tryAcquire(relaunched ? 10000 : 0)) {
      if (instance_guard.hasLockError())
        return 1;
      instance_guard.requestFocus();
      engine::Logger::instance().info("Another instance running - requesting focus");
      return 0;
    }
  }

  // -- Headless launch mode ---------------------------------------------
  if (args.cli) {
    // --launch/--cli and --handle-* are mutually exclusive: the launcher path
    // never initiates a download, so silently dropping the URL would be
    // a footgun. Reject the combination up front.
    if (args.handle_nxm || args.handle_gmm || args.handle_modl) {
      engine::Logger::instance().error(
          "--launch cannot be combined with --handle-nxm/--handle-gmm/"
          "--handle-modl.");
      fprintf(stderr, "GameModManager: --launch is for game launch only. Drop the "
                      "--handle-* flag and try again.\n");
      return 1;
    }
    engine::Logger::instance().debug("GameModManager - headless launch");

    std::string instance_str = args.instance_name.toStdString();
    fs::path instance_root   = engine::resolve_instance_path(instance_str);
    if (instance_root.empty()) {
      engine::Logger::instance().error(
          "Instance not found: " + (instance_str.empty() ? "(none)" : instance_str));
      fprintf(stderr, "GameModManager: instance not found. Use --instance <path>.\n");
      return 1;
    }

    engine::Instance inst = engine::Instance::installed(
        instance_root.filename().string(), instance_root.parent_path());
    if (!inst.read_toml()) {
      engine::Logger::instance().error("Failed to read instance.toml at " +
                                       instance_root.string());
      return 1;
    }
    if (inst.info().game_dir.empty()) {
      engine::Logger::instance().error("game_dir not set in instance.toml for " +
                                       instance_root.string());
      return 1;
    }
    if (!fs::exists(inst.info().game_dir)) {
      engine::Logger::instance().error("game_dir does not exist: " +
                                       inst.info().game_dir.string());
      return 1;
    }

    std::string exe_rel = args.exe_path.toStdString();
    if (exe_rel.empty()) {
      engine::Logger::instance().error("No executable specified. Use --exe <path>.");
      return 1;
    }
    // Resolve against the canonical game dir spelling
    std::error_code ce;
    auto canon_game = fs::weakly_canonical(inst.info().game_dir, ce);
    auto exec_path =
        (ce || canon_game.empty() ? inst.info().game_dir : canon_game) / exe_rel;

    const bool is_windows_exe = engine::is_windows_executable(exec_path);

    cli::HeadlessLauncher::Config cfg;
    cfg.force_core_files = Settings::instance().force_enable_core_files();
    cfg.executable     = exec_path;
    cfg.game_dir       = inst.info().game_dir;
    cfg.instance_root  = inst.info().root;
    cfg.steam_appid =
        engine::instance_steam_appid(inst.info(), &plugin_loader_->knowledge());
    cfg.is_windows_exe = is_windows_exe;
    cfg.knowledge      = &plugin_loader_->knowledge();
    cfg.game_id        = inst.info().game_id;
    cfg.profile        = args.profile_name.toStdString();

    // Headless launch overrides (--args/--env/--cwd): explicit flags ride on
    // the Config and win over the instance.toml executables entry per field
    // (see cli::build_launch_request).
    if (args.has_launch_args) {
      auto parsed = engine::parse_launch_arguments(args.launch_args.toStdString());
      if (!parsed.error.empty()) {
        engine::Logger::instance().error("Invalid --args: " + parsed.error);
        return 1;
      }
      cfg.args     = std::move(parsed.values);
      cfg.args_set = true;
    }
    if (args.has_launch_env) {
      for (const auto &entry : args.launch_env)
        cfg.environment.push_back(entry.toStdString());
      // Fail fast on typos: malformed entries warn here instead of riding
      // verbatim into the launch and dropping only at spawn time.
      cfg.environment     = cli::filter_valid_env_entries(cfg.environment);
      cfg.environment_set = true;
    }
    if (args.has_launch_cwd) {
      cfg.cwd     = args.launch_cwd.toStdString();
      cfg.cwd_set = true;
    }

    cli::HeadlessLauncher launcher(cfg, platform_.get());
    int exit_code = 0;
    if (args.launcher) {
      LauncherPopup popup(launcher,
                          QString::fromStdString(exec_path.filename().string()));
      exit_code = popup.exec_launch();
    } else {
      exit_code = launcher.run();
    }
    engine::Logger::instance().debug("Headless: exit code " +
                                     std::to_string(exit_code));
    return exit_code;
  }

  // Load the managed games registry (which games we handle nxm:// for)
  engine::ManagedGames managed_games(fs::path(data_dir()) / "managed_games.json");
  managed_games.load();

  // Check for existing instances
  auto existing_instances = engine::scan_instances();

  // Mutable instance name - may be set by NXM/GMM URL handling below
  QString instance_name = args.instance_name;

  // -- Download URL handling: try IPC to running instance first --
  if (args.handle_nxm || args.handle_gmm) {
    auto link = engine::Uri::Router::parse(pending_url_);
    if (!link.valid()) {
      engine::Logger::instance().error("Invalid Nexus download URL");
      return 1;
    }

    // Resolve the game BEFORE forwarding via IPC. A bogus nexus_domain
    // (no plugin matches) should not be silently sent to the running
    // instance and trigger a "no game supports this" dialog in the wrong
    // process.
    std::string matched_game_id;
    for (const auto &p : plugin_loader_->plugins()) {
      if (p.nexus_domain == link.nexus_domain) {
        matched_game_id = p.game_id;
        break;
      }
    }

    if (matched_game_id.empty()) {
      engine::Logger::instance().error("No game plugin supports Nexus domain: " +
                                       link.nexus_domain);
      fprintf(stderr, "GameModManager: no game supports Nexus domain '%s'\n",
              link.nexus_domain.c_str());
      print_plugin_issues(*plugin_loader_);
      return 1;
    }

    // Try to send to a running GMM instance via local socket
    if (engine::send_url_to_running_instance(QString::fromStdString(pending_url_))) {
      engine::Logger::instance().info("Download URL forwarded to running instance");
      return forward_remaining();
    }

    // Find an existing instance for this game
    std::string target_instance;
    for (const auto &inst_name : existing_instances) {
      auto inst = engine::Instance::from_root(engine::resolve_instance_path(inst_name));
      if (inst.read_toml() && inst.info().game_id == matched_game_id) {
        target_instance = inst_name;
        break;
      }
    }

    // With no matching instance, let the window offer creation. Do not
    // silently create an instance just because a browser sent a link.
    if (!target_instance.empty())
      instance_name = QString::fromStdString(target_instance);
  } else if (args.handle_modl) {
    // modl:// mirrors the nxm path with one key difference: the host is a MO2
    // GameShortName (not a Nexus domain) and "other" means "last instance".
    auto link = engine::Uri::Router::parse_modl(pending_url_);
    if (!link.valid()) {
      engine::Logger::instance().error("Invalid modl:// URL");
      return 1;
    }

    // Resolve the game BEFORE forwarding via IPC. A bogus host (no plugin
    // matches) should not be silently sent to the running instance and
    // trigger a "no game supports this" dialog in the wrong process.
    // "other" is the catch-all and always passes this check.
    std::string matched_game_id;
    if (link.game_id != "other") {
      for (const auto &p : plugin_loader_->plugins()) {
        if (p.game_id == link.game_id) {
          matched_game_id = p.game_id;
          break;
        }
      }
      if (matched_game_id.empty()) {
        engine::Logger::instance().error("No game plugin supports modl host: " +
                                         link.game_id);
        fprintf(stderr, "GameModManager: no game supports modl host '%s'\n",
                link.game_id.c_str());
        print_plugin_issues(*plugin_loader_);
        return 1;
      }
    }

    if (engine::send_url_to_running_instance(QString::fromStdString(pending_url_))) {
      engine::Logger::instance().info("modl:// URL forwarded to running instance");
      return forward_remaining();
    }

    // "other" -> last instance; otherwise find an instance for the matched
    // game.
    std::string target_instance;
    if (link.game_id == "other") {
      target_instance = engine::read_last_instance();
    } else {
      for (const auto &inst_name : existing_instances) {
        auto inst =
            engine::Instance::from_root(engine::resolve_instance_path(inst_name));
        if (inst.read_toml() && inst.info().game_id == matched_game_id) {
          target_instance = inst_name;
          break;
        }
      }
    }

    if (target_instance.empty() ||
        engine::resolve_instance_path(target_instance).empty()) {
      engine::Logger::instance().error(
          "No instance available for modl:// link "
          "(open GameModManager and create an instance first)");
      fprintf(stderr, "GameModManager: no instance available for modl:// link. "
                      "Open GameModManager and create an instance first.\n");
      return 1;
    }

    instance_name = QString::fromStdString(target_instance);
    engine::Logger::instance().debug(
        "modl:// URL: resolved to instance " + target_instance +
        (matched_game_id.empty() ? " (other)" : " (game=" + matched_game_id + ")"));
  }

  // -- Single-instance guard (GUI mode only, not headless) ----------------
  // Plain launches already hold the lock via the fast path above (a second
  // tryAcquire() is a no-op once locked). URL launches acquire it here,
  // after forwarding was attempted and no running instance took the URL.
  if (!instance_guard.tryAcquire(0)) {
    if (instance_guard.hasLockError())
      return 1;
    // The other instance takes the lock early but only starts listening for
    // URLs once its main window is built (seconds on a cold start). A link
    // that arrives in that window used to be dropped silently with exit 0, so
    // keep retrying the hand-off for a bounded time before giving up.
    if (!pending_url_.empty()) {
      const QString url = QString::fromStdString(pending_url_);
      for (int attempt = 0; attempt < 120; ++attempt) {  // 120 x 250 ms = 30 s
        if (engine::send_url_to_running_instance(url)) {
          engine::Logger::instance().info(
              "Download URL forwarded to running instance (after " +
              std::to_string(attempt) + " retries)");
          return forward_remaining();
        }
        QThread::msleep(250);
      }
      engine::Logger::instance().error(
          "Another instance holds the lock but never accepted the URL");
      fprintf(stderr, "GameModManager: running instance did not accept the link\n");
      return 1;
    }
    instance_guard.requestFocus();
    engine::Logger::instance().info("Another instance running - requesting focus");
    return 0;
  }

  // Game icons (instance switcher / game selector) resolve their declared
  // URLs from game knowledge - point the shared icon cache at the loaded
  // plugins' store.
  ui::GameIconCache::set_knowledge(&plugin_loader_->knowledge());

  for (const auto &result : plugin_loader_->discovery()) {
    if (result.kind == engine::DiscoveryResult::Kind::Interrupted) {
      ui::show_plugin_discovery(nullptr, *plugin_loader_);
      break;
    }
  }

  // Determine if we need the game selection screen
  // Nexus links already have an instance chooser, including collection
  // consent. Running first-run creation ahead of it would defeat Cancel.
  const bool first_run = existing_instances.empty() && instance_name.isEmpty();
  const bool show_selection = first_run && pending_url_.empty();

  if (show_selection) {
    // -- First-run: show game selection screen --
    engine::Logger::instance().info("No instances found - showing game selection");

    // Detect installed games via Steam VDF
    std::vector<engine::DetectedGame> installed_games;
    {
      std::vector<std::pair<uint32_t, std::pair<std::string, std::string>>> game_specs;
      for (const auto &plugin : plugin_loader_->game_plugins()) {
        if (plugin.steam_appid > 0) {
          game_specs.push_back(
              {plugin.steam_appid, {plugin.game_id, plugin.game_display_name}});
        }
      }
      if (!game_specs.empty()) {
        installed_games = engine::GameDetector::detect_steam_games_multi(game_specs);
      }
    }

    // Build installed games list
    std::vector<ui::GameEntry> installed_entries;
    for (const auto &g : installed_games) {
      ui::GameEntry e;
      e.game_id      = g.game_id;
      e.display_name = g.name;
      e.steam_appid  = g.steam_appid;
      e.installed    = true;
      e.install_path = g.install_path;
      installed_entries.push_back(e);
    }

    // Build available games list (all registered but not detected)
    std::vector<ui::GameEntry> available_entries;
    for (const auto &plugin : plugin_loader_->game_plugins()) {
      bool found = false;
      for (const auto &g : installed_games) {
        if (g.game_id == plugin.game_id) {
          found = true;
          break;
        }
      }
      if (!found) {
        ui::GameEntry e;
        e.game_id      = plugin.game_id;
        e.display_name = plugin.game_display_name;
        e.steam_appid  = plugin.steam_appid;
        e.installed    = false;
        available_entries.push_back(e);
      }
    }

    // Show game selection, then MainWindow on game selected
    QStackedWidget stack;
    auto *selection = new ui::GameSelectionWidget();
    selection->set_games(installed_entries, available_entries);
    ui::add_discovery_guidance(selection, plugin_loader_.get());

    ui::MainWindow *main_window = nullptr;

    QObject::connect(
        selection, &ui::GameSelectionWidget::game_selected,
        [&](const ui::GameEntry &entry) {
          engine::Logger::instance().info("Game selected: " + entry.game_id);

          const std::string inst_name = ui::prompt_instance_name(
              &stack, QString::fromStdString(entry.display_name));
          if (inst_name.empty())
            return;

          // Find the full DetectedGame for this entry
          engine::DetectedGame detected;
          bool is_detected = false;
          for (const auto &g : installed_games) {
            if (g.game_id == entry.game_id) {
              detected    = g;
              is_detected = true;
              break;
            }
          }

          if (!is_detected) {
            detected.game_id     = entry.game_id;
            detected.name        = entry.display_name;
            detected.steam_appid = entry.steam_appid;
          }

          // Create the instance
          auto new_inst = engine::create_instance_for_game(
              detected, engine::default_instances_dir(), inst_name);
          if (new_inst.info().game_id.empty())
            return;
          engine::write_last_instance(new_inst.info().root.filename().string());
          Settings::instance().ensure_modlist_column_defaults(
              QString::fromStdString(new_inst.info().root.filename().string()));

          // Transition to MainWindow
          main_window = new ui::MainWindow();
          main_window->set_game_knowledge(&plugin_loader_->knowledge());
          main_window->set_plugin_loader(plugin_loader_.get());
          main_window->set_managed_games(&managed_games);
          main_window->set_style_manager(style_manager_.get());
          main_window->set_platform(platform_.get());
          main_window->set_native_style_name(native_style_name_);
          attach_plugins(*main_window);

          // Forward focus requests from other instances to this window.
          // restore_window() also unhides, so relaunching GMM while it sits in
          // the tray brings the window back instead of doing nothing to a
          // hidden one.
          QObject::connect(&instance_guard, &engine::MultiProcess::focusRequested,
                           main_window, [main_window]() {
                             main_window->restore_window();
                           });

          main_window->set_game_info(detected.game_id, detected.name, "Default",
                                     detected.install_path, new_inst.info().root);
          main_window->show();
          main_window->apply_initial_geometry();
          plugins_ui_ready(*main_window);
          stack.hide();

          app_.attach(*main_window);
        });

    stack.addWidget(selection);
    stack.setCurrentWidget(selection);
    stack.resize(900, 600);
    stack.setWindowTitle(
        QCoreApplication::translate("main", "GameModManager - Select a Game"));
    stack.show();

    int rc = app_.exec();

    engine::Logger::instance().info("GameModManager shutting down");
    delete main_window;
    return rc;
  }

  // Check both cold launches and restart handoffs before writing the last
  // instance or prompting for registration. Direct transfers use modl.
  if (!pending_url_.empty() && !args.handle_modl) {
    const auto link = engine::Uri::Router::parse(pending_url_);
    if (link.expire && link.expire <= QDateTime::currentSecsSinceEpoch()) {
      engine::Logger::instance().warn("Nexus link expired before startup");
      return 1;
    }
  }

  // Normal startup, or a Nexus request that may create the first instance.
  ui::MainWindow window;
  window.set_game_knowledge(&plugin_loader_->knowledge());
  window.set_plugin_loader(plugin_loader_.get());
  window.set_managed_games(&managed_games);
  window.set_style_manager(style_manager_.get());
  window.set_platform(platform_.get());
  window.set_native_style_name(native_style_name_);
  attach_plugins(window);

  // Forward focus requests from other instances to this window. restore_window()
  // also unhides, so relaunching GMM while it sits in the tray brings the
  // window back instead of doing nothing to a hidden one.
  QObject::connect(&instance_guard, &engine::MultiProcess::focusRequested, &window,
                   [&window]() {
                     window.restore_window();
                   });

  // A collection chooses its own destination. Even loading the default
  // instance can migrate files and prompt for registration before consent.
  if (!pending_url_.empty() && !args.handle_modl) {
    const auto link = engine::Uri::Router::parse(pending_url_);
    if (link.is_collection) {
      pending_url_.clear();
      window.handle_nxm_download(link);
      app_.attach(window);
      // Append runs its wizard against the chosen instance directly. Only
      // creation (or another incoming request) may have activated a game.
      if (window.current_game_id().empty())
        return 0;
      window.show();
      plugins_ui_ready(window);
      window.apply_initial_geometry();
      return app_.exec();
    }
  }

  // Resolve which instance to load
  std::string active_instance;
  if (!instance_name.isEmpty()) {
    active_instance = instance_name.toStdString();
  } else if (!first_run) {
    active_instance = engine::read_last_instance();
    if (active_instance.empty() ||
        engine::resolve_instance_path(active_instance).empty()) {
      if (!existing_instances.empty()) {
        active_instance = existing_instances[0];
      }
    }
  }

  // Per-instance settings reconciliation (Workspace-jagw): the constructor
  // applied startup_instance_root_'s effective settings, but --handle-*
  // flows (or a changed last-instance) may have resolved a different
  // target. Theme/style/icons re-apply live; a different disabled-plugins
  // set cannot hot-swap (plugins are already loaded), so restart into the
  // target instance instead.
  if (!active_instance.empty()) {
    const fs::path active_root = engine::resolve_instance_path(active_instance);
    if (active_root != startup_instance_root_ &&
        fs::exists(active_root / "instance.toml")) {
      if (ui::effective_disabled_plugins(startup_instance_root_) !=
          ui::effective_disabled_plugins(active_root)) {
        engine::Logger::instance().info("Per-instance plugins differ for " +
                                        active_instance + " - restarting to apply");
        engine::write_last_instance(active_instance);
        if (!pending_url_.empty() && !args.handle_modl) {
          if (!ui::SettingsController::restart_for_download(
                  QString::fromStdString(active_instance), pending_url_)) {
            engine::Logger::instance().error("Failed to transfer the Nexus link");
            return 1;
          }
        } else {
          QStringList restart{"--instance", QString::fromStdString(active_instance)};
          if (!pending_url_.empty()) {
            restart << "--handle-modl"
                    << QString::fromStdString(pending_url_);
          }
          ui::restart_application(restart);
        }
        return 0;
      }
      apply_effective_appearance(active_root);
      auto &icon_mgr = engine::IconManager::instance();
      icon_mgr.set_mode(ui::effective_icon_pack(active_root).toStdString());
      icon_mgr.set_current_theme(ui::effective_theme(active_root).toStdString());
      startup_instance_root_ = active_root;
    }
  }

  if (!active_instance.empty()) {
    engine::write_last_instance(active_instance);

    auto temp_inst =
        engine::Instance::from_root(engine::resolve_instance_path(active_instance));
    temp_inst.read_toml();
    std::string game_id            = temp_inst.info().game_id;
    std::filesystem::path game_dir = temp_inst.info().game_dir;

    // Resolve canonical game_id (handles legacy shortname renames)
    std::string resolved_id = plugin_loader_->resolve_game_id(game_id);
    if (resolved_id != game_id) {
      engine::Logger::instance().debug("Migrated game_id: " + game_id + " -> " +
                                       resolved_id);
      temp_inst.info().game_id = resolved_id;
      temp_inst.write_toml();
      game_id = resolved_id;
    }

    std::string display_name = plugin_loader_->display_name_for(game_id);

    window.set_game_info(game_id, display_name, "Default", game_dir,
                         engine::resolve_instance_path(active_instance));
    window.setWindowTitle(QCoreApplication::translate("main", "GameModManager - %1")
                              .arg(QString::fromStdString(display_name)));
  }

  window.show();
  plugins_ui_ready(window);
  window.apply_initial_geometry();

  // Scheduled app-update check (a no-op unless the setting is on and one is
  // due). Deferred so it never competes with window start-up.
  auto *update_controller = new ui::UpdateController(&window);
  QTimer::singleShot(5000, update_controller, [update_controller] {
    update_controller->check_if_due();
  });

  // MO2 CommandLine::pick() / profile(): the startup flags run once the
  // window is up, so the modal selector has a real parent and the profile
  // switch writes over a fully built mod list.
  if (args.pick) {
    QTimer::singleShot(0, &window, [&window]() {
      window.show_instance_switcher();
    });
  }
  if (!args.profile_name.isEmpty())
    window.switch_profile(args.profile_name);

  if (!pending_url_.empty()) {
    const auto first = QString::fromStdString(pending_url_);
    app_.links.removeAll(QUrl(first).toString(QUrl::FullyEncoded));
    bool dispatch = true;
    if (!args.handle_modl) {
      const auto link = engine::Uri::Router::parse(pending_url_);
      // Honour a registration refusal without immediately reopening the chooser.
      dispatch = link.is_collection || window.current_game_id().empty() ||
                 managed_games.is_managed(window.current_game_id()) ||
                 plugin_loader_->nexus_domain_for(window.current_game_id()) != link.nexus_domain;
    }
    if (dispatch)
      app_.links.prepend(first);
    pending_url_.clear();
  }
  app_.attach(window);

  if (first_run && window.current_game_id().empty())
    return 0;

  int rc = app_.exec();

  engine::Logger::instance().info("GameModManager shutting down");
  return rc;
}

}  // namespace Core
