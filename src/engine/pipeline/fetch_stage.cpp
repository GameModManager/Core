#include "engine/pipeline/fetch_stage.h"
#include "engine/pipeline/pipeline.h"
#include "engine/mod/model/mod.h"
#include "engine/source/registry.h"
#include "engine/source/nexus/provider.h"
#include "engine/instance/instance.h"
#include "engine/log/logger.h"
#include "engine/source/update_policy.h"
#include "engine/uri/modl/provider.h"
#include "engine/util/fs_utils.h"
#include "platform/platform.h"

#include <QString>
#include <optional>
#include <set>
#include <sstream>

namespace engine {

namespace {
std::mutex reservations_mutex;
std::set<std::string> reserved_paths;
}  // namespace

bool DownloadReservation::reserve(const std::filesystem::path &archive) {
  std::error_code ec;
  const auto dir = std::filesystem::canonical(archive.parent_path(), ec);
  if (ec)
    return false;
  const auto path = dir / archive.filename();
  // Match the Downloads tab's treatment of case and Unicode aliases.
  const auto key = QString::fromStdString(path_to_utf8(path))
                       .normalized(QString::NormalizationForm_C)
                       .toCaseFolded()
                       .toStdString();
  std::lock_guard lock(reservations_mutex);
  if (!key_.empty())
    return archive_ == path;
  if (reserved_paths.contains(key) || reserved_paths.contains(key + ".unfinished"))
    return false;
  archive_ = path;
  key_ = key;
  reserved_paths.insert(key);
  reserved_paths.insert(key + ".unfinished");
  return true;
}

bool DownloadReservation::can_remove(const std::filesystem::path &archive) {
  // Cleanup must never acquire a previously rejected claim or remove a
  // partial which is still being written by a runner.
  std::unique_lock lock(transfer_, std::try_to_lock);
  if (!lock || archive_.empty())
    return false;
  std::error_code ec;
  const auto dir = std::filesystem::canonical(archive.parent_path(), ec);
  return !ec && archive_ == dir / archive.filename();
}

DownloadReservation::~DownloadReservation() {
  if (key_.empty())
    return;
  std::lock_guard lock(reservations_mutex);
  reserved_paths.erase(key_);
  reserved_paths.erase(key_ + ".unfinished");
}

Source::Interface *fetch_provider_for(const Mod &mod) {
  if (auto *provider =
          Source::Registry::instance().provider_for(mod.download_source_type))
    return provider;
  // No source, but the URL is already resolved: the transport takes it from
  // here. modl:// is the case that matters - it is a URI handler, so a link
  // from an unrecognized host carries no provenance and the mod stays
  // "manual" while the bytes still come down.
  if (!mod.download_url.empty())
    return &Uri::Modl::transport();
  return nullptr;
}

static Source::VerifyResult verify_archive(
    const Mod &mod, const std::filesystem::path &archive,
    int64_t selected_id, bool size_declared) {
  Source::SourcePin pin;
  const auto &policy = mod.download_nxm.update_policy;
  if (policy == "latest")
    pin.policy = Source::UpdatePolicy::Latest;
  else if (policy == "prefer")
    pin.policy = Source::UpdatePolicy::Prefer;
  else if (!policy.empty() && policy != "exact")
    return {Source::PinVerdict::Mismatch, "invalid updatePolicy"};

  // Only Nexus can confirm that a prefer pin was no longer available.
  // Its old digest and size describe the unavailable file, not its replacement.
  const bool fallback = policy == "prefer" && selected_id > 0 &&
                        mod.download_nxm.file_id > 0 &&
                        selected_id != mod.download_nxm.file_id;
  std::error_code ec;
  const auto size = std::filesystem::file_size(archive, ec);
  if (ec)
    return {Source::PinVerdict::Incomplete, "cannot read archive size"};
  if (fallback)
    return {Source::PinVerdict::NoPin,
            "prefer fallback selected Nexus file " + std::to_string(selected_id)};
  pin.sha256 = mod.expected_sha256;
  pin.file_size = mod.expected_file_size;
  pin.size_declared = size_declared;
  if (mod.download_source_type == "nexus" && policy != "latest" &&
      (mod.download_url.empty() || !policy.empty())) {
    pin.file_id = mod.download_nxm.file_id;
    if (!policy.empty() && pin.file_id <= 0)
      return {Source::PinVerdict::Incomplete, "missing Nexus fileId"};
  }

  Source::ResolvedIdentity got;
  got.file_id = selected_id;
  if (!pin.sha256.empty()) {
    got.sha256 = Source::compute_file_sha256(archive.string());
    if (got.sha256.empty())
      return {Source::PinVerdict::Incomplete, "could not read the pinned archive"};
  }
  got.file_size = static_cast<int64_t>(size);
  return Source::verify_resolved(pin, got);
}

Source::VerifyResult verify_downloaded_archive(const Mod &mod,
                                               const std::filesystem::path &archive) {
  return verify_archive(mod, archive, 0, false);
}

bool FetchStage::execute(Mod &mod, PipelineContext &ctx) {
  if (!ctx.downloads_dir_override.empty())
    return execute_to(mod, ctx, ctx.downloads_dir_override);
  return execute_to(mod, ctx, ctx.instance ? ctx.instance->path_for(InstanceKind::Downloads)
                                           : ctx.mods_dir.parent_path() / "downloads");
}

bool FetchStage::execute_to(Mod &mod, PipelineContext &ctx,
                            const std::filesystem::path &dest_dir, bool size_declared) {
  ctx.error_message.clear();
  ctx.metadata_only = false;
  ctx.download_auth_rejected = false;
  ctx.download_paused = false;
  Logger::instance().debug("[FetchStage] execute: id=" + mod.id +
                           " source_type=" + mod.download_source_type +
                           " source_id=" + mod.download_source_id);
  // No download info → nothing to fetch
  if (mod.download_source_type.empty()) {
    Logger::instance().debug(
        "[FetchStage] No download_source_type, marking as Downloaded");
    mod.state = ModState::Downloaded;
    return true;
  }

  // Find the provider for this source, or the transport for a mod that
  // already resolved its own download URL.
  auto *provider = fetch_provider_for(mod);
  if (!provider) {
    Logger::instance().error("[FetchStage] No provider for source type '" +
                             mod.download_source_type + "'");
    ctx.error_message = "no download provider is registered for source type '" +
                        mod.download_source_type +
                        "' - GameModManager does not know how to download this mod";
    return false;
  }
  Logger::instance().debug("[FetchStage] Found provider: " + provider->display_name() +
                           " for source_type=" + mod.download_source_type);

  std::error_code ec;
  std::filesystem::create_directories(dest_dir, ec);

  if (ec) {
    ctx.error_message = "cannot create downloads directory: " + ec.message();
    return false;
  }

  // Resolve before looking up metadata or resuming. Never append a replacement
  // file to a partial named for the original Nexus pin.
  int64_t selected_id = 0;
  std::optional<Mod> resolved;
  if (auto *nexus = dynamic_cast<Source::Nexus::Provider *>(provider);
      nexus && mod.download_url.empty()) {
    selected_id = nexus->resolve_file_id(mod);
    if (selected_id <= 0) {
      ctx.error_message = "cannot resolve the requested Nexus file";
      return false;
    }
    if (mod.download_nxm.update_policy == "prefer" ||
        mod.download_nxm.update_policy == "latest") {
      resolved = mod;
      resolved->download_nxm.file_id = selected_id;
      resolved->download_nxm.update_policy = "exact";
    }
  }
  const Mod &request = resolved ? *resolved : mod;

  // Build archive filename. Providers may resolve the real file name (e.g.
  // Nexus file_name, with the correct extension); otherwise fall back to the
  // generic "<source_id>[-<file_id>].zip".
  std::ostringstream fname;
  auto info                   = provider->resolve_download_info(request);
  const bool name_from_source = !info.archive_name.empty();
  if (name_from_source) {
    fname << info.archive_name;
  } else {
    fname << mod.download_source_id;
    if (request.download_nxm.file_id > 0)
      fname << "-" << request.download_nxm.file_id;
    fname << ".zip";
  }
  mod.archive_filename = fname.str();
  mod.archive_filename = sanitize_directory_name(mod.archive_filename);
  if (mod.archive_filename.empty()) {
    ctx.error_message =
        "the download name is unsafe and would not stay inside the Downloads folder";
    ctx.canceled = false;
    return false;
  }

  // The archive NAME is the one thing in a download nobody can reconstruct
  // afterwards, and "which file is this on disk" has to be answerable without
  // guessing from a folder listing. The name comes from one of two places and
  // they look nothing alike - the provider's own file name (Nexus publishes
  // one per file, and it carries the mod id, the version, the upload time and
  // a unique slug) or our "<source_id>-<file_id>.zip" fallback - so the origin
  // is logged next to the name, not implied by it.
  Logger::instance().debug(
      "[Flow] fetch stage: mod=" + mod.id + " source=" + mod.download_source_type +
      " source_id=" + mod.download_source_id +
      " file_id=" + std::to_string(mod.download_nxm.file_id) + " archive='" +
      mod.archive_filename + "' name_from=" +
      (name_from_source ? "provider (" + provider->display_name() + ")"
                        : std::string("fallback")) +
      " display_name='" + info.display_name + "' dest_dir=" + dest_dir.string());

  // Carry the real display name (e.g. "SkyUI") up to the UI. Only when the
  // provider actually resolved one - the PipelineWorker's placeholder
  // ("Mod file <id>") is left untouched otherwise.
  if (!info.display_name.empty())
    mod.name = info.display_name;

  auto dest_path = dest_dir / mod.archive_filename;

  // An in-progress download lands under "<name>.unfinished" and is renamed to
  // the final name only once every byte is in (MO2 downloadmanager.cpp:247,
  // :2475). Until then the file on disk is honest about being partial: a
  // crash, a kill, or an abort leaves "<name>.zip.unfinished", never a
  // truncated archive wearing the real name that the folder scanner and any
  // external archiver would happily pick up as a finished download.
  auto partial_path = dest_path;
  partial_path += ".unfinished";

  DownloadReservation local;
  auto &claim = reservation_ ? *reservation_ : local;
  std::unique_lock transfer(claim.transfer_, std::try_to_lock);
  if (!transfer) {
    ctx.error_message = "this download is already running";
    return false;
  }
  // A fresh row gets a tentative claim only. Never let a rejected attempt
  // turn an unrelated partial into an authorized resume on its next retry.
  const bool fresh = reservation_ && claim.archive_.empty();
  if (!(fresh ? local : claim).reserve(dest_path)) {
    ctx.error_message = "the download destination is reserved or has changed";
    return false;
  }

  // Size is only a candidate offset. The network manager checks the paused
  // file and its strong validator before allowing any bytes to be appended.
  ctx.download_resume_from = 0;
  const auto partial_status = std::filesystem::symlink_status(partial_path, ec);
  if ((ec && ec != std::errc::no_such_file_or_directory) ||
      (std::filesystem::exists(partial_status) &&
       !std::filesystem::is_regular_file(partial_status))) {
    ctx.error_message = "unsafe or inaccessible partial download";
    return false;
  }
  if (std::filesystem::is_regular_file(partial_status)) {
    if (fresh) {
      ctx.error_message = "the partial download belongs to another transfer";
      return false;
    }
    if (std::filesystem::hard_link_count(partial_path, ec) != 1 || ec) {
      ctx.error_message = "cannot safely resume a shared partial download";
      return false;
    }
    auto sz = std::filesystem::file_size(partial_path, ec);
    if (ec) {
      ctx.error_message = "cannot determine partial download size: " + ec.message();
      return false;
    }
    if (sz > 0) {
      ctx.download_resume_from = static_cast<int64_t>(sz);
      Logger::instance().debug("[FetchStage] Found partial download of " +
                               mod.download_source_id + " at byte " +
                               std::to_string(ctx.download_resume_from));
    }
  }

  // A standalone caller may be resuming a second copy of an earlier
  // result. Preserve the old archive and publish the new one separately.
  DownloadReservation duplicate;
  const auto final_status = std::filesystem::symlink_status(dest_path, ec);
  const bool second_copy = final_status.type() != std::filesystem::file_type::not_found;
  if (second_copy) {
    if (ec || reservation_ || !std::filesystem::is_regular_file(final_status) ||
        !std::filesystem::is_regular_file(partial_status) || mod.files.empty() ||
        mod.files.front().relative_path != dest_path.string()) {
      ctx.error_message = "the download destination already exists or is inaccessible";
      return false;
    }
    dest_path = dest_dir / ("1_" + mod.archive_filename);
    if (!duplicate.reserve(dest_path)) {
      ctx.error_message = "the download destination is reserved";
      return false;
    }
  }

  // Only a transfer which owns the paths may tell the UI to persist or
  // later discard this partial. Rejected contenders keep their own row.
  if (fresh) {
    claim.archive_.swap(local.archive_);
    claim.key_.swap(local.key_);
  }
  if (ctx.on_download_meta)
    ctx.on_download_meta(mod.archive_filename, info.display_name);

  Logger::instance().debug(
      "[FetchStage] Starting download: " + mod.download_source_type + " mod " +
      mod.download_source_id + " to " + partial_path.string() +
      " resume_from=" + std::to_string(ctx.download_resume_from));

  if (!provider->fetch(request, ctx, partial_path)) {
    Logger::instance().error("[FetchStage] Provider fetch returned false for " +
                             mod.id);
    if (!ctx.error_message.empty())
      return false;
    ctx.error_message = "the download from " + provider->display_name() + " failed (" +
                        mod.download_source_type + " mod " + mod.download_source_id +
                        " -> " + partial_path.string() +
                        ") - see the log for the cause";
    return false;
  }

  // Some providers (e.g. SteamWorkshop) are metadata-only - no file produced
  if (ctx.metadata_only) {
    if (mod.download_source_type == "nexus" || !mod.download_url.empty() ||
        !mod.expected_sha256.empty() || mod.expected_file_size > 0 || size_declared) {
      ctx.error_message = "provider produced no verifiable archive";
      return false;
    }
    mod.archive_filename.clear();
    mod.state = ModState::Downloaded;
    Logger::instance().debug("[FetchStage] Metadata updated, no archive file");
    return true;
  }

  if (!std::filesystem::is_regular_file(std::filesystem::symlink_status(partial_path, ec)) ||
      std::filesystem::file_size(partial_path, ec) == 0 || ec) {
    ctx.error_message = "the provider did not produce a readable archive";
    return false;
  }

  // The bytes are on disk; check them against the digest the pack declared for
  // them. This is the only point in the install where a pin can be tested -
  // afterwards the archive is extracted and its identity is gone. A mismatch
  // stops the install: the file left behind is not the file the pack named,
  // and installing it would put unverified content in the instance.
  const auto verified = verify_archive(mod, partial_path, selected_id, size_declared);
  if (verified.verdict == Source::PinVerdict::Incomplete) {
    ctx.error_message = verified.message;
    return false;
  }
  if (verified.verdict == Source::PinVerdict::Mismatch) {
    Logger::instance().error("[FetchStage] Verification failed for " + mod.id + ": " +
                             verified.message);
    // The partial is the known-bad payload, and keeping it buys nothing: the
    // next run reads its size as the HTTP Range offset, so a complete-but-wrong
    // file resumes from EOF, downloads zero bytes and fails the same way again
    // (the .unfinished orphan). MO2 never keeps a download it has judged bad
    // either - resumeDownloadInt sends no Range header for an errored download,
    // so it restarts from byte 0
    // (references/modorganizer/src/downloadmanager.cpp:1082-1089), and once
    // the retries are spent the partial is removed outright (:2429,
    // `info->m_Output.remove()`). Same rule here: discard and refetch. The
    // staged bytes have already proved they are not this file, so there is
    // nothing in them worth a metered re-download.
    std::filesystem::remove(partial_path, ec);
    if (ec)
      Logger::instance().error(
          "[FetchStage] Could not discard the mismatched partial " +
          partial_path.string() + ": " + ec.message());
    ctx.error_message = "the downloaded archive is not the file this pack asked for (" +
                        verified.message +
                        "). Nothing was installed; the bad download was discarded, so "
                        "starting it again fetches it from scratch";
    return false;
  }
  Logger::instance().debug("[FetchStage] Download verification: " + verified.message);

  // Every byte is in and the bytes are the ones we wanted: drop the
  // ".unfinished" marker by renaming onto the final archive name. This is the
  // same "don't rename but remove the .unfinished extension" step MO2 does on
  // completion (downloadmanager.cpp:2475). From here on the file on disk is a
  // finished archive under its real name.
  ec = rename_no_replace(partial_path, dest_path);
  if (ec) {
    Logger::instance().error("[FetchStage] Failed to finalize download for " + mod.id +
                             ": " + ec.message());
    ctx.error_message = std::string("the download finished but the completed archive "
                                    "could not be renamed to ") +
                        dest_path.string() + " (it is still at " +
                        partial_path.string() + ")";
    return false;
  }

  // Add archive to mod files for subsequent stages
  ModFile mf;
  mf.relative_path = dest_path.string();
  if (!second_copy) {
    mod.files.push_back(mf);
  } else {
    mod.archive_filename = dest_path.filename().string();
    mod.files.front() = mf;
  }

  mod.state = ModState::Downloaded;
  Logger::instance().debug(
      "[Flow] fetch stage finished: mod=" + mod.id + " archive='" +
      mod.archive_filename + "' path=" + dest_path.string() +
      " bytes=" + std::to_string(std::filesystem::file_size(dest_path, ec)) +
      " digest=" + verified.message);
  Logger::instance().debug("[FetchStage] Download complete: " + mod.id + " -> " +
                           dest_path.string());
  return true;
}

}  // namespace engine
