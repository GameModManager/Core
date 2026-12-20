#include "engine/modpack/incremental_update.h"

#include <algorithm>
#include <cctype>
#include <charconv>
#include <initializer_list>
#include <string_view>
#include <map>
#include <set>
#include <unordered_set>
#include <utility>

#include <nlohmann/json.hpp>

#include "engine/modpack/gmmpack/unpacker.h"
#include "engine/modpack/ini_edits.h"

namespace engine::modpack {

namespace {

  // ASCII lowercase copy (avoids pulling fs_utils for one fold).
  std::string ascii_lower(std::string s) {
    for (auto &c : s) {
      c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    }
    return s;
  }

  // v2: FNV-1a 64 over decimal byte length, colon, then bytes per field.
  // Change detection only. Integrity checks still use the pack's SHA-256.
  std::string change_token(std::initializer_list<std::string_view> fields) {
    std::uint64_t hash = 14695981039346656037ULL;
    const auto feed = [&](std::string_view bytes) {
      for (unsigned char byte : bytes)
        hash = (hash ^ byte) * 1099511628211ULL;
    };
    for (auto field : fields) {
      feed(std::to_string(field.size()));
      feed(":");
      feed(field);
    }
    std::string result(16, '0');
    for (auto it = result.rbegin(); it != result.rend(); ++it) {
      *it = "0123456789abcdef"[hash & 15];
      hash >>= 4;
    }
    return result;
  }

  bool is_token(std::string_view token) {
    return token.size() == 16 &&
           token.find_first_not_of("0123456789abcdef") == std::string_view::npos;
  }

  // Pinned identity of one mod source. Only present fields compare: a missing
  // pin means "nothing declared", never "changed".
  struct ModPins {
    bool latest      = false;
    bool has_file_id = false;
    int64_t file_id  = 0;
    std::string version;
    std::string hash;
  };

  ModPins mod_pins(const gmmpack::ModEntry &mod) {
    ModPins pins;
    const auto policy = std::visit(
        [](const auto &s) -> std::string {
          return s.update_policy;
        },
        mod.source);
    pins.latest = (policy == "latest");
    std::visit(
        [&](const auto &s) {
          using T = std::decay_t<decltype(s)>;
          if constexpr (std::is_same_v<T, gmmpack::ModSourceNexus>) {
            if (s.file_id.has_value()) {
              pins.has_file_id = true;
              pins.file_id     = *s.file_id;
            }
            if (s.version.has_value())
              pins.version = *s.version;
            if (s.sha256.has_value())
              pins.hash = *s.sha256;
          } else if constexpr (std::is_same_v<T, gmmpack::ModSourceSteamWorkshop>) {
            if (s.version.has_value())
              pins.version = *s.version;
          } else if constexpr (std::is_same_v<T, gmmpack::ModSourceEmbedded>) {
            // No provider pin to compare: a bundled mod's identity is its
            // payload, and its policy is "latest", so the latest branch below
            // decides whether it re-resolves.
          } else {
            if (s.version.has_value())
              pins.version = *s.version;
            if (s.sha256.has_value())
              pins.hash = *s.sha256;
          }
        },
        mod.source);
    return pins;
  }

  // Reason the mod must be reinstalled, or nullopt when pins match.
  std::optional<std::string> pin_change_reason(const ModPins &pins,
                                               const ResolvedModEntry &entry) {
    if (pins.has_file_id && pins.file_id != entry.actual_file_id) {
      return "fileId " + std::to_string(entry.actual_file_id) + " -> " +
             std::to_string(pins.file_id);
    }
    if (!pins.version.empty() && pins.version != entry.actual_version) {
      const std::string from =
          entry.actual_version.empty() ? "?" : entry.actual_version;
      return "version " + from + " -> " + pins.version;
    }
    if (!pins.hash.empty() && pins.hash != entry.actual_hash) {
      return std::string("hash changed");
    }
    return std::nullopt;
  }

  bool is_hash8(const std::string &s) {
    return s.size() == 8 && s.find_first_not_of("0123456789abcdefABCDEF") ==
                                std::string::npos;
  }

  using PatchId = std::pair<std::string, std::optional<int>>;

  std::optional<PatchId> split_patch_key(const std::string &key) {
    const auto colon = key.find(':');
    if (colon != std::string::npos && !is_hash8(key.substr(colon + 1)) &&
        !(key.compare(colon, 4, ":v2:") == 0 &&
          is_token(std::string_view(key).substr(colon + 4))))
      return std::nullopt;
    const auto base = key.substr(0, colon);
    const auto sep = base.find('#');
    PatchId id{base.substr(0, sep), std::nullopt};
    if (id.first.empty() || id.first.find(':') != std::string::npos)
      return std::nullopt;
    if (sep != std::string::npos) {
      int sequence = 0;
      const auto end = base.data() + base.size();
      const auto result = std::from_chars(base.data() + sep + 1, end, sequence);
      if (result.ec != std::errc{} || result.ptr != end)
        return std::nullopt;
      id.second = sequence;
    }
    return id;
  }

  using IniId = std::pair<std::string, std::string>;  // lower target, tweak id
  struct IniKeyParts {
    IniId id;
    std::string hash;  // empty for legacy keys without content information
  };

  // Legacy identities are unescaped. Keep collisions explicit so that we
  // never select a target based on iteration order.
  using IniAliases = std::unordered_map<std::string, std::optional<IniId>>;

  std::optional<IniKeyParts> split_ini_key(const std::string &key,
                                           const IniAliases &aliases) {
    // v2:<target byte count>:<target><id>:<token>. The suffix has fixed
    // width so delimiters in either identity component are literal bytes.
    if (key.starts_with("v2:") && !key.starts_with("v2::")) {
      const auto end = key.data() + key.size();
      std::size_t length = 0;
      const auto [start, ec] = std::from_chars(key.data() + 3, end, length);
      if (ec != std::errc{} || start == end || *start != ':' || length == 0 ||
          end - start <= 18 || length >= static_cast<std::size_t>(end - start - 18) ||
          end[-17] != ':' || !is_token(std::string_view(end - 16, 16)))
        return std::nullopt;
      return IniKeyParts{{std::string(start + 1, length),
                          std::string(start + 1 + length, end - 17)},
                         std::string(end - 16, end)};
    }
    const auto first = key.find("::");
    if (first == std::string::npos || first == 0)
      return std::nullopt;
    const auto last = key.rfind("::");
    const bool hashed = last > first + 2 && is_hash8(key.substr(last + 2));
    const auto normalized = normalize_ini_target(key.substr(0, first)) + key.substr(first);
    const auto base = hashed ? normalized.substr(0, normalized.size() - 10) : normalized;
    const auto hash = hashed ? key.substr(last + 2) : std::string{};
    const auto match = aliases.find(base);

    // A hashless tweak id may itself end in "::" and eight hex digits.
    if (hashed) {
      const auto whole = aliases.find(normalized);
      if (whole != aliases.end()) {
        if (match != aliases.end() || !whole->second)
          return std::nullopt;
        return IniKeyParts{*whole->second, {}};
      }
    }
    if (match != aliases.end()) {
      if (!match->second)
        return std::nullopt;
      return IniKeyParts{*match->second, hash};
    }
    // A removed tweak has no new-pack identity to disambiguate its key.
    const auto sep = base.find("::");
    if (sep != base.rfind("::") || sep == 0 || sep + 2 >= base.size())
      return std::nullopt;
    return IniKeyParts{{base.substr(0, sep), base.substr(sep + 2)}, hash};
  }

  // mod_id -> separator path ("" = top level) for every mod in the tree.
  void flatten_tree(const std::vector<gmmpack::TreeNode> &nodes,
                    const std::string &parent,
                    std::unordered_map<std::string, std::string> &out) {
    for (const auto &node : nodes) {
      if (const auto *sep = std::get_if<gmmpack::SeparatorNode>(&node.data)) {
        const std::string path = parent.empty() ? sep->name : parent + "/" + sep->name;
        flatten_tree(sep->children, path, out);
      } else if (const auto *mod = std::get_if<gmmpack::ModNode>(&node.data)) {
        out[mod->id] = parent;
      }
    }
  }

  bool qualifies_for_tree(const InstalledPackState &state, const std::string &mod_id) {
    if (state.skip_in_update(mod_id))
      return false;
    return !state.is_tracked(mod_id) || state.follows_pack_tree(mod_id);
  }

  gmmpack::Diagnostic warn(const std::string &path, const std::string &msg) {
    return {gmmpack::Diagnostic::Severity::Warning, path, msg};
  }

}  // namespace

std::string patch_base(const gmmpack::PatchEntry &patch) {
  if (patch.sequence.has_value()) {
    return patch.mod_id + "#" + std::to_string(*patch.sequence);
  }
  return patch.mod_id;
}

std::string patch_key(const gmmpack::PatchEntry &patch) {
  return patch_base(patch) + ":v2:" +
         change_token({patch.target_path, patch.base_file_sha256, patch.algorithm,
                       patch.payload_base64});
}

std::unordered_map<std::string, bool>
ini_choices(const gmmpack::Gmmpack &pack, const InstalledPackState &state) {
  std::unordered_map<std::string, size_t> counts;
  for (const auto &file : pack.ini_edits)
    for (const auto &tweak : file.tweaks)
      ++counts[tweak.id];

  std::unordered_map<std::string, bool> choices;
  for (const auto &file : pack.ini_edits) {
    for (const auto &tweak : file.tweaks) {
      const auto key = ini_tweak_key(file.target_file, tweak.id);
      auto enabled = state.ini_tweak_enabled(key);
      if (!enabled && counts.at(tweak.id) == 1)
        enabled = state.ini_tweak_enabled(tweak.id);
      choices.emplace(key, enabled.value_or(tweak.enabled));
    }
  }
  return choices;
}

std::string ini_key(const std::string &target_file, const std::string &tweak_id,
                    const std::string &content) {
  const auto target = normalize_ini_target(target_file);
  return "v2:" + std::to_string(target.size()) + ":" + target + tweak_id + ":" +
         change_token({content});
}

UpdatePlan
diff_update(const gmmpack::Gmmpack &new_pack, const InstalledPackState &state,
            const std::unordered_map<std::string, std::string> &current_ini_text) {
  UpdatePlan plan;
  plan.pack_id      = new_pack.manifest.id;
  plan.new_revision = new_pack.manifest.revision;
  plan.old_revision = state.installed_revision();

  const auto err = [&](const std::string &path, const std::string &msg) {
    plan.diagnostics.push_back({gmmpack::Diagnostic::Severity::Error, path, msg});
  };
  if (state.load_failed()) {
    err("pack", "cannot update after failed installed-pack load");
    return plan;
  }
  if (!state.has_pack()) {
    err("pack", "no installed pack: use fresh install, not update");
    return plan;
  }
  if (new_pack.manifest.id != state.pack_id()) {
    err("pack", "pack id mismatch: " + new_pack.manifest.id + " != " + state.pack_id());
    return plan;
  }
  if (new_pack.manifest.revision <= state.installed_revision()) {
    err("revision", "revision " + std::to_string(new_pack.manifest.revision) +
                        " is not newer than installed " +
                        std::to_string(state.installed_revision()));
    return plan;
  }

  // Validate installed identities before emitting any actions.
  IniAliases aliases;
  for (const auto &file : new_pack.ini_edits) {
    const auto target = normalize_ini_target(file.target_file);
    for (const auto &tweak : file.tweaks) {
      const IniId id{target, tweak.id};
      auto [it, inserted] = aliases.emplace(target + "::" + tweak.id, id);
      if (!inserted && it->second != id)
        it->second.reset();
    }
  }
  std::vector<IniKeyParts> applied;
  for (const auto &key : state.applied_ini_edits()) {
    auto parts = split_ini_key(key, aliases);
    if (!parts) {
      err("appliedIniEdits", "invalid or ambiguous installed INI key");
      return plan;
    }
    applied.push_back(std::move(*parts));
  }

  // -- patches first: mods need the per-mod patch verdict below --
  // Multiple targets can share a mod and sequence. The persisted format
  // includes the target only in the hash, so reserve exact matches before
  // pairing replacements. Each old key can account for only one new key.
  std::unordered_set<std::string> new_keys;
  for (const auto &patch : new_pack.patches)
    new_keys.insert(patch_key(patch));
  std::unordered_set<std::string> unchanged;
  std::map<PatchId, std::set<std::string>> unmatched;
  for (const auto &key : state.applied_patches()) {
    auto id = split_patch_key(key);
    if (!id) {
      err("appliedPatches", "invalid installed patch key");
      return plan;
    }
    if (new_keys.count(key))
      unchanged.insert(key);
    else
      unmatched[*id].insert(key);
  }
  std::unordered_set<std::string> patch_changed_mods;
  {
    std::unordered_map<std::string, const gmmpack::ModEntry *> new_mods;
    for (const auto &mod : new_pack.mods)
      new_mods[mod.id] = &mod;
    for (const auto &patch : new_pack.patches) {
      if (new_mods.find(patch.mod_id) == new_mods.end())
        continue;
      if (state.skip_in_update(patch.mod_id))
        continue;
      const std::string key = patch_key(patch);
      const PatchId base{patch.mod_id, patch.sequence};
      if (unchanged.count(key) != 0)
        continue;
      PatchChange change;
      change.mod_id    = patch.mod_id;
      change.patch_key = key;
      auto &previous = unmatched[base];
      change.action = previous.empty() ? PatchChange::Action::New
                                       : PatchChange::Action::Changed;
      if (!previous.empty())
        previous.erase(previous.begin());
      plan.patch_changes.push_back(change);
      patch_changed_mods.insert(patch.mod_id);
    }
    for (const auto &[base, keys] : unmatched) {
      const auto &mod_id = base.first;
      if (keys.empty() || !new_mods.count(mod_id) || state.skip_in_update(mod_id))
        continue;
      for (const auto &key : keys)
        plan.patch_changes.push_back({PatchChange::Action::Removed, mod_id, key});
      patch_changed_mods.insert(mod_id);
    }
    for (const auto &change : plan.patch_changes) {
      if (change.action != PatchChange::Action::Removed) {
        plan.patch_consent_mods.push_back(change.mod_id);
      }
    }
    std::sort(plan.patch_consent_mods.begin(), plan.patch_consent_mods.end());
    plan.patch_consent_mods.erase(
        std::unique(plan.patch_consent_mods.begin(), plan.patch_consent_mods.end()),
        plan.patch_consent_mods.end());
  }

  // -- per-mod diff --
  {
    std::unordered_map<std::string, const gmmpack::ModEntry *> new_mods;
    for (const auto &mod : new_pack.mods)
      new_mods[mod.id] = &mod;
    for (const auto &mod : new_pack.mods) {
      const ResolvedModEntry *entry = state.resolved_mod(mod.id);
      if (entry == nullptr) {
        plan.fresh_installs.push_back(mod.id);
        continue;
      }
      if (state.skip_in_update(mod.id))
        continue;  // manual or user-removed
      const auto pins = mod_pins(mod);
      if (auto reason = pin_change_reason(pins, *entry)) {
        plan.reinstalls.push_back({mod.id, *reason});
      } else if (patch_changed_mods.count(mod.id) != 0) {
        plan.reinstalls.push_back({mod.id, "patch changed"});
      } else if (pins.latest) {
        plan.latest_checks.push_back(mod.id);
      }
    }
    for (const auto &[mod_id, entry] : state.all_resolved_mods()) {
      if (new_mods.find(mod_id) != new_mods.end())
        continue;
      if (entry.origin == PackModOrigin::Manual)
        continue;  // never pack-owned
      if (entry.presence == PackModPresence::Installed) {
        plan.removals.push_back(mod_id);
      }
    }
    std::sort(plan.removals.begin(), plan.removals.end());
  }

  // -- tree diff: conforming mods follow the new layout, nothing else moves --
  {
    std::unordered_map<std::string, std::string> new_pos;
    flatten_tree(new_pack.tree.nodes, "", new_pos);
    std::unordered_map<std::string, std::string> old_pos;
    bool have_old_tree = false;
    if (!state.tree_snapshot().empty()) {
      try {
        old_pos.clear();
        flatten_tree(
            gmmpack::parse_tree(nlohmann::json::parse(state.tree_snapshot())).nodes, "",
            old_pos);
        have_old_tree = true;
      } catch (const nlohmann::json::exception &) {
        plan.diagnostics.push_back(
            warn("tree.json", "snapshot unparsable: leaving layout alone"));
      }
    } else {
      plan.diagnostics.push_back(
          warn("tree.json", "no snapshot: leaving layout alone"));
    }
    if (have_old_tree) {
      std::unordered_set<std::string> removed(plan.removals.begin(),
                                              plan.removals.end());
      // Pack order keeps widget output stable.
      for (const auto &mod : new_pack.mods) {
        if (!qualifies_for_tree(state, mod.id))
          continue;
        if (removed.count(mod.id) != 0)
          continue;
        const auto new_it = new_pos.find(mod.id);
        if (new_it == new_pos.end())
          continue;  // not in tree: widget default
        const auto old_it = old_pos.find(mod.id);
        if (old_it == old_pos.end()) {
          plan.tree_changes.push_back(
              {TreeChange::Action::Insert, mod.id, new_it->second, ""});
        } else if (old_it->second != new_it->second) {
          plan.tree_changes.push_back(
              {TreeChange::Action::Move, mod.id, new_it->second, old_it->second});
        }
      }
    }
  }

  // -- INI diff: per (targetFile, tweakId) --
  {
    struct NewTweak {
      std::string target_file;  // new pack casing
      gmmpack::IniTweak tweak;
    };
    std::map<IniId, NewTweak> fresh;
    for (const auto &file : new_pack.ini_edits) {
      for (const auto &tweak : file.tweaks) {
        fresh[{normalize_ini_target(file.target_file), tweak.id}] = {file.target_file, tweak};
      }
    }
    const auto owner_removed = [&](const std::string &source_mod_id, bool has_source) {
      if (!has_source || source_mod_id.empty())
        return false;
      const ResolvedModEntry *owner = state.resolved_mod(source_mod_id);
      return owner != nullptr && owner->presence == PackModPresence::Removed;
    };
    const auto choices = ini_choices(new_pack, state);
    std::set<IniId> matched;  // fresh keys consumed by applied
    for (const auto &old : applied) {
      const auto &id = old.id;
      const auto it  = fresh.find(id);
      if (it == fresh.end()) {
        IniChange change;
        change.action      = IniChange::Action::Retract;
        change.target_file = id.first;
        change.tweak_id    = id.second;
        plan.ini_changes.push_back(change);
        continue;
      }
      matched.insert(id);
      const gmmpack::IniTweak &tweak = it->second.tweak;
      if (owner_removed(tweak.source_mod_id, tweak.has_source_mod_id)) {
        IniChange change;
        change.action        = IniChange::Action::Retract;
        change.target_file   = it->second.target_file;
        change.tweak_id      = tweak.id;
        change.source_mod_id = tweak.source_mod_id;
        plan.ini_changes.push_back(change);
        continue;
      }
      if (!choices.at(ini_tweak_key(id.first, id.second)))
        continue;  // user/author disabled: alone
      const std::string new_hash = change_token({tweak.content});
      if (!old.hash.empty() && old.hash != new_hash) {
        IniChange change;
        change.action        = IniChange::Action::Reapply;
        change.target_file   = it->second.target_file;
        change.tweak_id      = tweak.id;
        change.source_mod_id = tweak.source_mod_id;
        plan.ini_changes.push_back(change);
      }
    }
    for (const auto &[id, entry] : fresh) {
      if (matched.count(id) != 0)
        continue;
      const gmmpack::IniTweak &tweak = entry.tweak;
      if (owner_removed(tweak.source_mod_id, tweak.has_source_mod_id)) {
        continue;  // owner gone: nothing to apply
      }
      if (!choices.at(ini_tweak_key(id.first, id.second))) {
        plan.diagnostics.push_back(
            warn("ini/" + entry.target_file,
                 "tweak " + tweak.id + " disabled, not applied"));
        continue;
      }
      IniChange change;
      change.action        = IniChange::Action::Apply;
      change.target_file   = entry.target_file;
      change.tweak_id      = tweak.id;
      change.source_mod_id = tweak.source_mod_id;
      plan.ini_changes.push_back(change);
    }
    // Flag drifted keys of otherwise-untouched tweaks (needs disk text).
    if (!current_ini_text.empty()) {
      std::unordered_map<std::string, std::string> disk;
      for (const auto &[target, text] : current_ini_text) {
        disk[normalize_ini_target(target)] = text;
      }
      using Values = std::map<std::pair<std::string, std::string>, std::string>;
      std::unordered_map<std::string, Values> disk_cache;
      const auto disk_edits = [&](const std::string &target)
          -> const Values & {
        auto cached = disk_cache.find(target);
        if (cached != disk_cache.end())
          return cached->second;
        Values edits;
        const auto text = disk.find(target);
        if (text != disk.end()) {
          if (auto parsed = parse_ini_content(text->second)) {
            for (const auto &edit : *parsed) {
              edits[{ascii_lower(edit.section), ascii_lower(edit.key)}] =
                  edit.value;
            }
          }
        }
        return disk_cache[target] = std::move(edits);
      };
      for (const auto &old : applied) {
        const auto &id = old.id;
        const auto it  = fresh.find(id);
        if (it == fresh.end())
          continue;  // retract path owns it
        const gmmpack::IniTweak &tweak = it->second.tweak;
        if (!choices.at(ini_tweak_key(id.first, id.second)))
          continue;
        if (!old.hash.empty() && old.hash != change_token({tweak.content})) {
          continue;  // reapply path owns it
        }
        auto parsed = parse_ini_content(tweak.content);
        if (!parsed.has_value())
          continue;  // validated packs never hit this
        const auto &values = disk_edits(id.first);
        for (const auto &edit : *parsed) {
          const auto found =
              values.find({ascii_lower(edit.section), ascii_lower(edit.key)});
          if (found != values.end() && found->second != edit.value) {
            IniChange change;
            change.action        = IniChange::Action::FlagUserModified;
            change.target_file   = it->second.target_file;
            change.tweak_id      = tweak.id;
            change.source_mod_id = tweak.source_mod_id;
            change.section       = edit.section;
            change.key           = edit.key;
            change.expected      = edit.value;
            change.actual        = found->second;
            plan.ini_changes.push_back(change);
          }
        }
      }
    }
  }

  // -- informational diagnostics: user intent in force for this run --
  {
    std::vector<std::string> diverged, removed;
    for (const auto &[mod_id, entry] : state.all_resolved_mods()) {
      if (entry.placement == PackModPlacement::Diverged &&
          entry.presence == PackModPresence::Installed) {
        diverged.push_back(mod_id);
      }
      if (entry.presence == PackModPresence::Removed)
        removed.push_back(mod_id);
    }
    std::sort(diverged.begin(), diverged.end());
    std::sort(removed.begin(), removed.end());
    for (const auto &mod_id : diverged) {
      plan.diagnostics.push_back(
          warn("mods/" + mod_id, "diverged: position left alone"));
    }
    for (const auto &mod_id : removed) {
      plan.diagnostics.push_back(
          warn("mods/" + mod_id, "removed by user: skipped by update"));
    }
  }

  return plan;
}

}  // namespace engine::modpack
