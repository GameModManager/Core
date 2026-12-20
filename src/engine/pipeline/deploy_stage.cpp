#include "engine/pipeline/deploy_stage.h"
#include "engine/log/logger.h"
#include "engine/pipeline/pipeline.h"

namespace engine {

bool DeployStage::execute(Mod &mod, PipelineContext &ctx) {
  if (!ctx.deploy_strategy) {
    Logger::instance().warn("DeployStage: no deploy strategy configured, skipping");
    mod.state = ModState::Deployed;
    return true;
  }

  // This stage has no deployment ledger for tracking ownership and rollback.
  ctx.error_message = "Deployment requires file ownership tracking. "
                      "Use the instance deployment workflow.";
  Logger::instance().error("DeployStage: " + ctx.error_message);
  return false;
}

}  // namespace engine
