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

  // Per-file callers have no ownership proof. Only the ledger-aware deploy
  // may displace a target. Even a dangling link occupies the destination.
  if (std::filesystem::symlink_status(merged, ec).type() !=
      std::filesystem::file_type::not_found)
    return false;
  std::filesystem::create_directories(merged.parent_path(), ec);
  if (ec)
    return false;

  // Executables and scripts must be REAL files, not symlinks: they resolve
  // siblings relative to their own location, and a symlink resolves through
  // to the mod folder (so skse64_loader.exe would look for SkyrimSE.exe in
  // the mod folder). Same contract as OverlayFsDeploy.
  if (engine::is_executable_binary(source)) {
    std::filesystem::copy_file(source, merged,
                               std::filesystem::copy_options::none, ec);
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
