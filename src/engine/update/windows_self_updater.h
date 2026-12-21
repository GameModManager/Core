#pragma once

#include "engine/update/self_updater.h"

namespace engine::update {

// Update checks remain available. Automatic installation is unsupported.
class WindowsSelfUpdater : public SelfUpdater {
public:
  UpdateInfo check_for_update() override;
  InstallResult
  install_update(const UpdateInfo &info,
                 std::function<void(float progress)> progress_cb) override;
  void restart() override;
  bool can_install(const UpdateInfo &) const override { return false; }
};

}  // namespace engine::update
