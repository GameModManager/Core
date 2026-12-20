#pragma once

#include <cstdint>
#include <filesystem>
#include <string>
#include <vector>

namespace engine {

class Platform;

// Per-instance context for running wine/protontricks tools against a game's
// Proton prefix. All discovery goes through `platform`; when `steam_appid` is
// non-zero the tool runs inside that game's prefix.
struct ProtonToolRequest {
  const Platform *platform = nullptr;
  uint32_t steam_appid     = 0;
  std::filesystem::path game_dir;
  // Selected runner (display name or absolute path to a `proton` script).
  // Empty = automatic.
  std::string runner_override;
};

// Preserve the layout of the existing PID-only API's request.
struct ProtonLaunchRequest : ProtonToolRequest {
  // Explicit absolute Wine prefix, including for non-Steam instances.
  std::filesystem::path prefix;
};

struct ProtonToolResult {
  int64_t pid = -1;
  std::string error;
};

bool proton_tools_supported();
bool has_initialized_prefix(const ProtonLaunchRequest &request);

ProtonToolResult launch_proton_tool(const ProtonLaunchRequest &request,
                                    const std::vector<std::string> &args);
ProtonToolResult launch_proton_exe(const ProtonLaunchRequest &request,
                                   const std::filesystem::path &exe,
                                   const std::vector<std::string> &args = {});

// PID-only entry points retained for callers that do not need diagnostics.
// Run a Wine builtin or winetricks command against an initialized prefix.
// `args` may be a category verb (`dlls` - opens the "Install a Windows DLL or
// component" picker), a wine builtin (`winecfg`, `regedit`), an install verb
// (`vcrun2022`, ...), or empty (winetricks main GUI).
// Returns the child PID, or -1 on failure.
int64_t run_proton_tool(const ProtonToolRequest &request,
                        const std::vector<std::string> &args);

// Run an arbitrary Windows executable inside the game's prefix, detached.
// `args` are appended after the exe path on the Wine/Proton command line.
// Returns the child PID, or -1 on failure.
int64_t run_proton_exe(const ProtonToolRequest &request,
                       const std::filesystem::path &exe,
                       const std::vector<std::string> &args = {});

// True when something on this machine can configure/install packages in a
// Proton prefix (protontricks, or winetricks + wine/Proton). Used by the UI
// to warn before offering install actions.
bool proton_tooling_available(const ProtonToolRequest &request);

// Resolve a per-instance runner override to an absolute `proton` script path.
// Automatic selection when the override is empty.
std::filesystem::path resolve_proton_runner(const ProtonToolRequest &request);

}  // namespace engine
