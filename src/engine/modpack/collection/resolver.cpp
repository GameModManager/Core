#include "engine/modpack/collection/resolver.h"

#include "engine/network/network_manager.h"
#include <unordered_map>

namespace engine::Collection {

// ---------------------------------------------------------------------------
// ModSource visitor - maps variant types to engine::Mod fields
// ---------------------------------------------------------------------------

struct ModSourceMapper {
  ::engine::Mod &mod;

  bool operator()(const SourceNexus &s) const {
    if (s.mod_id <= 0 || s.file_id < 0 ||
        (s.file_id == 0 && s.update_policy == UpdatePolicy::Exact))
      return false;
    mod.download_source_type      = "nexus";
    mod.download_source_id        = std::to_string(s.mod_id);
    mod.download_nxm.file_id      = s.file_id;
    mod.download_nxm.nexus_domain = s.game_domain;
    mod.download_nxm.update_policy = to_string(s.update_policy);
    mod.version                   = s.version;
    if (mod.name.empty() && !s.file_name.empty())
      mod.name = s.file_name;
    return true;
  }

  bool operator()(const SourceLoversLab &s) const {
    if (s.mod_id.empty())
      return false;
    mod.download_source_type = "loverslab";
    mod.download_source_id   = s.mod_id;
    mod.version              = s.version;
    if (mod.name.empty() && !s.file_name.empty())
      mod.name = s.file_name;
    return true;
  }

  bool operator()(const SourceModPub &s) const {
    if (s.mod_id.empty())
      return false;
    mod.download_source_type = "modpub";
    mod.download_source_id   = s.mod_id;
    mod.version              = s.version;
    if (mod.name.empty() && !s.file_name.empty())
      mod.name = s.file_name;
    return true;
  }

  bool operator()(const SourceSteamWorkshop &s) const {
    if (s.workshop_item_id <= 0 || s.app_id <= 0)
      return false;
    mod.download_source_type = "steam_workshop";
    mod.download_source_id   = std::to_string(s.workshop_item_id);
    mod.version              = s.version;
    return true;
  }

  bool operator()(const SourceDirect &s) const {
    if (!network::valid_download_url(s.url))
      return false;
    mod.download_source_type = "direct";
    mod.download_source_id   = mod.id;
    mod.download_url         = s.url;
    mod.version              = s.version;
    if (mod.name.empty() && !s.file_name.empty())
      mod.name = s.file_name;
    return true;
  }
};

// ---------------------------------------------------------------------------
// Resolver::populate_mod_source
// ---------------------------------------------------------------------------

bool Resolver::populate_mod_source(const ModSource &source, ::engine::Mod &mod) {
  return std::visit(ModSourceMapper{mod}, source);
}

// ---------------------------------------------------------------------------
// Rule validation
// ---------------------------------------------------------------------------

std::vector<RuleDiagnostic>
Resolver::validate_rules(const Manifest &manifest) {
  using Severity = RuleDiagnostic::Severity;
  std::vector<RuleDiagnostic> diags;
  std::unordered_map<std::string, size_t> incoming;
  std::unordered_map<std::string, std::vector<std::string>> successors;
  for (const auto &mod : manifest.mods)
    incoming.emplace(mod.id, 0);

  for (const auto &rule : manifest.rules) {
    const bool from = incoming.contains(rule.from);
    const bool to = incoming.contains(rule.to);
    if (!from || !to) {
      if (from && rule.type == RuleType::Requires) {
        diags.push_back({Severity::Error,
                         "Mod '" + rule.from + "' requires missing '" + rule.to + "'",
                         rule.from, rule.to});
      } else {
        for (const auto *id : {&rule.from, &rule.to}) {
          if (!incoming.contains(*id))
            diags.push_back({Severity::Warning, "Unknown rule endpoint '" + *id + "'",
                             rule.from, rule.to});
        }
      }
      continue;
    }

    if (rule.type == RuleType::Conflicts) {
      diags.push_back({Severity::Error, rule.from + " conflicts with " + rule.to,
                       rule.from, rule.to});
    } else if (rule.type == RuleType::Before || rule.type == RuleType::After ||
               rule.type == RuleType::Requires) {
      const bool forward = rule.type == RuleType::Before;
      const auto &first = forward ? rule.from : rule.to;
      const auto &last = forward ? rule.to : rule.from;
      successors[first].push_back(last);
      ++incoming[last];
    }
  }

  // Peel off runnable nodes. A remaining edge implies a cycle, including
  // mixed dependency/order cycles. Never reorder the curator's manifest.
  std::vector<std::string> ready;
  for (const auto &[id, count] : incoming)
    if (count == 0)
      ready.push_back(id);
  while (!ready.empty()) {
    auto id = std::move(ready.back());
    ready.pop_back();
    for (const auto &next : successors[id])
      if (--incoming[next] == 0)
        ready.push_back(next);
  }
  for (const auto &mod : manifest.mods) {
    if (incoming.at(mod.id) != 0) {
      diags.push_back({Severity::Error, "Ordering cycle blocks " + mod.id, mod.id, {}});
      break;
    }
  }
  return diags;
}

// ---------------------------------------------------------------------------
// Resolver::resolve
// ---------------------------------------------------------------------------

ResolvedCollection Resolver::resolve(const Manifest &manifest) const {
  ResolvedCollection result;
  result.mods.reserve(manifest.mods.size());

  result.diagnostics = validate_rules(manifest);

  for (const auto &rule : manifest.rules)
    if (rule.type == RuleType::Requires)
      result.prerequisites[rule.from].push_back(rule.to);

  for (const auto &entry : manifest.mods) {
    ResolvedMod rm;
    rm.entry    = entry;
    rm.mod.id   = entry.id;
    rm.mod.name = entry.name;
    // Workspace-5wmu: stamp collection membership so installs are
    // tracked to this collection revision from the start.
    rm.mod.collection_id       = manifest.id;
    rm.mod.collection_revision = manifest.revision;
    rm.mod.in_collection       = true;

    if (entry.phase < 0 || !populate_mod_source(entry.source, rm.mod)) {
      rm.resolvable = false;
      rm.error = entry.phase < 0 ? "Invalid install phase" : "Invalid source identity or URL";
      result.diagnostics.push_back({RuleDiagnostic::Severity::Error, rm.error, entry.id, {}});
    }

    // Report invalid phases before attempting any valid phase.
    result.phases[entry.phase].push_back(result.mods.size());
    result.mods.push_back(std::move(rm));
  }

  return result;
}

}  // namespace engine::Collection
