#include "engine/instance/instance_lock.h"
#include "cli/headless_launcher.h"

#include "engine/instance/instance_utils.h"
#include "engine/deploy/launch/launcher.h"
#include "engine/log/logger.h"
#include "engine/game/detect/mod_scanner.h"
#include "engine/game/esp/plugin_database.h"
#include "engine/game/registry/game_knowledge.h"
#include "engine/mod/overwrite/overwrite_utils.h"
#include "engine/profile/profile.h"
#include "engine/profile/profile_creation.h"
#include "platform/platform.h"

#include <chrono>
#include <filesystem>
#include <map>
#include <thread>

namespace fs = std::filesystem;

namespace cli {

namespace {

  bool reconcile_profile(const HeadlessLauncher::Config &cfg,
                         const engine::Instance &inst, const std::string &name) {
    if (!cfg.knowledge || cfg.game_id.empty() || cfg.instance_root.empty())
      return true;
    const auto dir = inst.path_for(engine::InstanceKind::Profiles) / name;
    // A legacy instance without a profile still deploys its disk state.
    if (!fs::exists(dir))
      return cfg.profile.empty() && inst.info().active_profile.empty();
    if (!fs::is_directory(dir) || fs::is_symlink(dir))
      return false;
    if (!fs::exists(dir / "modlist.txt"))
      return cfg.profile.empty() && inst.info().active_profile.empty();

    // Match the GUI scan. External content takes precedence over an
    // instance metadata stub. Never build a write path from modlist text.
    struct InstalledMod {
      fs::path folder;
      bool missing_source;
    };
    std::map<std::string, InstalledMod> folders;
    const auto scan = [&](const fs::path &root) {
      if (root.empty() || !fs::exists(root))
        return;
      for (const auto &mod : engine::ModScanner::scan_dir(*cfg.knowledge, cfg.game_id,
                                                         root)) {
        const auto &id = mod.folder_name;
        if (mod.is_game_native || mod.is_separator || mod.is_overwrite ||
            id == "MERGED" || id == ".merged" || id == "Overwrite")
          continue;
        folders[id] = {root / id, mod.mirror_source_missing};
      }
    };
    const auto mods = inst.path_for(engine::InstanceKind::Mods);
    scan(mods);
    const auto external = engine::resolve_game_mods_dir(
        cfg.game_id, cfg.game_dir, *cfg.knowledge, inst.info().game_mods_dir.string());
    if (external != mods)
      scan(external);

    std::vector<std::string> ids;
    for (const auto &entry : folders)
      ids.push_back(entry.first);
    engine::profile::ProfileManager profile(dir);
    profile.load_for_launch(ids);
    if (!profile.modlist_ready())
      return false;
    if (engine::PluginDb::default_profile_trusts_disk(*cfg.knowledge, cfg.game_id,
                                                      profile.name()))
      return true;
    for (const auto &entry : profile.mods()) {
      const auto it = folders.find(entry.mod_id);
      if (entry.foreign || it == folders.end())
        continue;
      const auto reason = engine::PluginDb::reconcile_mod_sentinel(
          *cfg.knowledge, cfg.game_id, it->second.folder,
          entry.enabled && !it->second.missing_source);
      if (!reason.empty()) {
        engine::Logger::instance().error(reason);
        return false;
      }
    }
    return true;
  }

}  // namespace

HeadlessLauncher::HeadlessLauncher(const Config &config, engine::Platform *platform)
    : config_(config), platform_(platform) {}

std::vector<std::string>
filter_valid_env_entries(const std::vector<std::string> &entries) {
  std::vector<std::string> kept;
  kept.reserve(entries.size());
  for (const auto &entry : entries) {
    const auto eq = entry.find('=');
    if (eq == std::string::npos || eq == 0) {
      engine::Logger::instance().warn(
          "Headless: ignoring malformed --env entry (want KEY=VALUE): " + entry);
      continue;
    }
    kept.push_back(entry);
  }
  return kept;
}

engine::LaunchPrepRequest build_launch_request(const HeadlessLauncher::Config &config) {
  engine::LaunchPrepRequest req;
  req.instance_root  = config.instance_root;
  req.game_dir       = config.game_dir;
  req.executable     = config.executable;
  req.knowledge      = config.knowledge ? *config.knowledge : engine::GameKnowledge();
  req.game_id        = config.game_id;
  req.steam_appid    = config.steam_appid;
  req.knowledge.set(req.game_id, "steam_appid", std::to_string(req.steam_appid));
  req.is_windows_exe = config.is_windows_exe;
  req.profile_name = config.profile;
  req.local_saves_enabled = config.local_saves_enabled;
  req.plugin_profile = config.profile;
  req.plugin_settings = engine::PluginDb::discovery_settings(
      req.knowledge, req.game_id, config.force_core_files);

  // GUI parity default: the instance.toml executables entry for this binary.
  const auto entry = engine::lookup_executable_launch_config(
      config.instance_root, config.game_dir, config.executable);
  if (entry.found) {
    if (!config.args_set)
      req.argument_error = entry.argument_error;
    req.args        = entry.args;
    req.environment = entry.environment;
    req.cwd         = entry.cwd;
  }
  // Explicit CLI flags win per field (documented in --help).
  if (config.args_set)
    req.args = config.args;
  if (config.environment_set)
    req.environment = config.environment;
  if (config.cwd_set)
    req.cwd = engine::resolve_launch_cwd(config.game_dir, config.cwd.string());

  // A broken cwd downgrades to game_dir inside the launcher rather than
  // erroring - warn here so a headless typo is visible instead of silent.
  if (!req.cwd.empty()) {
    std::error_code ec;
    if (!fs::is_directory(req.cwd, ec)) {
      engine::Logger::instance().warn("Headless: working directory '" +
                                      req.cwd.string() +
                                      "' is not a directory - launching in game_dir");
    }
  }
  return req;
}

bool HeadlessLauncher::poll_for_exit(int64_t pid, int &status) {
  return engine::poll_process_exit(pid, status);
}

void HeadlessLauncher::kill_process(int64_t pid) {
  engine::terminate_process(pid);
}

HeadlessLauncher::StartedLaunch HeadlessLauncher::start() {
  StartedLaunch started;
  engine::Logger::instance().enable_console();
  engine::Logger::instance().debug("GameModManager - headless launch");
  engine::Logger::instance().debug("  game_dir: " + config_.game_dir.string());
  engine::Logger::instance().debug("  instance_root: " +
                                   config_.instance_root.string());
  engine::Logger::instance().debug(
      "  appid: " + std::to_string(config_.steam_appid) +
      "  windows: " + (config_.is_windows_exe ? "yes" : "no"));

  // No pre-check here: the executable may only exist in the merged view
  // (deployed into .gmm_staging). prepare_launch_params populates staging;
  // do_launch then validates reachability and fails with a log line.

  // Build launch params through the shared workflow (same as GUI "Run" path).
  // Per-executable args/env/cwd ride along: the instance.toml executables
  // entry by default, explicit CLI flags on top (see build_launch_request).
  // Both platform assignments are load-bearing and mirror the GUI Run path
  // (launch_controller.cpp): req.platform feeds prepare-time resolution
  // (local saves), lparams.platform feeds launch-time Proton/runtime use -
  // prepare_launch_params does not propagate one to the other.
  engine::Instance inst = engine::Instance::from_root(config_.instance_root);
  if (!config_.instance_root.empty() && !inst.read_toml()) {
    engine::Logger::instance().error("Headless: cannot read instance.toml");
    return started;
  }
  std::string active_profile = config_.profile.empty() ? inst.info().active_profile
                                                        : config_.profile;
  if (active_profile.empty())
    active_profile = engine::PluginDb::Database::kDefaultProfile;
  try {
    // Applying a profile rewrites instance state, so it takes the instance
    // lock too. It is released before prepare_launch_params, which takes its
    // own for the deploy.
    std::string busy_reason;
    auto profile_lock =
        engine::InstanceLock::acquire(config_.instance_root, 5000, &busy_reason);
    if (!profile_lock) {
      engine::Logger::instance().error("Headless: launch blocked: " + busy_reason);
      return started;
    }
    if (!engine::profile::is_valid_profile_name(active_profile) ||
        fs::path(active_profile).has_root_path() ||
        !reconcile_profile(config_, inst, active_profile)) {
      engine::Logger::instance().error("Headless: cannot apply profile " +
                                       active_profile);
      return started;
    }
  } catch (const fs::filesystem_error &e) {
    engine::Logger::instance().error(e.what());
    return started;
  }
  auto req     = build_launch_request(config_);
  req.profile_name = active_profile;
  req.platform = platform_;
  auto lparams = engine::prepare_launch_params(req);
  if (lparams.launch_blocked) {
    // Same stop the GUI applies: the prepared params describe a wrong or empty
    // target (missing game dir, unreadable instance.toml, deploy refused).
    engine::Logger::instance().error("Headless: launch blocked: " +
                                     lparams.launch_block_reason);
    return started;
  }
  if (!lparams.args.empty()) {
    std::string joined;
    for (const auto &a : lparams.args) {
      if (!joined.empty())
        joined += " ";
      // Quote tokens containing whitespace so the debug line round-trips
      // unambiguously; bare tokens stay bare.
      if (a.find_first_of(" \t\"") != std::string::npos)
        joined += "\"" + a + "\"";
      else
        joined += a;
    }
    engine::Logger::instance().debug("  args: " + joined);
  }
  if (!lparams.environment.empty()) {
    engine::Logger::instance().debug(
        "  env: " + std::to_string(lparams.environment.size()) + " override(s)");
  }
  if (!lparams.cwd.empty())
    engine::Logger::instance().debug("  cwd: " + lparams.cwd.string());
  lparams.platform = platform_;

  std::string plugin_error;
  if (lparams.plugin_order && !lparams.plugin_order->commit(plugin_error)) {
    plugin_error += lparams.rollback_local_saves();
    engine::Logger::instance().error("Headless: launch blocked: " + plugin_error);
    return started;
  }

  started.launch_time = fs::file_time_type::clock::now();
  auto result         = engine::launch_game(lparams);

  if (result.pid <= 0) {
    if (result.ownership_uncertain) {
      started.recovery = result.error;
      engine::Logger::instance().error("Headless: launch unconfirmed. " + started.recovery);
      return started;
    }
    engine::Logger::instance().error("Headless: failed to launch game" +
                                     (result.error.empty() ? std::string()
                                                           : ": " + result.error));
    return started;
  }

  started.overlay_launched = result.overlay_launched;
  started.pid              = result.pid;
  started.cgroup_path      = result.cgroup_path;
  started.params           = std::move(lparams);
  started.case_insensitive =
      config_.knowledge &&
      config_.knowledge->get(config_.game_id, "case_sensitive", "true") == "false";

  engine::Logger::instance().info(
      "Headless: game launched (pid=" + std::to_string(result.pid) + ")");
  return started;
}

int HeadlessLauncher::finish(const StartedLaunch &started,
                             std::optional<int> polled_status) {
  if (!started.recovery.empty())
    return 1;
  const auto unconfirmed = [&started] {
    std::string message = "Cannot verify game exit. Skipping capture. Close the game "
                          "and all helpers manually before restarting GMM.";
    if (started.params.overlay_staging)
      message += "\nStaging retained at " + started.params.overlay_staging->root().string();
    if (started.overlay_launched)
      message += "\nOutput retained at " + started.params.overwrite_dir.string();
    engine::Logger::instance().error(message);
    return 1;
  };
  int status = polled_status.value_or(-1);
  if (!polled_status && engine::uses_launch_supervisor) {
    for (;;) {
      const auto supervisor = engine::supervisor_state(started.pid);
      if (supervisor == engine::SupervisorState::Running) {
        std::this_thread::sleep_for(std::chrono::milliseconds(500));
        continue;
      }
      const auto members = engine::session_membership(supervisor, {started.cgroup_path});
      if (members == engine::Membership::Unknown)
        return unconfirmed();
      if (members == engine::Membership::Empty && poll_for_exit(started.pid, status))
        break;
      std::this_thread::sleep_for(std::chrono::milliseconds(500));
    }
  } else if (!polled_status) {
    status = engine::wait_process_exit(started.pid);
  }
  if (engine::uses_launch_supervisor && status < 0)
    return unconfirmed();
  // Remove the launch cgroup now that every process has exited (best-effort;
  // empty cgroup v2 dirs otherwise accumulate).
  engine::cgroup_remove({started.cgroup_path});

  engine::Logger::instance().info(
      "Headless: game exited, waiting 3s for delayed writes");
  std::this_thread::sleep_for(std::chrono::seconds(3));

  // Headless launches have no private capture directory. Never normalize
  // shared Overwrite, which can contain unrelated pre-existing files.
  // Redirected writes are already in the upperdir. Plain launches have no
  // record of the files they wrote, so leave the game directory untouched.
  if (started.params.overlay_staging && !started.params.overlay_staging->cleanup())
    return 1;
  engine::Logger::instance().debug("Headless: done");
  const int code = engine::process_exit_code(status, /*include_signal=*/false);
  return code < 0 ? 1 : code;
}

int HeadlessLauncher::run() {
  const auto started = start();
  if (started.pid <= 0)
    return 3;
  return finish(started);
}

}  // namespace cli
