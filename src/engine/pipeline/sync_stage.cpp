#include "engine/pipeline/sync_stage.h"
#include "engine/log/logger.h"

namespace engine {

bool SyncStage::execute(Mod &, PipelineContext &) {
  // Per-mod sync is a no-op.
  return true;
}

std::vector<std::string>
SyncStage::capture_overwrite_files(const std::filesystem::path &,
                                   const std::filesystem::path &,
                                   const ConflictIndex &) {
  Logger::instance().warn(
      "Overwrite capture disabled: no baseline to identify runtime changes");
  return {};
}

}  // namespace engine
