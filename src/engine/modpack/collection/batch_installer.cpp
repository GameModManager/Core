#include "engine/modpack/collection/batch_installer.h"
#include "engine/modpack/collection/sync.h"

#include <string_view>
#include <unordered_set>

namespace engine::Collection {

namespace {

  std::optional<std::string> normalize_hash(std::string hash, size_t length) {
    const std::string_view prefix = length == 64 ? "sha256:" : "md5:";
    if (hash.starts_with(prefix))
      hash.erase(0, prefix.size());
    if (hash.size() != length)
      return std::nullopt;
    for (char &c : hash) {
      if (c >= 'A' && c <= 'F')
        c += 'a' - 'A';
      if (!(c >= 'a' && c <= 'f') && !(c >= '0' && c <= '9'))
        return std::nullopt;
    }
    return hash;
  }

  bool up_to_date(const BatchInstallerDeps &deps, const ModEntry &entry) {
    if (!deps.installed_hash_for)
      return false;
    const auto want = expected_hash(entry.source);
    if (!want)
      return false;
    // A provider MD5 alone cannot establish that the source file is the same.
    if (want->size() == 32 && !deps.installed_mod_for)
      return false;
    if (deps.installed_mod_for) {
      const auto installed = deps.installed_mod_for(entry.id);
      if (!installed || !same_source_file(*installed, entry))
        return false;
    }
    const auto have = deps.installed_hash_for(entry.id);
    return have && normalize_hash(*have, want->size()) == want;
  }

}  // namespace

std::optional<std::string> expected_hash(const ModSource &source) {
  return std::visit([](const auto &s) -> std::optional<std::string> {
    if constexpr (requires { s.sha256; })
      if (!s.sha256.empty())
        return normalize_hash(s.sha256, 64);
    if constexpr (requires { s.md5; })
      return normalize_hash(s.md5, 32);
    return std::nullopt;
  }, source);
}

BatchInstaller::BatchInstaller(BatchInstallerDeps deps) : deps_(std::move(deps)) {}

BatchResult BatchInstaller::install(const ResolvedCollection &collection) const {
  BatchResult result;
  result.mods.reserve(collection.mods.size());
  std::unordered_set<std::string> available;
  std::string stop_reason;

  auto install_one = [&](const ResolvedMod &rm) -> ModInstallResult {
    const auto &id = rm.entry.id;
    if (!stop_reason.empty())
      return {id, ModVerdict::NotAttempted, stop_reason};
    if (!rm.resolvable)
      return {id, ModVerdict::SkippedUnresolvable, rm.error};
    if (const auto it = collection.prerequisites.find(id);
        it != collection.prerequisites.end()) {
      for (const auto &required : it->second)
        if (!available.contains(required))
          return {id, ModVerdict::NotAttempted, "Missing prerequisite: " + required};
    }
    if (up_to_date(deps_, rm.entry))
      return {id, ModVerdict::SkippedUpToDate, "Installed hash matches manifest"};
    if (!deps_.install_with_error && !deps_.install_one)
      return {id, ModVerdict::Failed, "No installer wired"};

    // The pipeline mutates its input. Keep the resolved snapshot pristine.
    auto mod = rm.mod;
    std::string error;
    const auto outcome = deps_.install_with_error ? deps_.install_with_error(mod, error)
                                                  : deps_.install_one(mod);
    if (outcome == PipelineResult::Success)
      return {id, ModVerdict::Installed, {}};
    if (outcome == PipelineResult::Canceled)
      return {id, ModVerdict::Canceled, "Install canceled by user"};
    return {id, ModVerdict::Failed, error.empty() ? "Pipeline failed" : error};
  };

  for (const auto &[phase, indices] : collection.phases) {
    std::string phase_failure;
    for (const auto index : indices) {
      const auto &rm = collection.mods.at(index);
      const auto &item = result.mods.emplace_back(install_one(rm));
      switch (item.verdict) {
        case ModVerdict::Installed:
          ++result.installed;
          available.insert(item.mod_id);
          break;
        case ModVerdict::SkippedUpToDate:
          ++result.skipped_up_to_date;
          available.insert(item.mod_id);
          break;
        case ModVerdict::Canceled:
          result.canceled = true;
          stop_reason = "Batch stopped after cancel";
          break;
        case ModVerdict::Failed:
        case ModVerdict::SkippedUnresolvable:
        case ModVerdict::NotAttempted:
          if (item.verdict == ModVerdict::Failed)
            ++result.failed;
          if (item.verdict == ModVerdict::SkippedUnresolvable)
            ++result.skipped_unresolvable;
          if (stop_reason.empty() && phase_failure.empty() &&
              rm.entry.category == ModCategory::Required)
            phase_failure = "Required mod " + item.mod_id + " failed in phase " +
                            std::to_string(phase) + ": " + item.message;
          break;
      }
      if (deps_.on_progress)
        deps_.on_progress(static_cast<int>(result.mods.size()),
                          static_cast<int>(collection.mods.size()), item.mod_id);
    }
    if (stop_reason.empty())
      stop_reason = std::move(phase_failure);
  }
  return result;
}

}  // namespace engine::Collection
