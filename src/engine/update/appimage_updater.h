#pragma once

#include <filesystem>

#include "engine/update/self_updater.h"

namespace engine::update {

// Update checks remain available. Automatic installation is unsupported.
class AppImageUpdater : public SelfUpdater {
public:
  UpdateInfo check_for_update() override;
  InstallResult
  install_update(const UpdateInfo &info,
                 std::function<void(float progress)> progress_cb) override;
  void restart() override;

private:
  std::filesystem::path installed_image_;  // set by a successful install
};

}  // namespace engine::update
