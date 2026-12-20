#pragma once

#include "engine/pipeline/stage.h"

#include <filesystem>
#include <string>
#include <vector>

namespace engine {

class ConflictIndex;

class SyncStage : public Stage {
public:
  bool execute(Mod &mod, PipelineContext &ctx) override;

  // Compatibility only. A conflict index cannot distinguish base game files
  // from runtime output. Returns an empty list without touching either tree.
  [[nodiscard]] static std::vector<std::string>
  capture_overwrite_files(const std::filesystem::path &game_dir,
                          const std::filesystem::path &overwrite_dir,
                          const ConflictIndex &conflict_index);
};

}  // namespace engine
