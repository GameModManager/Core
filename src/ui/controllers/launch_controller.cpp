#include "ui/controllers/launch_controller.h"
#include "engine/deploy/launch/executable_kind.h"
#include "engine/deploy/launch/elevation.h"
#include "engine/util/fs_utils.h"
#include "platform/platform.h"
#include "ui/controllers/downloads_controller.h"
#include "ui/controllers/mod_list_controller.h"
#include "ui/controllers/queue_controller.h"

#include "ui/instance_options/instance_options_widget.h"
#include "ui/widgets/error_popup.h"
#include "ui/widgets/file_dialog_memory.h"
#include <QApplication>
#include <QCheckBox>
#include <QClipboard>
#include <QDir>
#include <QFile>
#include <QTemporaryFile>
#include <QFileDialog>
#include <QFileInfo>
#include <QHBoxLayout>
#include <QHeaderView>
#include <QIcon>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QLabel>
#include <QMessageBox>
#include <QPixmap>
#include <QProcess>
#include <QPushButton>
#include <QRegularExpression>
#include <QScrollBar>
#include <QSet>
#include <QStandardPaths>
#include <QTreeWidgetItemIterator>
#include <QTextStream>
#include <QThread>
#include <QTimer>
#include <QUuid>
#include <QToolButton>
#include <QTreeWidget>
#include <QVBoxLayout>
#include <QWidget>
#include <algorithm>
#include <cctype>
#include <charconv>
#include <chrono>
#include <cstdlib>
#include <fstream>
#include "engine/profile/profile.h"
#include "engine/profile/profile_creation.h"
#include <iomanip>
#include <iterator>
#include <memory>
#include <sstream>
#include <thread>

#include <unordered_map>
#include <unordered_set>

#include "engine/events/event_bus.h"
#include "engine/instance/instance.h"
#include "engine/instance/instance_utils.h"
#include "engine/instance/toml_utils.h"
#include "engine/log/logger.h"
#include "engine/trace/trace_recorder.h"
#include "engine/util/debug_env.h"
#include "engine/deploy/interface.h"
#include "engine/deploy/launch/proton_tools.h"
#include "engine/game/esp/plugin_database.h"
#include "engine/game/registry/game_knowledge.h"
#include "engine/mod/meta/mod_meta.h"
#include "engine/mod/overwrite/overwrite_utils.h"
#include "engine/plugin_host/plugin_loader.h"
#include "ui/instance_options/instance_options_panel.h"
#include "ui/main_window/deploy_worker.h"
#include "ui/main_window/main_window.h"
#include "ui/settings/settings.h"
#include "ui/widgets/exec_controls_bar.h"
#include "ui/widgets/executables_dialog.h"
#include "ui/widgets/main_toolbar.h"
#include "ui/widgets/mod_list_model.h"
#include "ui/widgets/right_panel.h"
#include "ui/widgets/task_dialog.h"

namespace ui {

namespace {

  void release_output_session(std::filesystem::path &scratch) {
    // Relay prunes empty subdirectories. Keep any unrelayed data for recovery.
    std::error_code ec;
    if (std::filesystem::is_directory(std::filesystem::symlink_status(scratch, ec)))
      std::filesystem::remove(scratch, ec);
    scratch.clear();
  }

  uint32_t launch_steam_appid(const engine::Instance::Info &info,
                              const engine::GameKnowledge *knowledge) {
    // Respect the instance edition, including stale Steam IDs on Epic/GOG.
    // Only Steam and legacy instances may inherit a catalog ID.
    if (info.steam_appid || !knowledge ||
        (!info.game_variant.empty() &&
         QString::fromStdString(info.game_variant).compare(
             QStringLiteral("steam"), Qt::CaseInsensitive) != 0))
      return engine::instance_steam_appid(info, nullptr);

    const auto text = knowledge->get(info.game_id, "steam_appid", "");
    uint32_t id = 0;
    const auto *end = text.data() + text.size();
    const auto result = std::from_chars(text.data(), end, id);
    return result.ec == std::errc{} && result.ptr == end ? id : 0;
  }

  bool contains_ci(const std::string &text, const std::string &needle) {
    return std::search(text.begin(), text.end(), needle.begin(), needle.end(),
                       [](char a, char b) {
                         return std::tolower(static_cast<unsigned char>(a)) ==
                                std::tolower(static_cast<unsigned char>(b));
                       }) != text.end();
  }

  // Preserve the ABI's string field and round-trip through split_launch_arguments.
  std::string event_arguments(const std::vector<std::string> &args) {
    std::ostringstream out;
    bool first = true;
    for (const auto &arg : args) {
      if (!first)
        out << ' ';
      first = false;
      if (arg.empty() || arg.find_first_of(" \t\r\n\v\f'\"\\") != std::string::npos)
        out << std::quoted(arg);
      else
        out << arg;
    }
    return out.str();
  }

  // Emit the captured game stderr as ordinary log messages, each with the
  // severity its own text declares, instead of flattening it into one error.
  void log_game_session_end(std::int64_t code, const std::filesystem::path &chosen) {
    auto &log = engine::Logger::instance();
    if (code == 0)
      log.info("game exited code 0");
    else if (code < 0)
      log.warn("game exit status unavailable");
    else
      log.error("game exited code " + std::to_string(code));

    std::error_code ec;
    if (chosen.empty() ||
        !std::filesystem::is_regular_file(std::filesystem::symlink_status(chosen, ec)))
      return;

    // Debug Wine traces can be large. Keep the complete file on disk and
    // limit work on the UI thread to a snapshot of its final 16 KiB.
    std::ifstream f(chosen, std::ios::binary | std::ios::ate);
    const std::streamoff size = f.tellg();
    if (size <= 0)
      return;
    constexpr std::streamoff limit = 16 * 1024;
    if (size > limit)
      log.info("Showing the last 16 KiB of " + chosen.string());
    f.seekg(size > limit ? size - limit : 0);
    std::string tail(static_cast<std::size_t>(std::min(size, limit)), '\0');
    f.read(tail.data(), static_cast<std::streamsize>(tail.size()));
    tail.resize(static_cast<std::size_t>(f.gcount()));
    std::istringstream lines(tail);
    std::string line;
    while (std::getline(lines, line)) {
      if (line.empty())
        continue;
      const std::string msg = "[game] " + line;
      if (contains_ci(line, "error") || contains_ci(line, "fatal"))
        log.error(msg);
      else if (contains_ci(line, "warn"))
        log.warn(msg);
      else
        log.info(msg);
    }
  }

}  // anonymous namespace

// Launch-failure details dialogs (Workspace-t373, spawn-error parity). Both
// keep the exact historical QMessageBox wording, re-tiered: the flat message
// becomes main (+ content), and the executable path moves into the
// expandable details pane. Acknowledgment-only (no command links -> plain Ok
// fallback) with a Warning icon, matching the QMessageBox::warning calls
// they replace.
void configure_executable_unreachable_dialog(TaskDialog &dlg,
                                             const QString &exec_path) {
  dlg.title(QObject::tr("Launch"))
      .main(QObject::tr(
          "The selected executable is not reachable in the game directory."))
      .content(QObject::tr("If it belongs to a mod, make sure that mod is enabled."))
      .details(exec_path)
      .icon(QMessageBox::Warning);
}

void configure_launch_failed_dialog(TaskDialog &dlg, const QString &exec_path,
                                    const QString &reason) {
  // The reason comes from the failing call itself (LaunchResult::error); the
  // executable path stays in the details pane for context.
  dlg.title(QObject::tr("Launch"))
      .main(QObject::tr("Failed to launch game."))
      .content(reason.isEmpty() ? QObject::tr("No reason was reported; see the log.")
                                : reason)
      .details(exec_path)
      .icon(QMessageBox::Warning);
}


// Resolves an Executables::Entry "start_in" working directory against the game
// dir. Empty -> empty (the engine defaults to game_dir); relative -> game_dir +
// start_in; absolute -> as-is. The engine normalizes/validates further and
// downgrades a broken cwd to game_dir rather than aborting the launch.
std::filesystem::path resolve_start_in(const std::filesystem::path &game_dir,
                                       const QString &start_in) {
  if (start_in.isEmpty())
    return {};
  auto p = QFileInfo(start_in).filesystemFilePath();
  if (!p.is_absolute())
    p = game_dir / p;
  return p;
}

// Desktop readers decode string escapes before tokenizing Exec.
static QString desktop_string(QString value) {
  value.replace("\\", "\\\\");
  value.replace("\n", "\\n");
  value.replace("\r", "\\r");
  value.replace("\t", "\\t");
  if (value.startsWith(' '))
    value.replace(0, 1, "\\s");
  if (value.endsWith(' '))
    value.replace(value.size() - 1, 1, "\\s");
  return value;
}

static QString quote_for_desktop(QString value) {
  value.replace("\\", "\\\\");
  value.replace("\"", "\\\"");
  value.replace("$", "\\$");
  value.replace("`", "\\`");
  value.replace("%", "%%");
  return desktop_string("\"" + value + "\"");
}

LaunchController::LaunchController(MainWindow *w, QObject *parent)
    : QObject(parent), w_(w) {}

// ---------------------------------------------------------------------------
// Executables persistence (instance.toml `executables` array)
// ---------------------------------------------------------------------------

// Converts an Executables::Entry to a TOML inline table. The array is stored as
// valid TOML (bare keys, `=` separators) - the pre-toml++ JSON-style inline
// tables
// ({"path":"..."}) were invalid TOML and are migrated on read.
toml::table exec_entry_to_toml(const Executables::Entry &e) {
  toml::table t;
  t.emplace("path", e.path.toStdString());
  t.emplace("title", e.title.toStdString());
  t.emplace("args", e.arguments.toStdString());
  t.emplace("cwd", e.start_in.toStdString());
  t.emplace("mod", e.output_mod.toStdString());
  t.emplace("icon", e.icon_path.toStdString());
  auto env = toml::array{};
  for (const auto &v : e.environment)
    env.push_back(v.toStdString());
  t.emplace("env", std::move(env));
  t.emplace("elev", e.elevation.toStdString());
  t.emplace("steam", e.steam_app_id.toStdString());
  t.is_inline(true);
  return t;
}

// Converts a TOML inline table back to the compact JSON string consumed by
// ExecControlsBar (the format Executables::Entry::toJson() produces).
std::string toml_table_to_json(const toml::table &t) {
  QJsonObject obj;
  for (const auto &[k, v] : t) {
    const auto key = QString::fromStdString(std::string(k.str()));
    if (auto s = v.value<std::string>()) {
      obj[key] = QString::fromStdString(*s);
    } else if (auto b = v.as_boolean()) {
      obj[key] = b->get();
    } else if (auto i = v.as_integer()) {
      const auto number = static_cast<qint64>(i->get());
      obj[key] = key == "steam" ? QJsonValue(QString::number(number))
                                : QJsonValue(number);
    } else if (auto d = v.value<double>()) {
      obj[key] = *d;
    } else if (auto arr = v.as_array()) {
      QJsonArray ja;
      for (const auto &e : *arr) {
        if (auto s = e.value<std::string>())
          ja.append(QString::fromStdString(*s));
      }
      obj[key] = ja;
    }
  }
  return QString::fromUtf8(QJsonDocument(obj).toJson(QJsonDocument::Compact))
      .toStdString();
}

static std::string legacy_executable_json(const std::string &path) {
  const QJsonObject obj{{"path", QString::fromStdString(path)}};
  return QJsonDocument(obj).toJson(QJsonDocument::Compact).toStdString();
}

// Parses the `executables` array from instance.toml content and returns each
// entry as a JSON string (the format consumed by ExecControlsBar). Handles
// TOML inline tables and legacy plain-string entries; legacy JSON-style
// inline tables are repaired by engine::parse_instance_toml_content. Empty
// when the key is missing or the content is unparseable.
std::vector<std::string> extract_executables(const std::string &content) {
  std::vector<std::string> out;
  auto tbl = engine::parse_instance_toml_content(content);
  if (!tbl)
    return out;
  auto arr = (*tbl)["executables"].as_array();
  if (!arr)
    return out;
  out.reserve(arr->size());
  for (const auto &elem : *arr) {
    if (auto entry = elem.as_table()) {
      out.push_back(toml_table_to_json(*entry));
    } else if (auto s = elem.value<std::string>()) {
      // Legacy plain string -> wrap in JSON {"path": "..."}.
      out.push_back(legacy_executable_json(*s));
    }
  }
  return out;
}

std::vector<std::string>
seed_executable_candidates(const std::filesystem::path &game_dir,
                           const std::string &declared,
                           const std::vector<std::filesystem::path> &extra_roots,
                           const std::string &blacklist) {
  auto names = engine::filter_existing_executables(game_dir, declared, blacklist);
  for (const auto &root : extra_roots) {
    for (const auto &name :
         engine::filter_existing_executables(root, declared, blacklist)) {
      const auto base = (root / name).filename();
      bool seen       = false;
      for (const auto &n : names) {
        if (std::filesystem::path(n).filename() == base) {
          seen = true;
          break;
        }
      }
      if (!seen)
        names.push_back((root / name).string());
    }
  }
  return names;
}

bool LaunchController::save_executables() {
  if (w_->current_instance_root_.empty()) {
    QMessageBox::warning(w_, tr("Executables"), tr("No instance selected."));
    return false;
  }

  const auto toml_path = w_->current_instance_root_ / "instance.toml";
  const bool saved = engine::mutate_instance_toml(toml_path, [&](toml::table &tbl) {
    toml::array arr;
    for (const auto &e : w_->right_panel_->exec_controls()->executable_entries())
      arr.push_back(exec_entry_to_toml(e));
    tbl.insert_or_assign("executables", std::move(arr));
  });
  if (!saved)
    QMessageBox::warning(w_, tr("Executables"),
                         tr("Could not confirm saving executables. Check that "
                            "instance.toml is valid and writable."));
  return saved;
}

void LaunchController::load_executables() {
  w_->saved_executables_.clear();
  if (w_->current_instance_root_.empty())
    return;

  auto toml_path = w_->current_instance_root_ / "instance.toml";
  auto tbl       = engine::parse_instance_toml(toml_path);
  if (!tbl)
    return;

  auto arr = (*tbl)["executables"].as_array();
  if (!arr)
    return;

  w_->saved_executables_.reserve(arr->size());
  for (const auto &elem : *arr) {
    if (auto entry = elem.as_table()) {
      w_->saved_executables_.push_back(toml_table_to_json(*entry));
    } else if (auto s = elem.value<std::string>()) {
      // Legacy plain string -> wrap in JSON {"path": "..."}.
      w_->saved_executables_.push_back(legacy_executable_json(*s));
    }
  }
}

void LaunchController::populate_executables() {
  if (!w_->knowledge_ || w_->current_game_id_.empty())
    return;

  // Prefer saved executables list (persists user additions across restarts)
  QStringList exec_list;
  if (!w_->saved_executables_.empty()) {
    for (const auto &s : w_->saved_executables_)
      exec_list.append(QString::fromStdString(s));
  } else {
    // First launch - seed from the game plugin's known executables, keeping
    // only names that physically exist in the game dir (Workspace-6su). The
    // scan is the platform filter: a Windows .exe simply does not exist on a
    // macOS game dir and vice versa. Nothing found -> empty list (sentinel-
    // only combo), user adds entries manually. On macOS the game's .app
    // bundle may also live outside game_dir (Workspace-421): Steam can
    // install it into ~/Applications or /Applications, so those roots are
    // scanned as fallbacks and their hits stored as absolute paths.
    const std::string declared =
        w_->knowledge_->get(w_->current_game_id_, "executables", "");
    const auto fallback_roots = engine::executable_fallback_roots();
    for (const auto &name : seed_executable_candidates(
             w_->current_game_dir_, declared, fallback_roots,
             Settings::instance().executables_blacklist().toStdString()))
      exec_list.append(QString::fromStdString(name));
  }

  auto icon_cache = w_->cache_thumbnails_dir_path();
  // Restore the last selected executable for this instance. On a fresh
  // instance the selection is empty - just populate the list and let the
  // user pick. Staging is passed so merged-view (mod-provided) executables
  // still get icons after a deploy.
  auto staging = w_->current_instance_root_.empty()
                     ? std::filesystem::path()
                     : w_->current_instance_root_ / ".gmm_staging";
  w_->right_panel_->exec_controls()->set_executables(
      exec_list, w_->pending_exec_selection_, w_->current_game_dir_, icon_cache,
      staging);

  // Persist immediately on first run so future launches use the saved list
  if (w_->saved_executables_.empty() && !save_executables())
    return;

  // Toolbar shortcuts reference executables by path (Issue #34): pins that
  // have no matching entry yet get a minimal entry materialized so the
  // reference resolves and stays editable; legacy per-shortcut icons are
  // folded into the referenced entries. Runs after the combo is populated.
  materialize_toolbar_shortcuts();
}

void LaunchController::materialize_toolbar_shortcuts() {
  if (w_->toolbar_shortcut_paths_.isEmpty())
    return;
  auto *bar    = w_->right_panel_->exec_controls();
  auto entries = bar->executable_entries();

  bool changed = false;
  for (const auto &rel_path : w_->toolbar_shortcut_paths_) {
    bool found = false;
    for (auto &e : entries) {
      if (e.path != rel_path)
        continue;
      found = true;
      // Fold a legacy per-shortcut icon (pre-#34 instance.toml) into the
      // referenced entry when the entry has none of its own, so the icon
      // survives on the single source of truth.
      auto lit = pending_toolbar_icons_.find(rel_path);
      if (lit != pending_toolbar_icons_.end() && e.icon_path.isEmpty()) {
        e.icon_path = lit.value();
        changed     = true;
      }
      if (lit != pending_toolbar_icons_.end())
        pending_toolbar_icons_.erase(lit);
      break;
    }
    if (!found) {
      // The pinned executable's entry was deleted: materialize a minimal
      // path-only entry so the pin resolves and stays editable.
      Executables::Entry e = Executables::Entry::fromLegacyPath(rel_path);
      auto lit             = pending_toolbar_icons_.find(rel_path);
      if (lit != pending_toolbar_icons_.end()) {
        e.icon_path = lit.value();
        pending_toolbar_icons_.erase(lit);
      }
      entries.append(e);
      changed = true;
    }
  }

  if (!changed)
    return;

  // Rebuild the combo preserving the selection, then persist.
  auto prev = bar->current_executable();
  bar->clear_executables();
  for (const auto &e : entries)
    bar->add_entry(e);
  if (!prev.isEmpty())
    bar->select_executable(prev);
  if (!save_executables())
    return;
  engine::Logger::instance().debug(
      "Toolbar shortcuts: materialized executable entries from pins");
}

void LaunchController::launch_game() {
  // Re-entry guard: a fast double-click / Enter on the focused Run button can
  // fire run_clicked twice while the first launch is still in flight. The
  // overlay covers the mouse but not the keyboard, so guard explicitly.
  if (w_->running_process_pid_ > 0) {
    engine::Logger::instance().debug("Launch skipped - game already running (pid " +
                                     std::to_string(w_->running_process_pid_) + ")");
    // Say so: a Run click that does nothing looks like a hang. (A repeated
    // click while the deploy is still preparing stays silent below - that one
    // is a double-click, and the progress UI already shows the launch.)
    QMessageBox::information(w_, tr("Launch"),
                             tr("The game is already running. Close it before "
                                "launching again."));
    return;
  }

  // Game-less instance (Workspace-wk8): prompt for the path BEFORE the
  // executable check - the exec combo is empty without a game dir, so the
  // "No executable selected" warning would fire misleadingly. A successful
  // pick reloads the instance (populating the exec list) and falls through.
  if (w_->current_game_dir_.empty()) {
    if (!w_->prompt_for_game_path())
      return;  // user canceled - nothing to launch into
  }

  auto entry = w_->right_panel_->exec_controls()->current_entry();
  if (entry.path.isEmpty() || entry.path == kAddNewEntryText) {
    QMessageBox::warning(w_, tr("Launch"), tr("No executable selected."));
    return;
  }

  // Resolve against the canonical game dir spelling so the path matches the
  // overlay mountpoint (game_dir commonly goes through ~/.steam ->
  // ~/.local/share/Steam). Entry paths are merged-view (deploy-relative);
  // the namespace-local overlay makes them reachable at launch even though
  // they may not exist physically here. Reachability is validated after
  // deploy in launch_with_executable - entries are never auto-removed.
  std::error_code ce;
  auto canon_game = std::filesystem::weakly_canonical(w_->current_game_dir_, ce);
  auto exec_path  = (ce || canon_game.empty() ? w_->current_game_dir_ : canon_game) /
                    entry.path.toStdString();

  // Output-to-mod routing: resolve the target mod folder, auto-creating it
  // (when it doesn't exist yet).
  const auto output_mod_dir = ensure_output_mod_dir(entry.output_mod);
  // Full Executables::Entry config (args, cwd, env) rides along with the launch
  // so the game receives the exact command line the user configured (Issue
  // #34).
  launch_with_executable(QString::fromStdString(exec_path.string()), output_mod_dir,
                         entry.arguments, entry.start_in, entry.environment);
}

std::filesystem::path LaunchController::ensure_output_mod_dir(const QString &mod_name) {
  if (mod_name.isEmpty())
    return {};
  auto output_mod_dir = w_->mods_dir_path() / mod_name.toStdString();
  std::error_code ec;
  if (!std::filesystem::is_directory(output_mod_dir, ec)) {
    std::filesystem::create_directories(output_mod_dir, ec);
    if (ec) {
      engine::Logger::instance().error("Failed to create output mod folder " +
                                       output_mod_dir.string() + ": " + ec.message());
      return {};
    }
    auto metadata_file =
        w_->knowledge_
            ? w_->knowledge_->get(w_->current_game_id_, "metadata_file", "meta.ini")
            : "meta.ini";
    engine::ModMeta::write_game_metadata(output_mod_dir, metadata_file,
                                         mod_name.toStdString(), "1.0", "");
    engine::Logger::instance().debug("Output-to-mod: created mod folder " +
                                     output_mod_dir.string());
  }
  return output_mod_dir;
}

void LaunchController::launch_with_executable(
    const QString &full_path, const std::filesystem::path &output_mod_dir,
    const QString &arguments, const QString &start_in, const QStringList &environment) {
  // Re-entry guard (also covers toolbar shortcuts, which call this directly).
  if (w_->running_process_pid_ > 0) {
    engine::Logger::instance().debug("Launch skipped - game already running (pid " +
                                     std::to_string(w_->running_process_pid_) + ")");
    // Say so: a Run click that does nothing looks like a hang. (A repeated
    // click while the deploy is still preparing stays silent below - that one
    // is a double-click, and the progress UI already shows the launch.)
    QMessageBox::information(w_, tr("Launch"),
                             tr("The game is already running. Close it before "
                                "launching again."));
    return;
  }
  // PID zero covers synchronous setup and the gap between worker callbacks.
  if (w_->launch_prep_pending_ || w_->locked_pid_ == 0) {
    engine::Logger::instance().debug("Launch skipped - launch already in progress");
    return;
  }

  auto parsed = engine::parse_launch_arguments(arguments.toStdString());
  if (!parsed.error.empty()) {
    QMessageBox::warning(w_, tr("Launch"), QString::fromStdString(parsed.error));
    return;
  }

  auto &trace = engine::TraceRecorder::instance();
  trace.begin_flow("launch");

  auto exec_path = std::filesystem::path(full_path.toStdString());

  // Executables blacklist (Workarounds): a blacklisted binary must never be
  // launched, even if it slipped into the saved list by hand. Checked here on
  // the launch path so the setting is a real gate, not just a list filter.
  const bool blacklisted = engine::is_blacklisted_executable(
      exec_path.filename().string(),
      Settings::instance().executables_blacklist().toStdString());
  if (blacklisted) {
    QMessageBox::warning(
        w_, tr("Launch"),
        tr("This executable is on the Workarounds blacklist and cannot be launched."));
    trace.end_flow("launch", false, "Blacklisted executable");
    return;
  }

  // Extra privilege, resolved from the entry the same way output_mod is. The
  // mechanism is checked here, on the UI thread, before the deploy starts: a
  // missing helper is then a dialog with a real reason instead of a silent
  // launch or a failure only after a full mod deploy. Checking here also
  // matters for the prompt itself - the launch child has no session bus and
  // its stdio is /dev/null, so the desktop environment's authorisation dialog
  // can only ever be raised from here, not from the child.
  std::string elevation_value;
  if (const auto *match = Executables::entry_for_path(
          w_->right_panel_->exec_controls()->executable_entries(),
          w_->current_game_dir_, full_path)) {
    elevation_value = match->elevation.toStdString();
  }
  const auto elevation = engine::parse_elevation(elevation_value);
  if (elevation != engine::Elevation::None && !engine::elevation_supported(elevation)) {
    const QString title = elevation == engine::Elevation::Fakeroot
                              ? tr("fakeroot is not available")
                              : tr("Running with elevated privileges is not available");
    engine::Logger::instance().error(
        "Launch blocked - " + engine::elevation_to_string(elevation) + " unavailable");
    ui::report_error(title, w_,
                     QString::fromStdString(
                         engine::plan_elevation(elevation, exec_path, {}).reason));
    trace.end_flow("launch", false, "Elevation mechanism unavailable");
    return;
  }

  // Output-to-mod routing (MO2 getByBinary parity): an explicit target from
  // the exec-controls combo wins; otherwise the launched binary's configured
  // output mod is resolved from the executable entries, so toolbar shortcuts
  // and Data-tab Execute honor it too. Unmatched binaries fall back to
  // Overwrite capture.
  std::filesystem::path effective_output = output_mod_dir;
  if (effective_output.empty() && !w_->current_game_dir_.empty()) {
    const QString mod_name = Executables::output_mod_for_path(
        w_->right_panel_->exec_controls()->executable_entries(), w_->current_game_dir_,
        full_path);
    if (!mod_name.isEmpty())
      effective_output = ensure_output_mod_dir(mod_name);
  }
  if (!effective_output.empty()) {
    const QString folder = QString::fromStdString(effective_output.filename().string());
    bool disabled        = false;
    for (const auto &m : w_->mod_model_->mods()) {
      if (m.id.compare(folder, Qt::CaseInsensitive) == 0) {
        disabled = !m.enabled;
        break;
      }
    }
    if (disabled) {
      engine::Logger::instance().error("Launch blocked - output mod '" +
                                       folder.toStdString() + "' is disabled");
      QMessageBox::warning(w_, tr("Launch"),
                           tr("The designated write target \"%1\" is not enabled.\n\n"
                              "Enable the mod and try again.")
                               .arg(folder));
      trace.end_flow("launch", false, "Output mod disabled");
      return;
    }
  }

  if (w_->active_profile_ && !w_->active_profile_->settings_readable()) {
    trace.end_flow("launch", false, "Cannot read profile settings");
    QMessageBox::warning(w_, tr("Launch"), tr("Cannot read the selected profile's settings.ini."));
    return;
  }
  if (w_->loading_ ||
      (w_->active_profile_ && !w_->current_instance_root_.empty() &&
       engine::profile::profile_needs_recreate(
           w_->active_profile_.get(), w_->profiles_dir_path() / w_->current_profile_name_))) {
    trace.end_flow("launch", false, "Mod profile not ready");
    QMessageBox::information(w_, tr("Launch"),
                             tr("Wait for the mod scan to finish before launching."));
    return;
  }

  if (!w_->mod_list_->retry_plugin_save()) {
    trace.end_flow("launch", false, "Unsaved plugin changes");
    return;
  }

  // Invalidate any delayed capture before replacing the previous session's paths.
  w_->capture_instance_.clear();

  // Priority synchronization pumps events. Guard re-entry and snapshot the
  // launch context before the first nested event loop.
  w_->launch_prep_pending_ = true;
  pending_generation_ = w_->launch_context_generation_;
  pending_instance_ = w_->current_instance_root_;
  pending_profile_ = w_->current_profile_name_;

  // Show the lock overlay before launching - the game must not outrun it
  auto binary_name = QString::fromStdString(exec_path.filename().string());
  show_game_lock_overlay(binary_name, 0);

  // Ensure disk order matches UI before launching
  trace.begin_stage("launch", "Sync disk order");
  w_->mod_list_->sync_priorities_now();
  trace.end_stage("launch", true, "Disk order matches UI");

  if (pending_generation_ != w_->launch_context_generation_ ||
      pending_instance_ != w_->current_instance_root_ ||
      pending_profile_ != w_->current_profile_name_) {
    preparation_failed(tr("Instance or profile changed during launch preparation."));
    return;
  }

  // The overlay's PID-zero guard still excludes re-entry. QueueController
  // only replays the journal while no deploy is in flight.
  w_->launch_prep_pending_ = false;
  launch_profile_ = w_->active_profile_ ? w_->active_profile_->name()
                                        : engine::PluginDb::Database::kDefaultProfile;
  if (w_->active_profile_) {
    w_->active_profile_->write_modlist_now();
    if (!apply_deferred_queue() || !w_->mod_list_->reconcile_profile_for_launch()) {
      preparation_failed(tr("Could not apply the selected profile. Check the mod "
                            "list and log before retrying."));
      return;
    }
  } else if (!apply_deferred_queue()) {
    preparation_failed(tr("Could not apply deferred mod changes."));
    return;
  }
  if (pending_generation_ != w_->launch_context_generation_) {
    preparation_failed(tr("Instance or profile changed during launch preparation."));
    return;
  }
  w_->launch_prep_pending_ = true;

  // An explicit per-executable override still wins over the instance edition.
  auto launch_instance = engine::Instance::from_root(w_->current_instance_root_);
  launch_instance.read_toml();
  const auto game_steam_appid =
      launch_steam_appid(launch_instance.info(), w_->knowledge_);
  const uint32_t steam_appid = Executables::steam_app_id_for_path(
      w_->right_panel_->exec_controls()->executable_entries(), w_->current_game_dir_,
      full_path, game_steam_appid);

  // Build a launch-prep snapshot and run the deploy on the worker thread
  // (P8.4). engine::prepare_launch_params deploys all enabled mods into
  // .gmm_staging and returns the assembled params; the worker emits
  // prepared() only after that finished, so launch_game() (in
  // on_launch_params_prepared) provably never starts before the staging
  // tree is complete.
  trace.begin_stage("launch", "Prepare launch environment");
  engine::LaunchPrepRequest req;
  req.instance_root       = pending_instance_;
  req.overwrite_dir       = w_->overwrite_dir_path();
  req.game_dir            = w_->current_game_dir_;
  req.executable          = exec_path;
  req.knowledge           = w_->knowledge_ ? *w_->knowledge_ : engine::GameKnowledge();
  req.game_id             = w_->current_game_id_;
  req.steam_appid         = steam_appid;
  // The local saves resolver reads its prefix ID from this private snapshot.
  req.knowledge.set(req.game_id, "steam_appid", std::to_string(steam_appid));
  req.is_windows_exe      = engine::is_windows_executable(exec_path);
  if (w_->active_profile_) {
    req.profile_dir = w_->active_profile_->directory();
    req.local_saves_enabled = w_->active_profile_->local_saves();
  } else {
    req.local_saves_enabled = Settings::instance().local_saves();
  }
  req.profile_name = launch_profile_;
  pending_profile_dir_ = req.profile_dir;
  req.plugin_settings = engine::PluginDb::discovery_settings(
      req.knowledge, req.game_id, Settings::instance().force_enable_core_files());
  req.plugin_profile = launch_profile_;
  launch_plugin_generation_ = w_->mod_list_->plugin_generation();
  req.platform            = w_->platform_;

  // Per-executable config (Issue #34): args/cwd/env ride on the launch-prep
  // snapshot and are applied by the engine at exec time. Empty start_in
  // leaves cwd empty -> the engine defaults to game_dir.
  for (const auto &e : environment)
    req.environment.push_back(e.toStdString());
  req.args = std::move(parsed.values);
  if (!start_in.isEmpty())
    req.cwd = resolve_start_in(w_->current_game_dir_, start_in);

  // Checked above, before the deploy: by the time the engine builds the argv
  // the mechanism is known to be present, so the engine does not re-report it.
  req.elevation = elevation;

  if (!w_->launch_deploy_thread_) {
    w_->launch_deploy_thread_ = new ui::DeployThread(w_);
    connect(w_->launch_deploy_thread_->worker(), &ui::DeployWorker::progress, this,
            &LaunchController::on_deploy_progress);
    connect(w_->launch_deploy_thread_->worker(), &ui::DeployWorker::prepared, this,
            &LaunchController::on_launch_params_prepared);
    auto *deploy = w_->launch_deploy_thread_;
    connect(deploy, &ui::DeployThread::operation_finished, this, [this, deploy]() {
      if (w_->launch_deploy_thread_ != deploy)
        return;
      w_->launch_deploy_thread_ = nullptr;
      deploy->deleteLater();
      if (w_->launch_prep_pending_ && pending_plugin_writer_)
        preparation_failed(tr("The deployment worker stopped. Please retry."));
    });
  }

  w_->output_mod_dir_      = effective_output;
  w_->output_session_scratch_.clear();
  pending_plugin_writer_ = std::make_shared<std::function<bool()>>();
  if (!w_->launch_deploy_thread_->try_start(std::move(req), launch_profile_,
                                             pending_plugin_writer_)) {
    w_->launch_deploy_thread_->deleteLater();
    w_->launch_deploy_thread_ = nullptr;
    preparation_failed(tr("Could not queue launch preparation. Please retry."));
  }
  // Returns immediately; the launch continues in on_launch_params_prepared.
}

void LaunchController::preparation_failed(const QString &message) {
  w_->launch_prep_pending_ = false;
  pending_plugin_writer_.reset();
  w_->had_lock_overlay_ = false;
  w_->output_mod_dir_.clear();
  engine::TraceRecorder::instance().end_flow("launch", false, message.toStdString());
  hide_game_lock_overlay();
  ui::report_error(tr("Launch blocked"), w_, message);
}

void LaunchController::flush_deferred_disable_queue() {
  (void)apply_deferred_queue();
}

bool LaunchController::apply_deferred_queue() {
  if (w_->active_profile_) {
    // Replay the profile journal first. Never retry a rejected marker via
    // the legacy in-memory queue, which lacks the journal's safety checks.
    w_->queue_->flush_before_launch();
    return w_->deferred_disable_queue_.empty() && w_->pending_changes_.empty();
  }
  if (w_->deferred_disable_queue_.empty())
    return true;
  if (!w_->knowledge_ || w_->current_game_id_.empty() || w_->current_game_dir_.empty())
    return false;

  bool ok = true;
  for (const auto &op : w_->deferred_disable_queue_) {
    const auto folder = op.content_dir.empty()
                            ? w_->mods_dir_path() / op.mod_id
                            : std::filesystem::path(op.content_dir);
    const auto reason = engine::PluginDb::reconcile_mod_sentinel(
        *w_->knowledge_, w_->current_game_id_, folder, op.enabled);
    if (!reason.empty()) {
      ok = false;
      engine::Logger::instance().warn("Deferred toggle: " + reason);
    }
    w_->mod_model_->set_toggle_error(
        QString::fromStdString(op.mod_id),
        ui::toggle_badge_reason(
            engine::game_native_disable_for(*w_->knowledge_, w_->current_game_id_),
            reason));
  }
  if (ok)
    w_->deferred_disable_queue_.clear();
  return ok;
}

void LaunchController::on_deploy_progress(int files_done, int files_total) {
  if (!w_->launch_prep_pending_)
    return;
  if (files_total > 0) {
    w_->game_lock_label_->setText(
        tr("Deploying mods… %1/%2").arg(files_done).arg(files_total));
  }
}

void LaunchController::on_launch_params_prepared(engine::LaunchParams lparams) {
  if (!w_->launch_prep_pending_)
    return;
  w_->launch_prep_pending_ = false;
  auto writer = std::move(pending_plugin_writer_);

  auto &trace      = engine::TraceRecorder::instance();
  auto exec_path   = lparams.executable;
  // The user may have switched instances while the deploy ran: the staging
  // tree belongs to the OLD instance. Drop the stale result - never launch
  // into the wrong game.
  const auto current_profile_dir =
      w_->active_profile_ ? w_->active_profile_->directory() : std::filesystem::path{};
  if (pending_generation_ != w_->launch_context_generation_ ||
      pending_instance_ != w_->current_instance_root_ ||
      pending_profile_ != w_->current_profile_name_ ||
      pending_profile_dir_ != current_profile_dir ||
      lparams.game_dir != w_->current_game_dir_ ||
      (!lparams.launch_blocked &&
       (lparams.instance_root != pending_instance_ ||
        (!pending_instance_.empty() && lparams.overwrite_dir != w_->overwrite_dir_path())))) {
    engine::Logger::instance().warn(
        "Launch abandoned - instance or profile changed while mods were deploying");
    trace.end_flow("launch", false, "Instance or profile changed mid-deploy");
    w_->output_mod_dir_.clear();
    w_->had_lock_overlay_ = false;
    hide_game_lock_overlay();
    return;
  }
  const auto &order = lparams.plugin_order;
  const auto profile = w_->active_profile_ ? w_->active_profile_->name()
                                           : engine::PluginDb::Database::kDefaultProfile;
  if (!lparams.launch_blocked &&
      (profile != launch_profile_ ||
       launch_plugin_generation_ != w_->mod_list_->plugin_generation() ||
       (order && (order->game_id != w_->current_game_id_ || order->profile != profile)))) {
    lparams.launch_blocked = true;
    lparams.launch_block_reason = "The profile or plugins changed during launch. Retry.";
  }
  if (lparams.launch_blocked) {
    w_->output_mod_dir_.clear();
    w_->had_lock_overlay_ = false;
    engine::Logger::instance().error("Launch blocked: " + lparams.launch_block_reason);
    trace.end_flow("launch", false, lparams.launch_block_reason);
    hide_game_lock_overlay();
    ui::report_error(tr("Launch blocked"), w_,
                     QString::fromStdString(lparams.launch_block_reason));
    return;
  }
  trace.end_stage("launch", true, "Launch environment prepared");

  lparams.platform      = w_->platform_;
  lparams.cache_dir     = w_->cache_dir_path();

  // Discovery ran on the worker. Only commit the order for the checked context.
  trace.begin_stage("launch", "Sync plugin order");
  std::string plugin_error;
  bool synced = false;
  try {
    // Use the configured order when present. The legacy worker callback
    // must never overwrite that order with a second discovery result.
    if (order)
      synced = order->commit(plugin_error);
    else if (writer && *writer)
      synced = (*writer)();
  } catch (const std::exception &error) {
    preparation_failed(QString::fromUtf8(error.what()));
    return;
  }
  if (!synced && (order || (writer && *writer))) {
    if (plugin_error.empty())
      plugin_error = "Could not sync Plugins.txt. Check the prefix and destination permissions.";
    engine::Logger::instance().error("Launch blocked: " + plugin_error);
    trace.end_stage("launch", false, plugin_error);
    trace.end_flow("launch", false, plugin_error);
    w_->output_mod_dir_.clear();
    hide_game_lock_overlay();
    w_->had_lock_overlay_ = false;
    ui::report_error(tr("Launch blocked"), w_, QString::fromStdString(plugin_error));
    return;
  }
  trace.end_stage("launch", true,
                  synced ? "Plugin order synced" : "No plugin list required");

  // Output-to-mod: capture into a per-launch scratch dir, relay on exit.
  // Empty output_mod_dir_ = default Overwrite capture (toolbar shortcuts).
  w_->output_session_scratch_.clear();
  if (!w_->output_mod_dir_.empty()) {
    const auto sessions = w_->current_instance_root_.empty()
                              ? std::filesystem::path{}
                              : w_->current_instance_.output_sessions_dir(lparams.game_dir);
    const auto id = QUuid::createUuid().toString(QUuid::WithoutBraces).toStdString();
    const auto scratch = sessions / ("sess-" + id);
    std::error_code ec;
    if (!sessions.empty())
      std::filesystem::create_directory(sessions, ec);
    if (sessions.empty() || ec ||
        sessions != w_->current_instance_.output_sessions_dir(lparams.game_dir) ||
        !std::filesystem::create_directory(scratch, ec)) {
      preparation_failed(tr("Could not reserve an instance output folder outside the "
                            "game directory. Check the instance location and permissions."));
      return;
    }
    w_->output_session_scratch_ = scratch;
    lparams.output_capture_dir = scratch;
  }

  // A failed overlay launch may have left its staging path in the window.
  // Never validate or clean a direct launch against that previous session.
  w_->staging_dir_.clear();
  if (lparams.use_overlay && !lparams.extra_lowerdirs.empty())
    w_->staging_dir_ = lparams.extra_lowerdirs.back();

  // Merged-view existence check, AFTER deploy so staging is populated: the
  // file may be game-native (physical), live-overlay (mounted), or a
  // deployed mod file under .gmm_staging. Entries are kept either way - a
  // "missing" file usually just means its mod is disabled.
  if (!engine::merged_view_file_exists(w_->current_game_dir_, w_->staging_dir_,
                                       exec_path)) {
    trace.end_flow("launch", false, "Executable not found");
    hide_game_lock_overlay();
    if (!w_->output_session_scratch_.empty())
      release_output_session(w_->output_session_scratch_);
    w_->output_mod_dir_.clear();
    // Workspace-t373: spawn-failure acknowledgment via the shared TaskDialog
    // (executable path in the expandable details pane).
    TaskDialog dlg(w_);
    configure_executable_unreachable_dialog(dlg,
                                            QString::fromStdString(exec_path.string()));
    dlg.exec();
    return;
  }
  trace.end_stage("launch", true, "Overlay/staging paths ready");

  w_->capture_instance_ = w_->current_instance_root_;
  w_->capture_overlay_  = lparams.use_overlay;
  trace.begin_stage("launch", "Launch executable");
  w_->launch_time_ = std::filesystem::file_time_type::clock::now();
  // Both stderr writers use fixed names. Give this launch its own cache
  // directory, even when two instances share the same configured cache.
  session_stderr_.clear();
  if (lparams.is_windows_exe || lparams.use_overlay) {
    std::error_code ec;
    if (lparams.cache_dir.empty())
      lparams.cache_dir = std::filesystem::temp_directory_path(ec);
    if (!ec) {
      const auto id = QUuid::createUuid().toString(QUuid::WithoutBraces);
      lparams.cache_dir /= "launch-" + id.toStdString();
      std::filesystem::create_directories(lparams.cache_dir, ec);
    }
    if (ec)
      engine::Logger::instance().warn("Could not create session log directory: " + ec.message());
  }
  if (!engine::uses_launch_supervisor) {
    auto result = [&] {
      engine::GameProcessCapture capture;
      auto launched = engine::launch_game(lparams);
      game_process_ = capture.take(launched.pid);
      return launched;
    }();
    finish_launch(lparams, result);
    return;
  }
  // Keep the deploy guard through the supervisor reply. Only the value
  // snapshot crosses to the worker. All UI/session updates stay on this
  // object's thread, including failure cleanup.
  w_->launch_prep_pending_ = true;
  // Neither action has a tracked PID yet. In particular, Kill would
  // otherwise just dismiss the overlay while the game continues starting.
  w_->unlock_button_->setEnabled(false);
  w_->kill_button_->setEnabled(false);
  auto params = std::make_shared<const engine::LaunchParams>(std::move(lparams));
  auto result = std::make_shared<engine::LaunchResult>();
  auto *worker = QThread::create([params, result] {
    try {
      *result = engine::launch_game(*params);
    } catch (const std::exception &) {
      result->error = "Could not prepare the launch.";
    }
  });
  worker->setParent(this);
  connect(worker, &QThread::finished, this, [this, params, result] {
    w_->launch_prep_pending_ = false;
    w_->unlock_button_->setEnabled(true);
    w_->kill_button_->setEnabled(true);
    finish_launch(*params, *result);
  });
  connect(worker, &QThread::finished, worker, &QObject::deleteLater);
  worker->start();
}

void LaunchController::finish_launch(const engine::LaunchParams &lparams,
                                     const engine::LaunchResult &lresult) {
  const auto &exec_path = lparams.executable;
  auto &trace = engine::TraceRecorder::instance();
  const auto binary_name = QString::fromStdString(exec_path.filename().string());

  if (lresult.pid <= 0) {
    trace.end_stage("launch", false, "launch_game returned no PID");
    hide_game_lock_overlay();
    // Workspace-t373: spawn-failure acknowledgment via the shared TaskDialog
    // (executable path in the expandable details pane).
    TaskDialog dlg(w_);
    configure_launch_failed_dialog(dlg, QString::fromStdString(exec_path.string()),
                                   QString::fromStdString(lresult.error));
    dlg.exec();
    trace.end_flow("launch", false, "Failed to launch game");
    if (!w_->output_session_scratch_.empty())
      release_output_session(w_->output_session_scratch_);
    w_->output_mod_dir_.clear();
    return;
  }
  trace.end_stage("launch", true,
                  lresult.overlay_launched
                      ? "Launched via OverlayFS / LD_PRELOAD overlay"
                      : "Launched via Native/Proton runtime");

  if ((lresult.overlay_launched || lparams.is_windows_exe) && !lparams.cache_dir.empty()) {
    const char *name = lresult.overlay_launched ? ".gmm_overlay_stderr.log"
                                                : ".gmm_proton_stderr.log";
    session_stderr_ = lparams.cache_dir / name;
  }
  if (w_->process_tree_)
    w_->process_tree_->clear();
  w_->overlay_launched_         = lresult.overlay_launched;
  w_->running_process_pid_      = lresult.pid;
  w_->running_root_wait_status_ = -1;
  w_->cgroup_path_              = lresult.cgroup_path;
  empty_group_timer_.invalidate();
  tracking_error_ = false;
  w_->kill_button_->setText(tr("Kill"));

  // P1.3 event bus: mirror MO2 onAboutToRun - emitted only once the launch
  // actually succeeded (a PID exists) so a failed launch is not reported.
  engine::EventBus::instance().dispatch(engine::events::kGameLaunched,
                                        engine::json_obj({
                                            {"exe", exec_path.string()},
                                            {"args", event_arguments(lparams.args)},
                                        }));

  // Unlock and Kill become available once there is a tracked process.
  w_->locked_pid_ = lresult.pid;
  w_->unlock_button_->setEnabled(true);
  w_->kill_button_->setEnabled(true);

  // Update overlay with actual PID now that we have it
  w_->game_lock_label_->setText(
      tr("The game is running: %1 (%2)").arg(binary_name).arg(lresult.pid));

  // Monitor process - stays Running until the watchdog sees the game exit
  trace.begin_stage("launch", "Monitor process");

  if (!w_->process_watch_timer_) {
    w_->process_watch_timer_ = new QTimer(w_);
    w_->process_watch_timer_->setInterval(2000);
    connect(w_->process_watch_timer_, &QTimer::timeout, this, [this]() {
      check_running_process();
    });
  }
  w_->process_watch_timer_->start();
}

void LaunchController::check_running_process() {
  auto &trace = engine::TraceRecorder::instance();
  if (w_->running_process_pid_ <= 0) {
    engine::Logger::instance().warn("Watchdog: pid <= 0, stopping timer");
    if (w_->process_watch_timer_)
      w_->process_watch_timer_->stop();
    return;
  }

  int reap_status = -1;
  bool supervisor_failed = false;
  if (engine::uses_launch_supervisor) {
    // The subreaper owns every descendant, including separate sessions.
    // Never infer completion from a numeric PGID or a snapshot of /proc.
    const auto supervisor = engine::supervisor_state(w_->running_process_pid_);
    supervisor_failed = supervisor == engine::SupervisorState::Signaled;
    const auto members = engine::session_membership(supervisor, {w_->cgroup_path_});
    if (members == engine::Membership::Unknown) {
      empty_group_timer_.invalidate();
      if (!tracking_error_) {
        tracking_error_ = true;
        engine::Logger::instance().error("Watchdog: unable to verify launch session");
        w_->game_lock_label_->setText(
            tr("Cannot verify game exit. Changes are on hold.\n"
               "Close the game and all helpers manually before restarting GMM."));
      }
      return;
    }
    if (tracking_error_) {
      tracking_error_ = false;
      w_->game_lock_label_->setText(tr("Monitoring game session"));
    }
    if (supervisor == engine::SupervisorState::Running ||
        members == engine::Membership::Populated) {
      if (w_->process_tree_checkbox_ && w_->process_tree_checkbox_->isChecked())
        refresh_process_tree();
      if (supervisor_failed) {
        empty_group_timer_.invalidate();
        w_->game_lock_label_->setText(
            tr("Launch supervisor failed. Waiting for remaining game processes to exit."));
      } else if (!w_->cgroup_path_.empty() && members == engine::Membership::Empty) {
        if (!empty_group_timer_.isValid())
          empty_group_timer_.start();
        // Steam handoffs can legitimately outlive the group. Offer recovery
        // without silently terminating them or releasing queued changes.
        if (empty_group_timer_.elapsed() >= 60000) {
          w_->game_lock_label_->setText(
              tr("The game group is empty. Other launch processes are still running."));
          w_->kill_button_->setText(tr("Stop remaining processes"));
        }
      } else if (empty_group_timer_.isValid()) {
        empty_group_timer_.invalidate();
        w_->kill_button_->setText(tr("Kill"));
        w_->game_lock_label_->setText(tr("Monitoring game session"));
      }
      return;
    }
    if (!engine::poll_process_exit(w_->running_process_pid_, reap_status) || reap_status < 0)
      return;
    w_->running_root_wait_status_ = reap_status;
    engine::cgroup_remove({w_->cgroup_path_});
  } else {
    // ---- fallback: subreaper + PGID / PPID walk ----
    // Try to reap the root child on every tick.  is_process_group_alive()
    // / kill(-pgid,0) considers zombie processes "alive" (they still have
    // a task_struct entry), which would gate cleanup and cause a permanent
    // zombie.  Early-reaping prevents that.
    const bool exited = engine::poll_process_exit(w_->running_process_pid_, reap_status);
    if (exited && reap_status >= 0)
      w_->running_root_wait_status_ = reap_status;

    // Track the process group when the platform has no supervisor.
    int64_t pgid = w_->running_process_pid_;

    if (!exited || engine::is_process_group_alive(pgid)) {
      if (w_->process_tree_checkbox_ && w_->process_tree_checkbox_->isChecked())
        refresh_process_tree();
      return;
    }

    // PGID scan found nothing - try PPID descendant walk.
    // This finds processes that created new sessions via setsid().
    {
      auto descendants = engine::get_process_descendants(pgid);
      bool found_alive = false;
      for (int64_t dpid : descendants) {
        if (dpid == pgid)
          continue;
        if (engine::process_alive(dpid)) {
          found_alive = true;
          break;
        }
      }

      if (w_->process_tree_checkbox_ && w_->process_tree_checkbox_->isChecked())
        refresh_process_tree();

      if (found_alive)
        return;
    }

    engine::Logger::instance().debug("Watchdog: process group " + std::to_string(pgid) +
                                     " fully exited, scheduling capture in 3s");
  }
  w_->running_process_pid_ = -1;
  w_->queue_->flush_pending_changes();
  hide_game_lock_overlay();
  trace.end_stage("launch", !supervisor_failed,
                  supervisor_failed ? "Launch supervisor failed" : "Game exited");
  trace.end_flow("launch", !supervisor_failed,
                 supervisor_failed ? "Launch supervisor failed" : "Game session finished");
  w_->cgroup_path_.clear();
  if (w_->process_watch_timer_)
    w_->process_watch_timer_->stop();
  // Keep the original process handle alive through polling to pin its PID.
  const int code = engine::process_exit_code(w_->running_root_wait_status_);
  game_process_.reset();
  log_game_session_end(code, session_stderr_);
  // Publish the command status retained across descendant cleanup.
  engine::EventBus::instance().dispatch(
      engine::events::kGameFinished,
      engine::json_obj({{"exit_code", std::to_string(code)}}));
  trigger_saves_rescan_if_locked();
  if (!w_->staging_dir_.empty()) {
    std::error_code ec;
    std::filesystem::remove_all(w_->staging_dir_, ec);
    w_->staging_dir_.clear();
  }
  auto t = w_->launch_time_;
  QTimer::singleShot(Settings::instance().overlay_capture_delay_ms(), this,
                     [this, t]() {
                       do_capture_overwrite(t);
                     });
}

void LaunchController::copy_process_tree() {
  if (!w_->process_tree_)
    return;

  QStringList lines;
  std::function<void(QTreeWidgetItem *, int)> walk = [&](QTreeWidgetItem *item,
                                                         int depth) {
    QString indent(depth * 2, ' ');
    lines << indent + item->text(0) + "  (PID " + item->text(1) + "  " + item->text(2) +
                 ")";
    for (int i = 0; i < item->childCount(); ++i)
      walk(item->child(i), depth + 1);
  };

  for (int i = 0; i < w_->process_tree_->topLevelItemCount(); ++i)
    walk(w_->process_tree_->topLevelItem(i), 0);

  QApplication::clipboard()->setText(lines.join("\n"));
}

void LaunchController::refresh_process_tree() {
  auto *tree = w_->process_tree_;
  if (!tree || !w_->process_tree_checkbox_ || !w_->process_tree_checkbox_->isChecked())
    return;

  const int vertical = tree->verticalScrollBar()->value();
  const int horizontal = tree->horizontalScrollBar()->value();
  QSet<QString> collapsed;
  for (QTreeWidgetItemIterator it(tree); *it; ++it) {
    if ((*it)->childCount() && !(*it)->isExpanded())
      collapsed.insert((*it)->text(1));
  }
  tree->clear();

  if (w_->running_process_pid_ <= 0)
    return;

  std::optional<std::vector<std::int64_t>> members;
  if (!w_->cgroup_path_.empty())
    members = engine::cgroup_members({w_->cgroup_path_});
  auto procs = engine::process_snapshot(members);
  if (procs.empty())
    return;

  // When using cgroup, the PID list is already complete (no PPID walk needed).
  // Otherwise, run PPID descendant walk from the root PID.
  if (!members) {
    std::int64_t root_pid = w_->running_process_pid_;
    if (root_pid <= 0)
      return;

    std::unordered_set<std::int64_t> descendants;
    descendants.insert(root_pid);
    bool changed = true;
    while (changed) {
      changed = false;
      for (const auto &pr : procs) {
        if (descendants.count(pr.pid))
          continue;
        if (descendants.count(pr.ppid)) {
          descendants.insert(pr.pid);
          changed = true;
        }
      }
    }

    procs.erase(std::remove_if(procs.begin(), procs.end(),
                               [&](const engine::ProcessInfo &pr) {
                                 return !descendants.count(pr.pid);
                               }),
                procs.end());

    if (procs.empty())
      return;
  }

  std::unordered_map<std::int64_t, QTreeWidgetItem *> items;

  for (const auto &pr : procs) {
    auto *item = new QTreeWidgetItem;
    item->setText(0, QString::fromStdString(pr.name));
    item->setText(1, QString::number(static_cast<qlonglong>(pr.pid)));
    item->setText(2, QString(QChar(pr.state)));
    items[pr.pid] = item;
  }

  for (const auto &pr : procs) {
    auto *item     = items[pr.pid];
    auto parent_it = items.find(pr.ppid);
    if (parent_it != items.end()) {
      parent_it->second->addChild(item);
    } else {
      w_->process_tree_->addTopLevelItem(item);
    }
  }

  const bool animated = tree->isAnimated();
  tree->setAnimated(false);
  for (const auto &entry : items) {
    auto *item = entry.second;
    item->setExpanded(!collapsed.contains(item->text(1)));
  }
  tree->doItemsLayout();
  tree->verticalScrollBar()->setValue(vertical);
  tree->horizontalScrollBar()->setValue(horizontal);
  tree->setAnimated(animated);
}

void LaunchController::do_capture_overwrite(
    std::filesystem::file_time_type capture_time) {
  // A delayed callback must never harvest a newer launch or another instance.
  if (capture_time != w_->launch_time_ || w_->launch_prep_pending_ ||
      w_->capture_instance_ != w_->current_instance_root_ ||
      w_->current_instance_root_.empty() || w_->current_game_dir_.empty())
    return;

  // Direct deployments keep game writes in place unless the executable
  // explicitly routes output to a mod.
  if (!w_->capture_overlay_ && w_->output_session_scratch_.empty())
    return;

  bool case_insensitive =
      w_->knowledge_ &&
      w_->knowledge_->get(w_->current_game_id_, "case_sensitive", "true") == "false";

  bool session_active =
      !w_->output_session_scratch_.empty() && !w_->output_mod_dir_.empty();
  auto capture_dir =
      session_active ? w_->output_session_scratch_ : w_->overwrite_dir_path();

  // When launched via overlay, all writes already went directly into the
  // capture dir (upperdir = session scratch for output-mod, Overwrite
  // otherwise).
  if (w_->overlay_launched_) {
    w_->overlay_launched_ = false;
    engine::Logger::instance().debug("Overlay launched: writes already in " +
                                     capture_dir.string());
  } else {
    engine::capture_overwrite(w_->current_game_dir_, capture_dir, capture_time,
                              case_insensitive);
  }

  // Fold CI-duplicate directories (Meshes/ + meshes/ split by the game's raw
  // case-insensitive writes) back together, for both capture paths. The
  // capture already normalizes internally; this covers the overlay upperdir
  // and the output-session scratch (so relayed mods are merged too).
  if (case_insensitive && engine::normalize_overwrite_casing(capture_dir) > 0) {
    engine::Logger::instance().debug(
        "Overwrite: merged case-insensitive directory duplicates in " +
        capture_dir.string());
  }

  if (session_active) {
    auto mods_subpath =
        w_->knowledge_ ? w_->knowledge_->get(w_->current_game_id_, "mods_subpath", "")
                       : std::string();
    auto inc_id =
        w_->knowledge_->get(w_->current_game_id_, "deploy_include_mod_id", "false");
    auto overwrite_dir = w_->overwrite_dir_path();
    auto relayed       = engine::relay_output_to_mod(
        w_->output_session_scratch_, w_->output_mod_dir_, overwrite_dir, mods_subpath,
        inc_id == "true", w_->output_mod_dir_.filename().string());
    engine::Logger::instance().debug(
        "Output-to-mod: relayed " + std::to_string(relayed) + " file(s) to " +
        w_->output_mod_dir_.string() +
        " (P2: the mod is the full write target, Overwrite untouched)");
    release_output_session(w_->output_session_scratch_);
    w_->output_mod_dir_.clear();
  }

  // Reload mod list so the mod / Overwrite contents become visible
  std::error_code ec;
  if (session_active || std::filesystem::exists(capture_dir, ec))
    w_->mod_list_->load_mods_from_game();
}

void LaunchController::add_shortcut_to_toolbar() {
  auto entry = w_->right_panel_->exec_controls()->current_entry();
  if (entry.path.isEmpty()) {
    QMessageBox::warning(w_, tr("Shortcut"), tr("No executable selected."));
    return;
  }
  if (w_->current_game_dir_.empty()) {
    QMessageBox::warning(w_, tr("Shortcut"), tr("Game directory not set."));
    return;
  }

  // Toolbar shortcuts reference the executable by game-relative path; the
  // full config (args, cwd, env, icon, output mod, title) is inherited from
  // the referenced Executables::Entry at click time (Issue #34).
  add_toolbar_shortcut_from_path(entry.path, entry.icon_path);
}

static bool valid_toolbar_pin(const QString &path) {
  if (path.isEmpty() || path.contains(QChar::Null))
    return false;
  // External tools and macOS bundles can be absolute legacy pins. Preserve
  // that explicit form, but never let a relative join escape the game root.
  const std::filesystem::path pin(path.toStdString());
  if (pin.is_absolute())
    return pin.has_filename() && pin == pin.lexically_normal();
  if (pin.has_root_path() || path.contains('\\') || path.contains(':'))
    return false;
  for (const auto &part : path.split('/')) {
    if (part.isEmpty() || part == "." || part == "..")
      return false;
  }
  return true;
}

void LaunchController::add_toolbar_shortcut_from_path(const QString &rel_path,
                                                      const QString &legacy_icon) {
  if (!valid_toolbar_pin(rel_path) || w_->toolbar_shortcut_paths_.contains(rel_path))
    return;

  // Resolve the referenced Executables::Entry for the icon/tooltip. During
  // instance restore this runs before the executables combo is populated, so
  // the lookup may be empty - then we fall back to the legacy icon /
  // extraction.
  Executables::Entry entry;
  for (const auto &e : w_->right_panel_->exec_controls()->executable_entries()) {
    if (e.path == rel_path) {
      entry = e;
      break;
    }
  }

  QIcon icon;
  if (!entry.icon_path.isEmpty()) {
    QPixmap pix(entry.icon_path);
    if (!pix.isNull())
      icon = QIcon(pix);
  }
  if (icon.isNull() && !legacy_icon.isEmpty()) {
    QPixmap pix(legacy_icon);
    if (!pix.isNull())
      icon = QIcon(pix);
  }
  // A legacy per-shortcut icon (pre-#34 instance.toml) is recorded so
  // materialize_toolbar_shortcuts can fold it into the referenced entry.
  // User-added shortcuts pass the entry's own icon_path, which is already on
  // the entry and must NOT be re-recorded (the entry.icon_path check).
  if (!legacy_icon.isEmpty() && entry.icon_path.isEmpty())
    pending_toolbar_icons_.insert(rel_path, legacy_icon);

  if (icon.isNull()) {
    auto full = w_->current_game_dir_ / rel_path.toStdString();
    icon      = ui::extractExeIcon(QString::fromStdString(full.string()),
                                   w_->cache_thumbnails_dir_path());
  }

  // Tooltip: the entry's title when set, else game name + exe filename.
  QString tooltip;
  if (!entry.title.isEmpty()) {
    tooltip = entry.title;
  } else {
    auto info      = QFileInfo(rel_path);
    auto game_name = QString::fromStdString(
        w_->current_game_name_.empty() ? w_->current_game_id_ : w_->current_game_name_);
    game_name.replace('_', ' ');
    tooltip = game_name + " \u2014 " + info.fileName();
  }

  auto *btn = w_->toolbar_->add_exec_button(tooltip, icon);
  btn->setProperty("exec_path", rel_path);
  connect(btn, &QToolButton::clicked, this, [this, rel_path]() {
    launch_toolbar_shortcut(rel_path);
  });
  w_->toolbar_shortcut_paths_.append(rel_path);
  if (!w_->loading_)
    w_->mod_list_->save_order();
}

void LaunchController::launch_toolbar_shortcut(const QString &rel_path) {
  if (!valid_toolbar_pin(rel_path))
    return;
  if (w_->current_game_dir_.empty()) {
    engine::Logger::instance().warn(
        "Toolbar shortcut: no game directory set, launch skipped");
    return;
  }

  // Resolve the referenced Executables::Entry (first-match wins, consistent
  // with output_mod_for_path). A deleted entry keeps the pin and falls back to
  // a path-only launch - the same behavior as before the reference schema.
  Executables::Entry entry;
  for (const auto &e : w_->right_panel_->exec_controls()->executable_entries()) {
    if (e.path == rel_path) {
      entry = e;
      break;
    }
  }
  if (entry.path.isEmpty())
    entry = Executables::Entry::fromLegacyPath(rel_path);

  // Same merged-view resolution as launch_game: canonical base + the entry's
  // deploy-relative path. Reachability is validated at launch (after deploy).
  std::error_code ce;
  auto canon_game = std::filesystem::weakly_canonical(w_->current_game_dir_, ce);
  auto exec_path  = (ce || canon_game.empty() ? w_->current_game_dir_ : canon_game) /
                    rel_path.toStdString();

  // The referenced entry's configured output mod wins (auto-created with the
  // game's metadata file when it doesn't exist yet); the full args/cwd/env
  // config rides along so the toolbar launch is identical to the list + Run.
  const auto output_mod_dir = ensure_output_mod_dir(entry.output_mod);
  launch_with_executable(QString::fromStdString(exec_path.string()), output_mod_dir,
                         entry.arguments, entry.start_in, entry.environment);
}

void LaunchController::add_shortcut_to_desktop() {
  auto entry = w_->right_panel_->exec_controls()->current_entry();
  if (entry.path.isEmpty()) {
    QMessageBox::warning(w_, tr("Shortcut"), tr("No executable selected."));
    return;
  }
  if (w_->current_game_dir_.empty()) {
    QMessageBox::warning(w_, tr("Shortcut"), tr("Game directory not set."));
    return;
  }

  // Same merged-view resolution as the toolbar: canonical game dir spelling
  // + the entry's deploy-relative path. A .desktop file runs OUTSIDE the
  // launch namespace, so only physically present executables can be a
  // desktop target - mod-provided ones get an honest message instead.
  std::error_code ce;
  auto canon_game = std::filesystem::weakly_canonical(w_->current_game_dir_, ce);
  auto exec_path  = (ce || canon_game.empty() ? w_->current_game_dir_ : canon_game) /
                    QFileInfo(entry.path).filesystemFilePath();
  if (!std::filesystem::exists(exec_path, ce)) {
    QMessageBox::warning(w_, tr("Shortcut"),
                         tr("Executable not found:\n%1\n\n"
                            "Mod-provided executables can only be launched from within "
                            "GameModManager.")
                             .arg(QFileInfo(exec_path).filePath()));
    return;
  }

  // Find the user's desktop directory (XDG or fallback to ~/Desktop)
  auto desktop = QStandardPaths::writableLocation(QStandardPaths::DesktopLocation);
  if (desktop.isEmpty()) {
    const auto home = engine::safe_home_dir();
    if (!home.empty())
      desktop = QFileInfo(home / "Desktop").filePath();
  }
  if (desktop.isEmpty()) {
    QMessageBox::warning(w_, tr("Shortcut"),
                         tr("Could not determine desktop directory."));
    return;
  }

  if (!QDir().mkpath(desktop)) {
    QMessageBox::warning(w_, tr("Shortcut"),
                         tr("Could not create desktop directory %1").arg(desktop));
    return;
  }

  // Effective working directory: the entry's start_in when set (resolved
  // against the game dir), else the game dir. A broken start_in downgrades to
  // the game dir - same policy as the engine launcher.
  auto work_dir = w_->current_game_dir_;
  if (!entry.start_in.isEmpty()) {
    auto wd = resolve_start_in(w_->current_game_dir_, entry.start_in);
    if (std::filesystem::is_directory(wd, ce))
      work_dir = wd;
  }

  // Route the shortcut through GMM instead of executing the binary. The raw
  // Exec= line bypassed deployment, Proton env and the overlay entirely, so
  // an OverlayFS install could never work from a desktop shortcut.
  if (w_->current_instance_root_.empty()) {
    QMessageBox::warning(w_, tr("Shortcut"), tr("No instance selected."));
    return;
  }
  auto instance_name =
      QFileInfo(w_->current_instance_root_).fileName();
  auto exec_qstr = quote_for_desktop(QCoreApplication::applicationFilePath()) +
                   " --cli --launcher --instance " + quote_for_desktop(instance_name) +
                   " --exe " + quote_for_desktop(entry.path);

  // Per-entry filename (title or exe basename), never silently overwriting an
  // existing shortcut.
  auto display_name = Executables::exec_entry_display_name(entry);
  auto base_name    = display_name;
  base_name.replace(" ", "_");
  base_name.remove(QRegularExpression("[^A-Za-z0-9_.-]"));
  if (base_name.isEmpty())
    base_name = "Game";
  auto desktop_file = desktop + "/" + base_name + ".desktop";
  int suffix        = 2;
  while (QFile::exists(desktop_file)) {
    desktop_file =
        desktop + "/" + base_name + "_" + QString::number(suffix) + ".desktop";
    ++suffix;
  }

  // Stage beside the destination, then publish without replacing a file
  // created after the name check (including a dangling symlink).
  QTemporaryFile f(desktop + "/.gmm-shortcut-XXXXXX");
  const auto failed = [&] {
    QMessageBox::warning(w_, tr("Shortcut"),
                         tr("Failed to create desktop file:\n%1").arg(desktop_file));
  };
  if (!f.open()) {
    failed();
    return;
  }
  const auto name = desktop_string(display_name);
  const auto icon = entry.icon_path.isEmpty() ? QStringLiteral("applications-games")
                                              : entry.icon_path;
  QTextStream out(&f);
  out << "[Desktop Entry]\n";
  out << "Type=Application\n";
  out << "Name=" << name << "\n";
  out << "Exec=" << exec_qstr << "\n";
  out << "Path=" << desktop_string(QFileInfo(work_dir).filePath()) << "\n";
  out << "Icon=" << desktop_string(icon) << "\n";
  out << "Terminal=false\n";
  out << "Categories=Game;\n";
  out << "Comment=Launch " << name << " via GameModManager\n";
  out.flush();
  if (out.status() != QTextStream::Ok || !f.flush() ||
      !f.setPermissions(QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner |
                        QFile::ReadGroup | QFile::ExeGroup | QFile::ReadOther |
                        QFile::ExeOther)) {
    failed();
    return;
  }
  const auto staged = f.fileName();
  f.close();
  if (f.error() != QFileDevice::NoError ||
      engine::rename_no_replace(QFileInfo(staged).filesystemFilePath(),
                                QFileInfo(desktop_file).filesystemFilePath())) {
    failed();
    return;
  }
  f.setAutoRemove(false);

  engine::Logger::instance().info("Desktop shortcut created: " +
                                  desktop_file.toStdString());
}

void LaunchController::on_add_entry_requested() {
  auto icon_cache = w_->cache_thumbnails_dir_path();

  // Entries are never auto-pruned here: with merged-view (deploy-relative)
  // paths a "missing" file usually just means its mod is disabled, and it
  // must not be deleted on that basis. A "Clean entries" sweep (MO2-style)
  // is planned separately.
  auto existing = w_->right_panel_->exec_controls()->executable_entries();

  Executables::Dialog dlg(w_->current_game_dir_, output_mod_list(), existing,
                          icon_cache, w_);
  if (dlg.exec() != QDialog::Accepted)
    return;

  apply_exec_entries(dlg.entries());
}

QVector<QPair<QString, QString>> LaunchController::output_mod_list() const {
  // Collect mod list for the "Output to mod" dropdown
  QVector<QPair<QString, QString>> mod_list;
  if (w_->mod_model_) {
    for (const auto &m : w_->mod_model_->mods()) {
      if (!m.is_separator && !m.is_overwrite && !m.is_merged) {
        mod_list.append({m.id, m.name});
      }
    }
  }
  return mod_list;
}

void LaunchController::apply_exec_entries(const QVector<Executables::Entry> &entries) {
  (void)apply_exec_entries_checked(entries);
}

// Update only saved output references. Rebuilding the array from the combo
// would discard entries not currently displayed and unrecognized fields.
bool LaunchController::prepare_output_rename(const engine::profile::ModRename &rename,
                                             engine::profile::ModRenamePlan &plan) const {
  namespace fs = std::filesystem;
  const auto path = w_->current_instance_root_ / "instance.toml";
  std::error_code ec;
  const auto status = fs::symlink_status(path, ec);
  if (status.type() == fs::file_type::not_found)
    return true;
  if (ec || !fs::is_regular_file(status))
    return false;
  const auto size = fs::file_size(path, ec);
  if (ec || size > 16 * 1024 * 1024)
    return false;
  std::ifstream input(path, std::ios::binary);
  std::string bytes(size, '\0');
  if (!input.read(bytes.data(), static_cast<std::streamsize>(size)) ||
      input.peek() != std::char_traits<char>::eof() || input.bad())
    return false;
  auto table = engine::parse_instance_toml_content(bytes);
  if (!table)
    return false;
  auto *entries = (*table)["executables"].as_array();
  if (!entries)
    return !table->contains("executables");
  bool changed = false;
  for (auto &entry : *entries) {
    auto *item = entry.as_table();
    if (!item)
      continue;
    const auto output = (*item)["mod"].value<std::string>();
    if (!output)
      continue;
    const auto match = rename.match(*output);
    if (match == engine::profile::ModRename::Match::Conflict)
      return false;
    if (match == engine::profile::ModRename::Match::Source) {
      item->insert_or_assign("mod", rename.to);
      changed = true;
    }
  }
  if (changed) {
    std::fstream writable(path, std::ios::in | std::ios::out | std::ios::binary);
    auto after = engine::serialize_instance_toml(*table);
    if (!writable || after.empty() || !engine::parse_instance_toml_content(after))
      return false;
    plan.edits.push_back({path, std::move(bytes), std::move(after)});
  }
  return true;
}

bool LaunchController::apply_exec_entries_checked(const QVector<Executables::Entry> &entries) {
  publish_exec_entries(entries);
  return save_executables();
}

void LaunchController::publish_exec_entries(const QVector<Executables::Entry> &entries) {
  // Replace the entire combo content, then re-apply the selection the user
  // had before opening the editor. Editing must not move the combo to the
  // first or last entry - the selection follows the user until app close.
  auto *bar           = w_->right_panel_->exec_controls();
  auto prev_selection = bar->current_executable();
  bar->clear_executables();
  for (const auto &e : entries) {
    bar->add_entry(e);
  }
  if (!prev_selection.isEmpty())
    bar->select_executable(prev_selection);
}

void LaunchController::create_game_lock_overlay() {
  w_->game_lock_overlay_ = new QWidget(w_);
  w_->game_lock_overlay_->setObjectName("gameLockOverlay");

  auto *layout = new QVBoxLayout(w_->game_lock_overlay_);
  layout->setAlignment(Qt::AlignCenter);
  layout->setContentsMargins(40, 40, 40, 40);

  layout->addStretch(2);

  w_->game_lock_label_ = new QLabel(tr("The game is running"), w_->game_lock_overlay_);
  w_->game_lock_label_->setAlignment(Qt::AlignCenter);
  layout->addWidget(w_->game_lock_label_);

  w_->pending_queue_label_ = new QLabel(w_->game_lock_overlay_);
  w_->pending_queue_label_->setAlignment(Qt::AlignCenter);
  w_->pending_queue_label_->setStyleSheet("color: #f0b000; font-weight: bold;");
  w_->pending_queue_label_->hide();
  layout->addWidget(w_->pending_queue_label_);

  auto *tree_row = new QHBoxLayout;
  tree_row->setAlignment(Qt::AlignCenter);

  w_->process_tree_checkbox_ = new QCheckBox(w_->game_lock_overlay_);
  w_->process_tree_checkbox_->setChecked(w_->show_process_tree_);
  QObject::connect(w_->process_tree_checkbox_, &QCheckBox::toggled, this,
                   [this](bool checked) {
                     w_->show_process_tree_ = checked;
                     if (w_->process_tree_) {
                       w_->process_tree_->setVisible(checked);
                       if (checked)
                         refresh_process_tree();
                     }
                   });
  tree_row->addWidget(w_->process_tree_checkbox_);

  auto *tree_label = new QLabel(tr("Show process tree"), w_->game_lock_overlay_);
  tree_label->setObjectName("processTreeLabel");
  tree_row->addWidget(tree_label);

  layout->addLayout(tree_row);

  w_->process_tree_ = new QTreeWidget(w_->game_lock_overlay_);
  w_->process_tree_->setHeaderLabels({tr("Name"), "PID", "S"});
  w_->process_tree_->setColumnWidth(0, 200);
  w_->process_tree_->setColumnWidth(1, 80);
  w_->process_tree_->setColumnWidth(2, 30);
  w_->process_tree_->setAlternatingRowColors(false);
  w_->process_tree_->setRootIsDecorated(true);
  w_->process_tree_->setAnimated(true);
  w_->process_tree_->header()->setStretchLastSection(false);
  w_->process_tree_->header()->setSectionResizeMode(0, QHeaderView::Stretch);
  w_->process_tree_->setVisible(w_->show_process_tree_);
  // Stretch 1 + the addStretch(1) spacers above/below: the tree fills a
  // proportional share of the overlay height and shrinks as the window does,
  // so the Copy/Unlock/Kill controls below it always stay in view.
  layout->addWidget(w_->process_tree_, 1);

  // Copy button row (bottom-right of tree)
  auto *copy_tree_row = new QHBoxLayout;
  copy_tree_row->setContentsMargins(0, 0, 0, 0);
  auto *copy_tree_btn = new QPushButton(tr("Copy"), w_->game_lock_overlay_);
  copy_tree_btn->setFixedSize(52, 22);
  copy_tree_btn->setToolTip(tr("Copy process tree structure to clipboard"));
  copy_tree_btn->setVisible(w_->show_process_tree_);
  QObject::connect(copy_tree_btn, &QPushButton::clicked, this,
                   &LaunchController::copy_process_tree);
  // Show/hide in sync with the tree toggle
  QObject::connect(w_->process_tree_checkbox_, &QCheckBox::toggled, copy_tree_btn,
                   &QPushButton::setVisible);
  copy_tree_row->addStretch();
  copy_tree_row->addWidget(copy_tree_btn);
  layout->addLayout(copy_tree_row);

  layout->addStretch(1);

  auto *btn_layout = new QHBoxLayout;
  btn_layout->setAlignment(Qt::AlignCenter);
  btn_layout->setSpacing(16);

  w_->unlock_button_ = new QPushButton(tr("Unlock"), w_->game_lock_overlay_);
  w_->unlock_button_->setObjectName("unlockBtn");
  QObject::connect(w_->unlock_button_, &QPushButton::clicked, this, [this]() {
    hide_game_lock_overlay();
  });
  btn_layout->addWidget(w_->unlock_button_);

  w_->kill_button_ = new QPushButton(tr("Kill"), w_->game_lock_overlay_);
  w_->kill_button_->setObjectName("killBtn");
  QObject::connect(w_->kill_button_, &QPushButton::clicked, this, [this]() {
    if (w_->running_process_pid_ <= 0) {
      w_->queue_->flush_pending_changes();
      hide_game_lock_overlay();
      return;
    }

    if (engine::uses_launch_supervisor) {
      const auto error = engine::request_launch_stop(w_->running_process_pid_,
                                                     {w_->cgroup_path_});
      if (!error.empty()) {
        engine::Logger::instance().error(error);
        ui::report_error(QString::fromStdString(error), w_);
        return;
      }
      w_->game_lock_label_->setText(tr("Waiting for game processes to exit…"));
      // The watchdog alone owns reaping, queue flush and capture.
      return;
    }
    // ---- fallback: process group kill ----
    std::int64_t pgid = w_->running_process_pid_;
    if (pgid <= 0) {
      w_->queue_->flush_pending_changes();
      hide_game_lock_overlay();
      return;
    }

    auto reap_or_schedule = [this](std::int64_t pid) {
      int status;
      if (!engine::poll_process_exit(pid, status)) {
        QTimer::singleShot(3000, this, [pid]() {
          int status;
          (void)engine::poll_process_exit(pid, status);
        });
      }
    };

    auto error = engine::terminate_process_group(pgid, false);
    if (error && error != std::errc::no_such_process) {
      engine::Logger::instance().error("Kill: failed to terminate group " +
                                       std::to_string(pgid) + ": " + error.message());
      error = engine::terminate_process_group(pgid, true);
      if (error && error != std::errc::no_such_process) {
        ui::report_error(tr("Failed to terminate process group %1: %2")
                             .arg(static_cast<long long>(pgid))
                             .arg(QString::fromStdString(error.message())),
                         w_);
        return;
      }
    }
    engine::Logger::instance().debug("Kill: terminated process group " +
                                     std::to_string(pgid));
    reap_or_schedule(pgid);
    w_->running_process_pid_ = -1;
    if (w_->process_watch_timer_)
      w_->process_watch_timer_->stop();
    w_->queue_->flush_pending_changes();
    hide_game_lock_overlay();
  });
  btn_layout->addWidget(w_->kill_button_);

  layout->addLayout(btn_layout);

  w_->game_lock_overlay_->hide();
}

void LaunchController::show_game_lock_overlay(const QString &binary_name, int64_t pid) {
  // MainWindow creates the overlay and its controls before wiring Run.
  Q_ASSERT(w_->game_lock_overlay_);
  w_->locked_pid_       = pid;
  w_->had_lock_overlay_ = true;
  // The exit handler owns queued toggles. Showing the overlay is presentation only.
  w_->queue_->update_queue_label();
  w_->unlock_button_->setEnabled(pid > 0);
  w_->kill_button_->setEnabled(pid > 0);
  if (pid > 0) {
    w_->game_lock_label_->setText(
        tr("The game is running: %1 (%2)").arg(binary_name).arg(pid));
  } else {
    w_->game_lock_label_->setText(tr("Launching %1 …").arg(binary_name));
  }

  w_->game_lock_overlay_->setGeometry(w_->rect());
  w_->game_lock_overlay_->raise();
  w_->game_lock_overlay_->show();
  // The launch guard handles repeated Run even where grabs are unsupported.
  w_->game_lock_overlay_->setFocus();
  if (!QApplication::platformName().startsWith(QStringLiteral("wayland")))
    w_->game_lock_overlay_->grabKeyboard();
  if (pid > 0 && w_->process_tree_checkbox_ && w_->process_tree_checkbox_->isChecked())
    refresh_process_tree();
}

void LaunchController::hide_game_lock_overlay() {
  w_->locked_pid_ = -1;
  if (!w_->game_lock_overlay_)
    return;
  if (QWidget::keyboardGrabber() == w_->game_lock_overlay_)
    w_->game_lock_overlay_->releaseKeyboard();
  w_->game_lock_overlay_->hide();
  // had_lock_overlay_ stays latched until the game-finished dispatch
  // (k53a). Reset there via trigger_saves_rescan_if_locked - that way a
  // normal launch (show -> hide -> kGameFinished -> rescan -> clear) and
  // a manual unlock both leave the latch armed for the exit-time rescan.
}

void LaunchController::trigger_saves_rescan_if_locked() {
  if (!w_->had_lock_overlay_)
    return;
  w_->had_lock_overlay_ = false;
  if (w_->downloads_)
    w_->downloads_->on_saves_refresh_requested();
}

InstanceOptionsParams LaunchController::instance_options_params() const {
  InstanceOptionsParams p;
  if (w_->current_instance_root_.empty())
    return p;

  engine::Instance inst = engine::Instance::from_root(w_->current_instance_root_);
  inst.read_toml();

  p.game_id = w_->current_game_id_;
  p.game_name =
      w_->current_game_name_.empty() ? w_->current_game_id_ : w_->current_game_name_;
  p.game_dir       = w_->current_game_dir_;
  p.instance_root  = w_->current_instance_root_;
  p.current_runner = inst.info().proton_runner;

  p.steam_appid = launch_steam_appid(inst.info(), w_->knowledge_);

  const engine::GameKnowledge empty_knowledge;
  const auto &knowledge = w_->knowledge_ ? *w_->knowledge_ : empty_knowledge;
  p.deploy_strategy = engine::effective_deploy_strategy(
      w_->current_instance_root_, knowledge, w_->current_game_id_);
  p.deploy_config =
      engine::deploy_config_for(w_->current_instance_root_, w_->current_game_dir_,
                                knowledge, w_->current_game_id_);
  if (!p.deploy_config.error.empty())
    return p;
  const auto current_entry = w_->right_panel_->exec_controls()->current_entry();
  p.selected_executable_is_windows =
      engine::is_windows_executable(current_entry.path.toStdString());
  for (const auto &value : current_entry.environment)
    p.executable_environment.push_back(value.toStdString());
  p.valid = true;
  return p;
}

void LaunchController::show_instance_options() {
  InstanceOptionsParams p = instance_options_params();
  if (!p.valid) {
    if (!p.deploy_config.error.empty()) {
      QMessageBox::warning(w_, tr("Instance Options"),
                           QString::fromStdString(p.deploy_config.error));
      return;
    }
    QMessageBox::information(w_, tr("Instance Options"),
                             tr("No instance is currently loaded."));
    return;
  }

  // Game-less instance (Workspace-wk8): Deploy Management would operate on
  // an empty game dir. Prompt up front so the panel is built with a valid
  // DeployConfig; canceling skips the dialog entirely.
  if (p.game_dir.empty() && !w_->prompt_for_game_path())
    return;
  if (p.game_dir.empty())
    p = instance_options_params();  // re-read with the freshly picked dir

  if (!p.valid) {
    QMessageBox::warning(w_, tr("Instance Options"),
                         QString::fromStdString(p.deploy_config.error));
    return;
  }

  ui::InstanceOptionsDialog dlg(
      w_->platform_, w_->plugin_loader_, p.game_id, p.game_name, p.game_dir,
      p.steam_appid, p.instance_root, p.current_runner, p.deploy_strategy,
      p.deploy_config, p.selected_executable_is_windows, p.executable_environment, w_);
  // The deploy management section must flush the deferred disable queue before
  // Force re-deploy / Remove, exactly like the launch path does (the deploy
  // reads on-disk sentinels, so queued toggles must be applied first).
  dlg.content()->set_flush_deferred_disable_queue([this]() {
    flush_deferred_disable_queue();
  });
  if (dlg.exec() == QDialog::Accepted) {
    const auto runner = dlg.selected_runner();
    if (runner == p.current_runner || p.instance_root != w_->current_instance_root_)
      return;
    auto updated = engine::Instance::from_root(p.instance_root);
    if (!updated.write_key("proton_runner", runner)) {
      ui::report_error(tr("Instance Options"), w_,
                       tr("Could not save or reload the Proton runner."));
      return;
    }
    w_->current_instance_ = std::move(updated);
  }
}

static engine::ProtonLaunchRequest proton_launch_request(
    const std::filesystem::path &root, const std::filesystem::path &game_dir,
    const engine::Platform *platform, const engine::GameKnowledge *knowledge) {
  engine::ProtonLaunchRequest request;
  if (root.empty())
    return request;
  request.platform = platform;
  request.game_dir = game_dir;

  engine::Instance inst = engine::Instance::from_root(root);
  if (inst.read_toml()) {
    request.runner_override = inst.info().proton_runner;
    request.steam_appid     = launch_steam_appid(inst.info(), knowledge);
    // Use only instance settings, never the manager's inherited prefix.
    std::filesystem::path compat;
    for (const auto &entry : inst.info().environment) {
      if (entry.starts_with("WINEPREFIX="))
        request.prefix = entry.substr(sizeof("WINEPREFIX=") - 1);
      if (entry.starts_with("STEAM_COMPAT_DATA_PATH="))
        compat = entry.substr(sizeof("STEAM_COMPAT_DATA_PATH=") - 1);
    }
    if (request.prefix.empty() && !compat.empty())
      request.prefix = compat / "pfx";
  }
  return request;
}

engine::ProtonToolRequest LaunchController::current_proton_request() const {
  return proton_launch_request(
      w_->current_instance_root_, w_->current_game_dir_, w_->platform_,
      w_->knowledge_);
}

void LaunchController::run_prefix_tool(const QStringList &args) {
  auto request = proton_launch_request(
      w_->current_instance_root_, w_->current_game_dir_, w_->platform_,
      w_->knowledge_);
  if (!engine::has_initialized_prefix(request)) {
    QMessageBox::information(
        w_, tr("Proton Tools"),
        tr("Select an initialized Wine prefix or run the game once through Proton."));
    return;
  }

  std::vector<std::string> argv;
  for (const auto &a : args)
    argv.push_back(a.toStdString());

  const auto result = engine::launch_proton_tool(request, argv);
  if (result.pid < 0)
    QMessageBox::warning(w_, tr("Proton Tools"), QString::fromStdString(result.error));
}

void LaunchController::run_exe_in_prefix() {
  auto request = proton_launch_request(
      w_->current_instance_root_, w_->current_game_dir_, w_->platform_,
      w_->knowledge_);
  if (!engine::has_initialized_prefix(request)) {
    QMessageBox::information(
        w_, tr("Proton Tools"),
        tr("Select an initialized Wine prefix or run the game once through Proton."));
    return;
  }

  const QString file = FileDialogMemory::get_open_file_name(
      "proton-run-exe", w_, tr("Run an .exe in this prefix"),
      QString::fromStdString(w_->current_game_dir_.string()),
      tr("Windows executables (*.exe *.EXE);;All files (*)"));
  if (file.isEmpty())
    return;

  const auto result = engine::launch_proton_exe(request, file.toStdString());
  if (result.pid < 0)
    ui::report_error(
        tr("Failed to run %1\n%2").arg(file, QString::fromStdString(result.error)), w_);
}

}  // namespace ui