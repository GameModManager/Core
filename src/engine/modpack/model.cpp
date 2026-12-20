#include "engine/modpack/model.h"

#include "engine/modpack/gmmpack/unpacker.h"

#include <algorithm>
#include <charconv>
#include <map>

namespace engine::modpack {

const ModEntry *find_mod(const Gmmpack &pack, const std::string &mod_id) {
  for (const auto &m : pack.mods) {
    if (m.id == mod_id)
      return &m;
  }
  return nullptr;
}

std::optional<std::pair<std::string, int>>
parse_patch_filename(const std::string &path) {
  // Expected: "patches/<mod_id>.json" or "patches/<mod_id>-<N>.json"
  const std::string prefix = "patches/";
  if (path.rfind(prefix, 0) != 0)
    return std::nullopt;

  std::string filename     = path.substr(prefix.size());
  const std::string suffix = ".json";
  if (filename.size() <= suffix.size())
    return std::nullopt;
  if (filename.substr(filename.size() - suffix.size()) != suffix)
    return std::nullopt;

  filename.resize(filename.size() - suffix.size());
  if (!gmmpack::valid_archive_path(filename) || filename.find('/') != std::string::npos)
    return std::nullopt;

  const auto dash = filename.rfind('-');
  if (dash != std::string::npos && dash + 1 < filename.size() &&
      filename.find_first_not_of("0123456789", dash + 1) == std::string::npos) {
    int seq = 0;
    const auto *end = filename.data() + filename.size();
    const auto parsed = std::from_chars(filename.data() + dash + 1, end, seq);
    if (dash == 0 || parsed.ec != std::errc{} || seq < 1)
      return std::nullopt;
    return std::make_pair(filename.substr(0, dash), seq);
  }
  return std::make_pair(filename, 0);
}

namespace {
using PatchGroups = std::map<std::string, std::vector<const PatchEntry *>>;

Diagnostics group_patch_steps(const std::vector<PatchEntry> &patches,
                              PatchGroups &groups) {
  Diagnostics diag;
  std::map<std::string, std::string> mod_names;
  std::map<std::pair<std::string, std::string>, std::string> target_names;
  for (const auto &patch : patches) {
    if (!gmmpack::valid_archive_path(patch.mod_id) || patch.mod_id.find('/') != std::string::npos ||
        !gmmpack::valid_archive_path(patch.target_path) ||
        mod_names.emplace(gmmpack::archive_path_key(patch.mod_id), patch.mod_id)
                .first->second != patch.mod_id ||
        target_names.emplace(std::make_pair(patch.mod_id, gmmpack::archive_path_key(patch.target_path)),
                             patch.target_path).first->second != patch.target_path) {
      diag.push_back({Diagnostic::Severity::Error, "patches/" + patch.mod_id,
                      "invalid or ambiguous patch reference"});
      continue;
    }
    groups[patch.mod_id].push_back(&patch);
  }

  for (auto &[mod_id, steps] : groups) {
    std::sort(steps.begin(), steps.end(), [](const auto *a, const auto *b) {
      return a->sequence < b->sequence;
    });
    if (!steps.front()->sequence) {
      if (steps.size() > 1)
        diag.push_back({Diagnostic::Severity::Error, "patches/" + mod_id,
                        "multiple patches require a sequence on every entry"});
      continue;
    }
    for (size_t i = 0; i < steps.size(); ++i) {
      if (*steps[i]->sequence != static_cast<int>(i + 1)) {
        diag.push_back({Diagnostic::Severity::Error, "patches/" + mod_id,
                        "non-contiguous sequence: expected " + std::to_string(i + 1) +
                            ", got " + std::to_string(*steps[i]->sequence)});
        break;
      }
    }
  }
  return diag;
}
}  // namespace

Diagnostics validate_patch_sequences(const std::vector<PatchEntry> &patches) {
  PatchGroups groups;
  return group_patch_steps(patches, groups);
}

std::pair<std::vector<PatchChain>, Diagnostics>
build_patch_chains(const std::vector<PatchEntry> &patches) {
  PatchGroups groups;
  auto diag = group_patch_steps(patches, groups);
  if (!diag.empty())
    return {{}, std::move(diag)};

  std::vector<PatchChain> chains;
  for (const auto &[mod_id, steps] : groups) {
    std::map<std::string, PatchChain> targets;
    for (const auto *step : steps) {
      auto &chain = targets[gmmpack::archive_path_key(step->target_path)];
      chain.mod_id = mod_id;
      chain.patches.push_back(*step);
    }
    for (auto &[key, chain] : targets)
      chains.push_back(std::move(chain));
  }
  return {std::move(chains), std::move(diag)};
}

}  // namespace engine::modpack