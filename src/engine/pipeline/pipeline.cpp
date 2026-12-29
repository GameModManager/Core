#include "engine/pipeline/pipeline.h"

#include "engine/trace/trace_recorder.h"
#include "engine/util/fs_utils.h"
#include "engine/log/logger.h"

#include <exception>

namespace engine {

bool PipelineContext::owns_payload() const {
  return scratch_matches && scratch_matches(extraction_scratch) &&
         payload_matches && payload_matches(extraction_scratch / "payload");
}

bool PipelineContext::cleanup_extraction_scratch() {
  if (extraction_scratch.empty())
    return true;
  std::error_code ec;
  if (!scratch_matches) {
    // Standalone stages can register their own single cleanup tree.
    if (!payload_matches || payload_matches(extraction_scratch))
      std::filesystem::remove_all(extraction_scratch, ec);
    else
      ec = std::make_error_code(std::errc::state_not_recoverable);
  } else {
    // Never recursively sweep siblings or a replacement left after a move.
    if (payload_matches) {
      if (owns_payload())
        std::filesystem::remove_all(extraction_scratch / "payload", ec);
      else
        ec = std::make_error_code(std::errc::state_not_recoverable);
    }
    if (!ec && scratch_matches(extraction_scratch))
      std::filesystem::remove(extraction_scratch, ec);
    else if (!ec)
      ec = std::make_error_code(std::errc::state_not_recoverable);
  }
  payload_matches = {};
  scratch_matches = {};
  if (ec) {
    canceled = false;
    if (!error_message.empty())
      error_message += ". ";
    error_message += "cannot remove staging directory " +
                     path_to_utf8(extraction_scratch) + ": " + ec.message();
    Logger::instance().error(error_message);
  }
  extraction_scratch.clear();
  return !ec;
}

void Pipeline::set_context(PipelineContext ctx) {
  ctx_ = std::move(ctx);
}

void Pipeline::add_stage(std::unique_ptr<Stage> stage) {
  stages_.push_back(std::move(stage));
}

PipelineResult Pipeline::run(Mod &mod) {
  // The context is reused across installs (the pipeline worker lives for the
  // whole session), so per-install state must never leak from one mod into
  // the next. Without this reset, FomodStage's choices from the previous
  // genuine FOMOD install were persisted into every later non-FOMOD mod's
  // meta.ini ([fomod] choices on archives with no fomod dir).
  ctx_.extraction_scratch.clear();
  ctx_.scratch_matches = {};
  ctx_.payload_matches = {};
  struct ScratchCleanup {
    PipelineContext &ctx;
    ~ScratchCleanup() { ctx.cleanup_extraction_scratch(); }
  } cleanup{ctx_};

  ctx_.fomod_detected = false;
  ctx_.installer_handled = false;
  ctx_.fomod_choices_json.clear();
  ctx_.installed_mod_folder.clear();
  ctx_.replaced_archive.clear();
  ctx_.canceled = false;
  ctx_.error_message.clear();

  auto &trace = TraceRecorder::instance();
  trace.begin_flow(flow_id_);

  for (auto &stage : stages_) {
    auto name = stage->name();
    if (name.empty())
      name = "?";
    trace.begin_stage(flow_id_, name);

    // A throwing stage may not have populated mod.files yet. Never infer
    // cleanup ownership from its input paths on this exit.
    const auto stage_exception = [&](const std::string &reason) {
      ctx_.error_message = name + " failed: " + reason;
      trace.end_stage(flow_id_, false, ctx_.error_message);
      trace.end_flow(flow_id_, false, "Pipeline stopped at " + name);
      return PipelineResult::Failed;
    };
    bool ok = false;
    try {
      ok = stage->execute(mod, ctx_);
    } catch (const std::exception &error) {
      return stage_exception(error.what());
    } catch (...) {
      return stage_exception("unexpected error");
    }
    if (!ok) {
      ctx_.cleanup_extraction_scratch();
      if (ctx_.canceled) {
        trace.end_stage(flow_id_, false, "Canceled by user");
        trace.end_flow(flow_id_, false, "Pipeline canceled at " + name);
      } else {
        trace.end_stage(flow_id_, false, "Stage failed");
        trace.end_flow(flow_id_, false, "Pipeline stopped at " + name);
      }
      return ctx_.canceled ? PipelineResult::Canceled : PipelineResult::Failed;
    }
    trace.end_stage(flow_id_, true, stage->condition());
  }

  if (!ctx_.cleanup_extraction_scratch()) {
    trace.end_flow(flow_id_, false, ctx_.error_message);
    return PipelineResult::Failed;
  }
  trace.end_flow(flow_id_, true);
  return PipelineResult::Success;
}

}  // namespace engine
