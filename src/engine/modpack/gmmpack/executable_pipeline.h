#pragma once

// Metadata and output capture for pack-declared executables. Running tools
// or exporting launch commands is disabled pending consent and launcher support.

#include <filesystem>
#include <string>
#include <vector>

#include "engine/util/process_utils.h"
#include "engine/deploy/launch/launcher.h"
#include "engine/modpack/gmmpack/types.h"

namespace engine::gmmpack {

// OS key used by platform.<os> blocks. Compile-time host value.
std::string host_os_name();  // "linux" | "macos" | "windows"

// Checked paths are a snapshot, never authorization to execute.
struct ResolvedExecutable {
  ExecutableEntry entry;
  std::filesystem::path executable_path;
  std::filesystem::path working_dir;     // exe parent dir when workingDir empty
  std::filesystem::path output_dir;      // empty when no output.path declared
  std::vector<std::string> argv;         // [exe, ...arguments, [argName out]]?
  std::vector<std::string> environment;  // empty until an environment policy exists
};

// Base envVars + platform.<os>.envVars (additive, OS wins on conflict),
// returned as sorted "K=V" entries for metadata inspection only.
std::vector<std::string> merged_environment(const ExecutableEntry &entry,
                                            const std::string &os);

// Resolve all entries against an absolute canonical installed-mods root.
// Return an empty vector on any invalid selection, path or override.
std::vector<ResolvedExecutable>
resolve_executables(const Gmmpack &pack, const std::filesystem::path &mods_root,
                    const std::string &os = host_os_name());

// Topological order over the shared mod+executable id-space honoring
// rules[]: before (from first), after/requires (to/dependency first).
// Unknown ids and conflicts contribute no edges. Unconstrained ids keep
// pack order. has_cycle is set when rules contradict; order then falls
// back to pack order for the cyclic remainder.
struct RunOrder {
  std::vector<std::string> ids;
  bool has_cycle = false;
};

RunOrder order_for_run(const std::vector<std::string> &ids,
                       const std::vector<ManifestRule> &rules);

// Setup executables due to auto-run, in run order. Launcher-role entries
// are never included - registering them as Play exes is not running them.
std::vector<std::string> setup_auto_run_ids(const Gmmpack &pack, const RunOrder &order);

// Stable (cross-run, cross-platform) hash of an executable's modset inputs.
// Inputs are "modId:version"-style tokens; sorted internally so callers
// need not pre-sort. FNV-1a: change detection only, not cryptographic.
std::string modset_input_hash(const std::vector<std::string> &inputs);

// True when a setup executable must re-fire: opted into rerunOnModsetChange
// and the current inputs differ from the last run's recorded hash. A first
// install (empty last hash) is covered by setup_auto_run_ids, not here.
bool exe_rerun_due(const ExecutableEntry &entry, const std::string &current_hash,
                   const std::string &last_hash);

// Always reports failure. Never changes permissions or starts a process.
CapturedProcess run_executable(const ResolvedExecutable &resolved);

// No output or inPlace is a no-op. Synthetic capture publishes only to a
// new destination, preserving the original output and every existing mod.
struct CaptureResult {
  bool ok = false;
  std::string error;
};

CaptureResult capture_exe_output(const ResolvedExecutable &resolved,
                                 const std::filesystem::path &mods_root);

// Always returns empty parameters while pack launches are disabled.
LaunchParams to_launch_params(const ResolvedExecutable &resolved);

}  // namespace engine::gmmpack
