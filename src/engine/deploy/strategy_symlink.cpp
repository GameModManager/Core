#include "engine/deploy/deploy_utils.h"
#include "engine/deploy/symlink.h"

#include <filesystem>

namespace Deploy {

Symlink::Symlink(bool case_sensitive) : case_sensitive_(case_sensitive) {}

bool Symlink::deploy(const std::filesystem::path &source,
                     const std::filesystem::path &target) {
  std::error_code ec;
  const std::filesystem::path merged =
      case_sensitive_ ? target : engine::resolve_deploy_target_ci(target);

  // Replace an existing symlink or regular file at the target. A real
  // DIRECTORY is never removed here (the old remove_all() would delete a whole
  // game/user folder because a mod ships a file with the same name); the caller
  // backs up originals first, and a directory in the way is a conflict.
  const auto st = std::filesystem::symlink_status(merged, ec);
  if (std::filesystem::is_directory(st))
    return false;
  if (std::filesystem::exists(st)) {
    std::filesystem::remove(merged, ec);
    if (ec)
      return false;
  }

  // Create parent directories
  std::filesystem::create_directories(merged.parent_path(), ec);

  // Executables and scripts must be REAL files, not symlinks: they resolve
  // siblings relative to their own location, and a symlink resolves through
  // to the mod folder (so skse64_loader.exe would look for SkyrimSE.exe in
  // the mod folder). Same contract as OverlayFsDeploy.
  if (engine::is_executable_binary(source)) {
    std::filesystem::copy_file(source, merged,
                               std::filesystem::copy_options::overwrite_existing, ec);
    if (ec)
      return false;
    std::error_code perm_ec;
    auto perms = std::filesystem::status(merged, perm_ec).permissions();
    if (!perm_ec &&
        (perms & std::filesystem::perms::owner_exec) == std::filesystem::perms::none) {
      std::filesystem::permissions(merged,
                                   perms | std::filesystem::perms::owner_exec |
                                       std::filesystem::perms::group_exec |
                                       std::filesystem::perms::others_exec,
                                   perm_ec);
    }
    return !perm_ec;
  }

  std::filesystem::create_symlink(source, merged, ec);
  return !ec;
}

bool Symlink::remove(const std::filesystem::path &target) {
  std::error_code ec;
  if (std::filesystem::is_symlink(target)) {
    std::filesystem::remove(target, ec);
    return !ec;
  }
  return false;
}

}  // namespace Deploy
