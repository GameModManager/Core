#include "engine/pipeline/extract_stage.h"
#include "engine/pipeline/pipeline.h"
#include "engine/mod/meta/xml_util.h"
#include "engine/mod/model/mod.h"
#include "engine/mod/archive/archive_extractor.h"
#include "engine/mod/filetree/staging_layout.h"
#include "engine/mod/fomod/fomod_utils.h"
#include "engine/log/logger.h"
#include "engine/util/fs_utils.h"
#include "platform/platform.h"

#include <algorithm>
#include <fstream>
#include <regex>

namespace engine {

// Try to read a text file, return empty if missing
static std::string read_file_text(const std::filesystem::path &path) {
  std::ifstream f(path);
  if (!f)
    return {};
  return std::string((std::istreambuf_iterator<char>(f)),
                     std::istreambuf_iterator<char>());
}

bool ExtractStage::execute(Mod &mod, PipelineContext &ctx) {
  if (mod.files.empty() || mod.files[0].relative_path.empty()) {
    // Metadata-only mods (e.g. Steam Workshop already on disk) - nothing to extract
    if (mod.state == ModState::Downloaded) {
      mod.state = ModState::Extracted;
      return true;
    }
    ctx.error_message = "no archive path in the mod's files";
    Logger::instance().error("ExtractStage: no archive path in mod files");
    return false;
  }

  auto archive_path = std::filesystem::path(mod.files[0].relative_path);
  std::error_code ec;
  if (!std::filesystem::exists(archive_path, ec)) {
    ctx.error_message = "the archive " + path_to_utf8(archive_path) + " does not exist";
    Logger::instance().error("ExtractStage: archive not found: " +
                             path_to_utf8(archive_path));
    return false;
  }

  if (!std::filesystem::is_regular_file(archive_path, ec)) {
    ctx.error_message =
        "the archive " + path_to_utf8(archive_path) + " is not a regular file";
    return false;
  }
  if (!ctx.extraction_scratch.empty()) {
    ctx.error_message = "an extraction is already staged";
    return false;
  }

  // Keep scratch outside watched downloads when possible. Claim a fresh leaf
  // atomically, leaving stale directories and concurrent installs untouched.
  auto scratch_path = ctx.mods_dir.parent_path() / ".gmm_install_tmp";
  if (ctx.mods_dir.empty()) {
    scratch_path = archive_path.parent_path() / archive_path.stem();
    scratch_path += "_tmp";
  }
  const auto base = std::filesystem::absolute(scratch_path, ec);
  if (!ec)
    std::filesystem::create_directories(base.parent_path(), ec);
  auto staging_dir = base;
  for (int attempt = 1; !ec; ++attempt) {
    if (std::filesystem::create_directory(staging_dir, ec))
      break;
    if (ec && ec != std::errc::file_exists)
      break;
    if (attempt == 100) {
      ec = std::make_error_code(std::errc::file_exists);
      break;
    }
    ec.clear();
    staging_dir = base;
    staging_dir += "." + std::to_string(attempt);
  }
  if (ec) {
    ctx.error_message = "cannot create the staging directory " + path_to_utf8(staging_dir) +
                        ": " + (ec ? ec.message() : "all staging names in use");
    Logger::instance().error(ctx.error_message);
    return false;
  }
  ctx.scratch_matches = pin_directory(staging_dir);
  if (!ctx.scratch_matches) {
    ctx.error_message = "cannot verify staging directory " + path_to_utf8(staging_dir);
    return false;
  }
  ctx.extraction_scratch = staging_dir;
  staging_dir /= "payload";
  if (!std::filesystem::create_directory(staging_dir, ec)) {
    ctx.error_message = "cannot reserve staging payload " + path_to_utf8(staging_dir);
    ctx.cleanup_extraction_scratch();
    return false;
  }

  ctx.payload_matches = pin_directory(staging_dir);
  if (!ctx.owns_payload()) {
    ctx.error_message = "cannot verify staging payload " + path_to_utf8(staging_dir);
    ctx.cleanup_extraction_scratch();
    return false;
  }

  // Extract (with progress): the extractor sums the archive's uncompressed
  // size in a header pre-pass, then reports bytes written against it, so the
  // bar shows a real percent. A size that could not be determined (-1) falls
  // back to an indeterminate stage.
  std::vector<ExtractedFile> extracted;
  std::string extract_error;
  bool password_canceled = false;
  const std::string extract_status =
      "Extracting " + path_to_utf8(archive_path.filename()) + "…";
  const bool extracted_ok = ArchiveExtractor::extract(
      archive_path, staging_dir, extracted, extract_error,
      [&ctx, &extract_status](int64_t done, int64_t total) {
        if (!ctx.on_stage_progress)
          return;
        if (total <= 0) {
          ctx.on_stage_progress(-1, extract_status);
          return;
        }
        const int pct = static_cast<int>((std::min)(done, total) * 100 / total);
        ctx.on_stage_progress(std::clamp(pct, 0, 100), extract_status);
      },
      ctx.low_priority_extraction,
      [&ctx](const std::string &name, std::string &passphrase) {
        // Only an encrypted archive gets here, so a plain mod never asks. The
        // answer goes straight back to the reader; nothing keeps a copy of it.
        if (!ctx.passphrase_query_cb)
          return false;
        return ctx.passphrase_query_cb(name, passphrase);
      },
      &password_canceled);
  if (!extracted_ok) {
    // The user closed the password prompt. That is a cancel, not a failure:
    // the download keeps its state and the UI reports nothing, the same as
    // backing out of the overwrite or name dialogs.
    if (password_canceled) {
      ctx.canceled = true;
      Logger::instance().debug("ExtractStage: install canceled at the password prompt");
      ctx.cleanup_extraction_scratch();
      return false;
    }
    // The extractor's own diagnostic is the one thing the user can act on, so
    // it goes on the context for the UI to show - not just into the log.
    ctx.error_message = extract_error;
    Logger::instance().error("ExtractStage: extraction failed for " +
                             path_to_utf8(archive_path) + " into " + path_to_utf8(staging_dir) +
                             ": " + extract_error);
    ctx.cleanup_extraction_scratch();
    return false;
  }

  Logger::instance().debug("ExtractStage: extracted " +
                           std::to_string(extracted.size()) + " files to " +
                           path_to_utf8(staging_dir));

  // MO2's order (installerquick.cpp:93-141, then installermanual.cpp:103-121):
  // the silent peel and the silent repair run first and the layout dialog is
  // the LAST resort, asked only when neither produced a data directory. This is
  // the read-only half of the decision normalize_staging_root applies below, so
  // the question and the peel read one verdict and walk the tree once.
  const auto normalization_failed = [&]() {
    ctx.error_message = "Could not safely merge the extracted folders in " +
                        path_to_utf8(staging_dir);
    Logger::instance().error(ctx.error_message);
    ctx.cleanup_extraction_scratch();
    return false;
  };
  auto layout = analyze_staging_root(staging_dir, ctx.deploy_prefix, ctx.data_checker);
  if (layout.needs_review && ctx.layout_query_cb) {
    // The archive's own name, because the staging dir it extracted into is a
    // scratch path (".gmm_install_tmp") that means nothing to the user.
    auto decision = ctx.layout_query_cb(staging_dir, ctx.deploy_prefix,
                                        path_to_utf8(archive_path.filename()));
    if (decision.cancel) {
      // A cancel is not a failure and leaves nothing behind: the staging dir
      // was the only thing this stage created.
      ctx.canceled = true;
      Logger::instance().debug("ExtractStage: install canceled at the layout dialog");
      ctx.cleanup_extraction_scratch();
      return false;
    }
    // The subtree the user pointed at becomes the content root, peeled by the
    // same call the automatic path uses.
    layout = normalize_staging_root(staging_dir, ctx.deploy_prefix, ctx.data_checker,
                                    decision.data_root);
    if (layout.incomplete)
      return normalization_failed();
  }

  // Determine mod folder name and metadata
  // First try: if archive contains a top-level folder with metadata.xml, use that name
  // Second try: the game's declared data dir at the root means there is no
  //           wrapper and the archive stem names the mod
  // Third try: use common parent dir as the mod name
  // Fallback: use archive stem

  std::string mod_name;
  std::string mod_version;

  // Check for the game's metadata file at the top level of extracted content.
  // Only XML-metadata games (Isaac) derive the display name from it; for
  // MO2-style games the mod name comes from the folder structure below and
  // the archive stem - never from metadata.xml.
  if (!ctx.metadata_file.empty() && ctx.metadata_file != "meta.ini") {
    auto meta_xml = staging_dir / ctx.metadata_file;
    if (std::filesystem::exists(meta_xml)) {
      auto content = read_file_text(meta_xml);
      if (!content.empty()) {
        mod_name    = xml_find_tag(content, "name");
        mod_version = xml_find_tag(content, "version");
      }
    }
  }

  if (mod_name.empty()) {
    // Isaac-style games (deploy_include_mod_id=true) ship the mod's own
    // folder in the archive - the wrapper IS the mod name, so it is kept
    // as-is and used for naming, matching how GMM always handled them.
    if (ctx.deploy_include_mod_id) {
      // Whether the archive already holds its data at the top level (Isaac:
      // "resources"/"resources-dlc3") or wraps it in a mod folder is the GAME's
      // to answer, and the shared staging-layout decision answers it from the
      // declared allow-lists in ctx.data_checker. simple with an empty
      // peel_chain means the root itself looks like game data: no wrapper, so
      // the archive stem names the mod and nothing is moved. That is the same
      // verdict the layout dialog was decided on, above.
      if (layout.simple && layout.peel_chain.empty()) {
        mod_name = path_to_utf8(archive_path.stem());
        mod.id   = mod_name;
      }
      // If no name yet, check if extracted files have a common parent dir
      if (mod_name.empty() && !extracted.empty()) {
        std::string common_prefix;
        for (const auto &ef : extracted) {
          auto path = ef.dest_path;
          auto rel  = std::filesystem::relative(path, staging_dir);
          if (rel.empty())
            continue;
          auto first_component = path_to_utf8((*rel.begin()));
          if (common_prefix.empty()) {
            common_prefix = first_component;
          } else if (common_prefix != first_component) {
            common_prefix.clear();
            break;
          }
        }
        if (!common_prefix.empty()) {
          mod_name = common_prefix;
          mod.id   = mod_name;
          // Flatten: move staging/{prefix}/* → staging/ so
          // InstallStage doesn't double-nest
          auto prefix_dir = staging_dir / path_from_utf8(common_prefix);
          if (std::filesystem::is_directory(prefix_dir)) {
            std::error_code ec2;
            bool move_failed = false;
            for (auto &entry : std::filesystem::directory_iterator(prefix_dir)) {
              auto dest = staging_dir / entry.path().filename();
              ec2 = rename_no_replace(entry.path(), dest);
              if (ec2) {
                move_failed = true;
                break;
              }
            }
            if (!move_failed)
              std::filesystem::remove(prefix_dir, ec2);
            if (move_failed || ec2) {
              ctx.error_message = "could not flatten the extracted wrapper folder " +
                                  path_to_utf8(prefix_dir);
              Logger::instance().error(ctx.error_message);
              ctx.cleanup_extraction_scratch();
              return false;
            }
          }
        }
      }
    } else {
      // MO2-style games (Skyrim et al.): normalize the archive root so a
      // wrapper like "SKSE" is not stripped as if it were "Data", and a
      // lone "Data" wrapper gets unwrapped. FOMOD archives are skipped
      // (FomodStage owns them). The first peeled wrapper name is a better
      // name hint than the archive stem unless it's the data dir itself.
      auto normalized =
          normalize_staging_root(staging_dir, ctx.deploy_prefix, ctx.data_checker);
      if (normalized.incomplete)
        return normalization_failed();
      if (!normalized.fomod && !normalized.peeled_folder_hint.empty() &&
          !name_matches_ci(normalized.peeled_folder_hint, ctx.deploy_prefix)) {
        mod_name = normalized.peeled_folder_hint;
        mod.id   = mod_name;
      }
    }
  }

  if (mod_name.empty()) {
    mod_name = path_to_utf8(archive_path.stem());
    mod.id   = mod_name;
  }

  if (mod.name.empty())
    mod.name = mod_name;
  if (!mod_version.empty())
    mod.version = mod_version;

  // Store staging path - InstallStage will move to mods/
  ModFile staging_entry;
  staging_entry.relative_path = staging_dir.string();
  mod.files.push_back(staging_entry);

  mod.state = ModState::Extracted;
  return true;
}

}  // namespace engine
