#pragma once

#include <filesystem>
#include <functional>
#include <string>

#include "engine/update/self_updater.h"

namespace engine::update {

struct VerifiedDownload {
  bool ok = false;
  std::string error_message;
  // Private 0700 staging directory holding `file`; the caller removes it
  // (remove_all) when the installation is finished or abandoned.
  std::filesystem::path staging_dir;
  std::filesystem::path file;
};

// The one place an update asset is fetched: downloads info.download_url into a
// fresh private directory, downloads info.signature_url and verifies the file
// against the compiled-in Ed25519 key. Nothing unverified is ever returned as
// ok, and a failed or unsigned update leaves no staged files behind.
VerifiedDownload download_verified_update(const UpdateInfo &info,
                                          const std::string &file_name,
                                          std::function<void(float)> progress_cb = {});

}  // namespace engine::update
