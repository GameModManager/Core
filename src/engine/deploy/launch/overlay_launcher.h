#pragma once

#include <cstdint>
#include <filesystem>
#include <string>
#include <vector>

#include "engine/deploy/launch/bind_mount.h"

namespace engine {

// Linux-specific: launches a process inside an OverlayFS mount so every file
// it writes lands directly in the upper directory (Overwrite) instead of the
// real game directory.  Uses unprivileged mount namespace + user namespace.
// Falls back to -1 if overlay isn't available - caller should handle the fallback.
class OverlayFsLauncher {
public:
  // Check whether unprivileged overlay mounts are supported.  When
  // upper_dir is non-empty, additionally probes that the filesystem
  // containing upper_dir supports user xattrs (required by overlay).
  static bool is_supported(const std::filesystem::path &upper_dir = {});

  // Remove overlayfs bookkeeping from an upper dir that is NOT mounted: the
  // whiteouts (0:0 character devices) a deleted lower file leaves, and the
  // opaque and redirect markers a recreated or renamed folder gets. Left in
  // Overwrite they hide the mods' files in every later launch and show up as
  // device nodes in the Overwrite folder. Real files stay. Returns how many
  // entries were removed; never follows symlinks.
  static std::size_t strip_markers(const std::filesystem::path &upper_dir);

  // Launch executable (and optional args) inside an overlay where game_dir is
  // lower (r/o) and upper_dir captures all writes.  Returns child PID or -1 on
  // failure.  After the process exits, upper_dir will contain every file the
  // process wrote - no post-hoc scanning needed.  The mount namespace
  // disappears automatically when the last child process exits.
  //
  // When extra_lowerdirs is non-empty, these directories are layered on top of
  // game_dir as additional read-only overlay layers (first = highest priority).
  // This enables mod deployment without touching game_dir - deploy symlinks
  // into a staging dir and pass it as an extra lowerdir.
  //
  // bind_mounts add real bind mounts inside the same mount namespace (e.g. the
  // per-profile local-saves dir over the game-facing My Games __MO_Saves
  // folder, or a profile's Plugins.txt over the prefix's), so the game sees
  // one path but reads and writes another. Sources and targets must exist on
  // the host; failure aborts the overlay child.
  static int64_t launch(const std::filesystem::path &executable,
                        const std::filesystem::path &game_dir,
                        const std::filesystem::path &upper_dir,
                        const std::vector<std::string> &args                      = {},
                        const std::vector<std::filesystem::path> &extra_lowerdirs = {},
                        const std::vector<BindMount> &bind_mounts                 = {},
                        const std::filesystem::path &cwd                          = {});

  static int64_t launch(const std::filesystem::path &executable,
                        const std::filesystem::path &game_dir,
                        const std::filesystem::path &upper_dir,
                        const std::vector<std::string> &args,
                        const std::vector<std::filesystem::path> &extra_lowerdirs,
                        const std::vector<BindMount> &bind_mounts,
                        const std::filesystem::path &cwd,
                        const std::filesystem::path &cache_dir);

  // Poll whether a launch()-ed process has exited (non-blocking).
  // Returns true if the process is gone.
  static bool has_exited(int64_t pid);
};

}  // namespace engine
