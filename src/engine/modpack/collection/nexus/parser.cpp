#include "engine/modpack/collection/nexus/parser.h"

#include "engine/modpack/gmmpack/sha256.h"

#include <algorithm>
#include <cctype>
#include <fstream>
#include <limits>
#include <optional>
#include <sstream>
#include <unordered_map>
#include <unordered_set>

#include <nlohmann/json.hpp>

namespace engine::Collection::Nexus {

using json = nlohmann::json;

namespace {

  // ---------------------------------------------------------------------------
  // Helpers
  // ---------------------------------------------------------------------------

  std::string normalized_domain(std::string domain) {
    for (auto &c : domain)
      if (c >= 'A' && c <= 'Z')
        c = static_cast<char>(c - 'A' + 'a');
    return domain;
  }

  // Extract a required string field from a JSON object, or throw.
  std::string require_string(const json &j, const char *key, const std::string &ctx) {
    if (!j.contains(key) || !j[key].is_string())
      throw ParseError(ctx + ": missing or invalid '" + key + "'");
    return j[key].get<std::string>();
  }

  // Defaults apply only to absent fields. Never narrow a JSON integer before
  // checking its range (positive literals may be stored as uint64_t).
  std::string opt_string(const json &j, const char *key) {
    return j.contains(key) ? j.at(key).get<std::string>() : std::string{};
  }

  int64_t opt_int64(const json &j, const char *key) {
    if (!j.contains(key))
      return 0;
    const auto &v = j.at(key);
    if (!v.is_number_integer() ||
        (v.is_number_unsigned() &&
         v.get<uint64_t>() > static_cast<uint64_t>(std::numeric_limits<int64_t>::max())) ||
        v.get<int64_t>() < 0)
      throw ParseError(std::string("invalid non-negative integer '") + key + "'");
    return v.get<int64_t>();
  }

  const json &opt_array(const json &j, const char *key) {
    static const json empty = json::array();
    if (!j.contains(key))
      return empty;
    if (!j.at(key).is_array())
      throw ParseError(std::string("expected array for '") + key + "'");
    return j.at(key);
  }

  // Map a mod's `choices` block onto the flat step/group -> option-ids map the
  // gmmpack schema declares. The real shape is nested:
  //   { "type": "fomod",
  //     "options": [ { "name": "<step>",
  //                    "groups": [ { "name": "<group>",
  //                                  "choices": [ { "name": "<option>", "idx": 0 } ] }
  //                                  ] } ] }
  // so the key is "<step>/<group>" and the values are the selected option
  // names. `idx` is the option's ordinal in that array, so the name carries
  // the same information and stays readable in a re-exported pack.
  //
  // Replay splits at the first slash. A slash in a group is unambiguous,
  // but a slash in a step cannot round-trip through the manifest.
  void parse_choices(const json &cj, InstallerChoices &out) {
    if (!cj.is_object())
      throw ParseError("choices must be an object");
    out.type = opt_string(cj, "type");
    if (out.type.empty())
      return;
    std::unordered_set<std::string> seen;
    for (const auto &option : opt_array(cj, "options")) {
      const auto step = require_string(option, "name", "choice step");
      if (step.empty() || step.find('/') != std::string::npos)
        throw ParseError("invalid choice step name: " + step);
      for (const auto &group : opt_array(option, "groups")) {
        const auto name = require_string(group, "name", "choice group");
        const auto key = step + "/" + name;
        if (name.empty() || !seen.insert(key).second)
          throw ParseError("empty or duplicate choice group: " + key);
        for (const auto &choice : opt_array(group, "choices")) {
          auto selected = choice.is_string() ? choice.get<std::string>()
                                             : require_string(choice, "name", key);
          if (selected.empty())
            throw ParseError("empty choice name in " + key);
          out.selections[key].push_back(std::move(selected));
        }
      }
    }
  }

  // Map the Nexus optional flag to ModCategory.
  ModCategory parse_category(bool optional) {
    return optional ? ModCategory::Optional : ModCategory::Required;
  }

  RuleType parse_rule_type(const std::string &s) {
    if (s == "before")
      return RuleType::Before;
    if (s == "after")
      return RuleType::After;
    if (s == "requires")
      return RuleType::Requires;
    if (s == "conflicts")
      return RuleType::Conflicts;
    if (s == "recommends")
      return RuleType::Recommends;
    if (s == "provides")
      return RuleType::Provides;
    throw ParseError("unsupported modRules type: " + s);
  }

  // ---------------------------------------------------------------------------
  // Vortex mod reference (modRules[].source / .reference)
  // ---------------------------------------------------------------------------

  // The keys a reference can be resolved by, in the order the format declares
  // them. Later keys only disambiguate ties on stronger keys.
  struct VortexModReference {
    std::string file_md5;
    // Nexus's own opaque handle for the mod, published on both
    // mods[].source.tag and the rule ends. Unique within a collection by
    // construction, which makes it a far stronger key than fileSize.
    std::string tag;
    int64_t file_size = 0;
    std::string version_match;
    std::string logical_file_name;
    std::string file_expression;
    // Vortex-internal identifiers with no counterpart on a mod entry, so they
    // cannot be resolved against one and are not part of the chain.
    std::string id_hint;
    std::string md5_hint;
  };

  VortexModReference parse_reference(const json &j) {
    VortexModReference ref;
    if (!j.is_object())
      throw ParseError("modRules endpoint must be an object");
    ref.file_md5 = opt_string(j, "fileMD5");
    // The mod entry spells it lowercase; a rule end may spell it either way.
    ref.tag = opt_string(j, "tag");
    if (ref.tag.empty())
      ref.tag = opt_string(j, "Tag");
    ref.file_size         = opt_int64(j, "fileSize");
    ref.version_match     = opt_string(j, "versionMatch");
    ref.logical_file_name = opt_string(j, "logicalFileName");
    ref.file_expression   = opt_string(j, "fileExpression");
    ref.id_hint           = opt_string(j, "idHint");
    ref.md5_hint          = opt_string(j, "md5Hint");
    return ref;
  }

  bool iequals(std::string_view a, std::string_view b) {
    return a.size() == b.size() &&
           std::equal(a.begin(), a.end(), b.begin(), [](char x, char y) {
             return std::tolower(static_cast<unsigned char>(x)) ==
                    std::tolower(static_cast<unsigned char>(y));
           });
  }

  // Wildcard match over '*' (any run) and '?' (one character), case-blind.
  bool wildcard_match(std::string_view pattern, std::string_view text) {
    std::size_t p = 0, t = 0, star = std::string_view::npos, mark = 0;
    while (t < text.size()) {
      const char pc = p < pattern.size() ? pattern[p] : '\0';
      if (pc == '?' ||
          (pc != '\0' && std::tolower(static_cast<unsigned char>(pc)) ==
                             std::tolower(static_cast<unsigned char>(text[t])))) {
        ++p;
        ++t;
      } else if (pc == '*') {
        star = p++;
        mark = t;
      } else if (star != std::string_view::npos) {
        p = star + 1;
        t = ++mark;
      } else {
        return false;
      }
    }
    while (p < pattern.size() && pattern[p] == '*')
      ++p;
    return p == pattern.size();
  }

  // "1.2.3" -> {1,2,3}. False for anything else, so a partial version like
  // "2.7" is never silently widened to "2.7.0" and matched against a range.
  bool parse_triple(std::string_view v, int out[3]) {
    std::size_t pos = 0;
    for (int part = 0; part < 3; ++part) {
      if (part > 0) {
        if (pos >= v.size() || v[pos] != '.')
          return false;
        ++pos;
      }
      if (pos >= v.size() || !std::isdigit(static_cast<unsigned char>(v[pos])))
        return false;
      int val = 0;
      while (pos < v.size() && std::isdigit(static_cast<unsigned char>(v[pos]))) {
        const int digit = v[pos] - '0';
        if (val > (std::numeric_limits<int>::max() - digit) / 10)
          throw ParseError("version component exceeds integer range");
        val = val * 10 + digit;
        ++pos;
      }
      out[part] = val;
    }
    return pos == v.size();
  }

  int compare_triple(const int a[3], const int b[3]) {
    for (int i = 0; i < 3; ++i) {
      if (a[i] != b[i])
        return a[i] < b[i] ? -1 : 1;
    }
    return 0;
  }

  // A versionMatch is either an exact version ("1.1.12") or a caret range
  // ("^1.0.0" = >=1.0.0, <2.0.0 - the left-most non-zero part is what may
  // change). Any other syntax matches nothing rather than guessing.
  bool version_matches(std::string_view candidate, std::string_view match) {
    if (match.empty())
      return false;
    if (match.front() != '^')
      return candidate == match;
    int lo[3];
    if (!parse_triple(match.substr(1), lo))
      return false;
    int got[3];
    if (!parse_triple(candidate, got))
      return false;
    // Keep the prefix through the first nonzero component fixed. This avoids
    // constructing an exclusive upper bound one past INT_MAX.
    const int fixed = lo[0] != 0 ? 1 : (lo[1] != 0 ? 2 : 3);
    return std::equal(lo, lo + fixed, got) && compare_triple(got, lo) >= 0;
  }

  // The mod's version, whichever source variant carries it.
  std::string mod_version(const ModEntry &m) {
    return std::visit(
        [](const auto &src) {
          return src.version;
        },
        m.source);
  }

  // The archive file name the mod came from, empty for sources that publish
  // none (the Workshop source has no file name at all).
  std::string mod_file_name(const ModEntry &m) {
    return std::visit(
        [](const auto &src) -> std::string {
          if constexpr (requires { src.file_name; })
            return src.file_name;
          return {};
        },
        m.source);
  }

  // Archive name without its final extension ("skse64_2_02_06.7z" ->
  // "skse64_2_02_06").
  std::string file_stem(std::string_view name) {
    const auto dot = name.rfind('.');
    if (dot == std::string_view::npos || dot == 0)
      return std::string(name);
    return std::string(name.substr(0, dot));
  }

  // Compare keys in Vortex priority order. Lower-priority keys may break a
  // tie, but can never move the match outside the strongest candidate set.
  // Read tags from the original rows because SourceDirect has no tag field.
  std::optional<std::string> resolve_reference(const VortexModReference &ref,
                                               const std::vector<ModEntry> &mods,
                                               const std::vector<std::string> &tags) {
    unsigned best = 0;
    std::optional<std::string> hit;
    for (size_t i = 0; i < mods.size(); ++i) {
      const auto &m = mods[i];
      const auto *nx = std::get_if<SourceNexus>(&m.source);
      const auto *direct = std::get_if<SourceDirect>(&m.source);
      unsigned score = 0;
      if (!ref.file_md5.empty() && ((nx && iequals(nx->md5, ref.file_md5)) ||
                                    (direct && iequals(direct->md5, ref.file_md5))))
        score |= 32;
      if (!ref.tag.empty() && iequals(tags[i], ref.tag))
        score |= 16;
      if (ref.file_size > 0 && nx && nx->file_size == ref.file_size)
        score |= 8;
      if (!ref.version_match.empty() && version_matches(mod_version(m), ref.version_match))
        score |= 4;
      if (!ref.logical_file_name.empty() || !ref.file_expression.empty()) {
        const auto name = mod_file_name(m);
        if (!ref.logical_file_name.empty() && iequals(name, ref.logical_file_name))
          score |= 2;
        if (!ref.file_expression.empty() &&
            (iequals(m.name, ref.file_expression) ||
             (!name.empty() && wildcard_match(ref.file_expression, file_stem(name)))))
          score |= 1;
      }
      if (score > best) {
        best = score;
        // Unavailable bundles still participate so a weaker match cannot
        // redirect their rules to another mod.
        if (direct && direct->url.empty())
          hit.reset();
        else
          hit = m.id;
      } else if (score == best) {
        hit.reset();
      }
    }
    return hit;
  }

  bool valid_endpoints(const std::vector<ModEntry> &mods, const std::string &from,
                       const std::string &to) {
    const auto unique_id = [&mods](const std::string &id) {
      return std::count_if(mods.begin(), mods.end(), [&](const ModEntry &mod) {
        return mod.id == id;
      }) == 1;
    };
    return !from.empty() && !to.empty() && from != to && unique_id(from) && unique_id(to);
  }

  // What the reference asked for, for the unresolved report.
  std::string describe_reference(const VortexModReference &ref) {
    std::string out;
    const auto add = [&out](const char *key, const std::string &value) {
      if (value.empty())
        return;
      if (!out.empty())
        out += ' ';
      out += key;
      out += '=';
      out += value;
    };
    add("fileMD5", ref.file_md5);
    add("tag", ref.tag);
    add("fileSize", ref.file_size > 0 ? std::to_string(ref.file_size) : std::string());
    add("versionMatch", ref.version_match);
    add("logicalFileName", ref.logical_file_name);
    add("fileExpression", ref.file_expression);
    return out.empty() ? "reference is empty" : out;
  }

  // ---------------------------------------------------------------------------
  // Parse a single mod entry
  // ---------------------------------------------------------------------------

  ModEntry parse_mod(const json &mod_json, const std::string &domain_override,
                     std::size_t index) {
    const std::string ctx = "mods[" + std::to_string(index) + "]";

    ModEntry entry;
    entry.name = require_string(mod_json, "name", ctx);

    // Version (stored in source, not on ModEntry itself).
    std::string version = opt_string(mod_json, "version");

    // Phase
    const auto phase = opt_int64(mod_json, "phase");
    if (phase > std::numeric_limits<int>::max())
      throw ParseError(ctx + ": phase exceeds integer range");
    entry.phase = static_cast<int>(phase);

    // Category
    if (mod_json.contains("optional") && !mod_json["optional"].is_boolean())
      throw ParseError(ctx + ": 'optional' must be a boolean");
    bool optional  = mod_json.value("optional", false);
    entry.category = parse_category(optional);

    // Source
    if (!mod_json.contains("source") || !mod_json["source"].is_object())
      throw ParseError(ctx + ": missing 'source' object");

    const auto &src      = mod_json["source"];
    std::string src_type = opt_string(src, "type");

    if (src_type == "nexus" || src_type.empty()) {
      SourceNexus nx;
      nx.resolution  = SourceResolution::Api;
      nx.game_domain = domain_override;
      if (src.contains("gameDomain"))
        nx.game_domain = src["gameDomain"].get<std::string>();
      nx.mod_id    = opt_int64(src, "modId");
      nx.file_id   = opt_int64(src, "fileId");
      nx.version   = version;
      nx.file_name = opt_string(src, "logicalFilename");
      if (nx.file_name.empty())
        nx.file_name = opt_string(src, "fileExpression");
      nx.file_size = opt_int64(src, "fileSize");
      // Nexus publishes md5 of the archive, never a sha256. It stays in the
      // md5 field so a 32-hex digest can never be read back as the 64-hex
      // sha256 an exact pin is defined by.
      nx.md5 = opt_string(src, "md5");
      // Nexus's own opaque per-collection handle for this mod, published on
      // both mods[].source.tag and modRules[].source/reference. It is the key
      // the official app resolves rules on (FileMD5 -> Tag -> FileExpression).
      nx.tag                 = opt_string(src, "tag");
      std::string policy_str = opt_string(src, "updatePolicy");
      nx.update_policy       = map_update_policy(policy_str);
      entry.source           = nx;
    } else {
      SourceDirect d;
      d.resolution = SourceResolution::Browser;
      d.url        = opt_string(src, "url");
      d.version    = version;
      d.md5        = opt_string(src, "md5");
      d.file_name  = opt_string(src, "logicalFilename");
      if (d.file_name.empty())
        d.file_name = opt_string(src, "fileExpression");
      std::string policy_str = opt_string(src, "updatePolicy");
      d.update_policy        = map_update_policy(policy_str);
      entry.source           = d;
    }

    // Installer choices (FOMOD replay)
    if (mod_json.contains("choices"))
      parse_choices(mod_json["choices"], entry.installer_choices);

    // Per-file identity for files this mod installs inside the game folder, as
    // {path, md5}. Nexus publishes no other per-file identity for a collection
    // mod, so this is what a replicate install has to check the installed tree
    // against.
    for (const auto &h : opt_array(mod_json, "hashes")) {
      if (!h.is_object())
        throw ParseError(ctx + ": hash must be an object");
      FileHash fh;
      fh.path = opt_string(h, "path");
      fh.md5  = opt_string(h, "md5");
      // A half-declared entry identifies nothing; keeping it would only make
      // "is this file verified?" answerable with a blank.
      if (fh.path.empty() || fh.md5.empty())
        continue;
      entry.hashes.push_back(std::move(fh));
    }

    // The collection author's per-mod note.
    entry.instructions = opt_string(mod_json, "instructions");

    return entry;
  }

}  // anonymous namespace

// ---------------------------------------------------------------------------
// Public API
// ---------------------------------------------------------------------------

std::string allocate_id(const ModEntry &entry, std::unordered_set<std::string> &used) {
  std::string base;
  if (const auto *nx = std::get_if<SourceNexus>(&entry.source)) {
    base = "nexus-" + gmmpack::sha256_hex(normalized_domain(nx->game_domain)).substr(0, 16);
    if (nx->mod_id > 0)
      base += "-" + std::to_string(nx->mod_id);
    if (nx->file_id > 0) {
      base += "-file-" + std::to_string(nx->file_id);
    } else {
      const auto key = !nx->tag.empty() ? "tag-" + nx->tag
                       : !nx->md5.empty() ? "md5-" + nx->md5
                       : !nx->file_name.empty() ? "file-" + nx->file_name
                                                : "name-" + entry.name;
      base += "-ref-" + gmmpack::sha256_hex(key).substr(0, 32);
    }
  } else if (const auto *direct = std::get_if<SourceDirect>(&entry.source)) {
    base = "external-" + gmmpack::sha256_hex(direct->url).substr(0, 32);
  } else {
    base = "mod-" + gmmpack::sha256_hex(entry.name).substr(0, 32);
  }
  auto id = base;
  for (size_t n = 2; !used.insert(id).second; ++n)
    id = base + "-" + std::to_string(n);
  return id;
}

UpdatePolicy map_update_policy(std::string_view nexus_policy) {
  if (nexus_policy == "latest")
    return UpdatePolicy::Latest;
  // "prefer", "exact", absent, and anything unrecognised: keep the pin, allow
  // the fallback. See parser.h for why nothing maps to Exact.
  return UpdatePolicy::Prefer;
}

Manifest parse(std::string_view json_str) try {
  const json root = json::parse(json_str);
  if (!root.is_object())
    throw ParseError("root is not a JSON object");

  Manifest m;

  // info
  if (root.contains("info")) {
    if (!root["info"].is_object())
      throw ParseError("info must be an object");
    const auto &info            = root["info"];
    m.info.name                 = opt_string(info, "name");
    m.info.author               = opt_string(info, "author");
    m.info.description          = opt_string(info, "description");
    m.info.game_id              = opt_string(info, "domainName");
    m.info.homepage             = opt_string(info, "authorUrl");
    m.info.install_instructions = opt_string(info, "installInstructions");
    for (const auto &v : opt_array(info, "gameVersions"))
      m.info.game_versions.push_back(v.get<std::string>());
  }

  // Schema version from top-level "version" or "schemaVersion" fields.
  m.schema_version = opt_string(root, "version");
  if (m.schema_version.empty())
    m.schema_version = opt_string(root, "schemaVersion");
  if (m.schema_version.empty())
    m.schema_version = "nexus/1";

  // Mods
  std::vector<std::string> tags;
  {
    const auto &mods_arr = opt_array(root, "mods");
    std::unordered_set<std::string> used;
    tags.reserve(mods_arr.size());
    m.mods.reserve(mods_arr.size());
    for (std::size_t i = 0; i < mods_arr.size(); ++i) {
      if (!mods_arr[i].is_object())
        throw ParseError("mods entry must be an object");
      auto entry = parse_mod(mods_arr[i], m.info.game_id, i);
      if (const auto *direct = std::get_if<SourceDirect>(&entry.source)) {
        const auto type = opt_string(mods_arr[i]["source"], "type");
        const auto label = "mods[" + std::to_string(i) + "] " + entry.name;
        if (direct->url.empty()) {
          const auto reason = type == "bundle"
              ? "bundled payload unavailable after extraction and no URL supplied"
              : "source '" + type + "' has no download URL";
          m.unresolved.push_back({label, reason});
        } else if (type != "bundle" && type != "browse" && type != "manual") {
          m.unresolved.push_back(
              {label, "unknown source '" + type + "', using supplied URL"});
        }
      }
      tags.push_back(opt_string(mods_arr[i]["source"], "tag"));
      entry.id = allocate_id(entry, used);
      m.mods.push_back(std::move(entry));
    }
  }

  // Mod rules -> install rules. Both ends of a rule are Vortex references, not
  // names: each is resolved to a mod id here, because rules reference stable
  // ids and never file names. A rule whose ends cannot be resolved is reported
  // rather than dropped.
  {
    const auto &rules_arr = opt_array(root, "modRules");
    for (std::size_t i = 0; i < rules_arr.size(); ++i) {
      const auto &rj = rules_arr[i];
      const auto ctx = "modRules[" + std::to_string(i) + "]";
      const auto type = parse_rule_type(require_string(rj, "type", ctx));
      if (!rj.contains("source") || !rj.contains("reference"))
        throw ParseError(ctx + ": missing rule endpoint");

      const auto src_ref = parse_reference(rj.at("source"));
      const auto oth_ref = parse_reference(rj.at("reference"));

      const auto from = resolve_reference(src_ref, m.mods, tags);
      const auto to   = resolve_reference(oth_ref, m.mods, tags);

      if (from && to) {
        if (!valid_endpoints(m.mods, *from, *to))
          throw ParseError(ctx + ": ambiguous, empty or self-referencing endpoint");
        Rule rule;
        rule.type = type;
        rule.from = *from;
        rule.to   = *to;
        m.rules.push_back(std::move(rule));
        continue;
      }

      const auto report = [&m, i](const char *end, const VortexModReference &ref) {
        Unresolved u;
        u.what   = "modRules[" + std::to_string(i) + "]." + end;
        u.reason = "no unique available mod matches " + describe_reference(ref);
        m.unresolved.push_back(std::move(u));
      };
      if (!from)
        report("source", src_ref);
      if (!to)
        report("reference", oth_ref);
    }
  }

  std::erase_if(m.mods, [](const ModEntry &entry) {
    const auto *direct = std::get_if<SourceDirect>(&entry.source);
    return direct && direct->url.empty();
  });

  // Plugin load order hints. The field is "loadOrder" at the root - the name
  // "pluginLoadOrder" is one we invented and Nexus never emits, so a read of
  // it could only ever have produced an empty hint list.
  for (const auto &v : opt_array(root, "loadOrder"))
    m.load_order.plugin_hint.push_back(v.get<std::string>());

  return m;
} catch (const json::exception &e) {
  throw ParseError(std::string("JSON parse error: ") + e.what());
}

// ---------------------------------------------------------------------------
// Merging a collection.json over a manifest built from metadata
// ---------------------------------------------------------------------------

namespace {

  // Index both views before merging. A fallback must be one-to-one in both
  // directions, and appending archive-only rows must never change a later join.
  struct SourceIndex {
    struct Matches {
      size_t count = 0;
      size_t index = 0;
      void add(size_t i) {
        ++count;
        index = i;
      }
    };
    std::unordered_map<std::string, Matches> files;
    std::unordered_map<std::string, Matches> mods;
    std::unordered_set<std::string> missing_file;

    static std::string mod_key(const SourceNexus &nx) {
      return normalized_domain(nx.game_domain) + "/" + std::to_string(nx.mod_id);
    }

    static std::string file_key(const ModEntry &entry) {
      if (const auto *nx = std::get_if<SourceNexus>(&entry.source)) {
        if (nx->mod_id > 0 && nx->file_id > 0)
          return "nexus/" + mod_key(*nx) + "/" + std::to_string(nx->file_id);
      } else if (const auto *d = std::get_if<SourceDirect>(&entry.source)) {
        if (!d->url.empty())
          return "url/" + d->url;
      }
      return {};
    }

    explicit SourceIndex(const std::vector<ModEntry> &entries) {
      for (size_t i = 0; i < entries.size(); ++i) {
        if (auto key = file_key(entries[i]); !key.empty())
          files[key].add(i);
        const auto *nx = std::get_if<SourceNexus>(&entries[i].source);
        if (nx && nx->mod_id > 0) {
          mods[mod_key(*nx)].add(i);
          if (nx->file_id <= 0)
            missing_file.insert(mod_key(*nx));
        }
      }
    }
  };

}  // anonymous namespace

void merge_collection_json(Manifest &manifest, std::string_view json_str) {
  merge_collection_json(manifest, json_str, manifest.info.game_id);
}

void merge_collection_json(Manifest &manifest, std::string_view json_str,
                           std::string_view nexus_domain) {
  // Parse the archive's own view. Its mod ids are its own, so its rules come
  // back bound to those; the id rewrite below re-points them at the merged
  // list. Anything parse() could not bind is already in `zipped.unresolved`
  // and is carried over verbatim.
  Manifest zipped = parse(json_str);

  // Pack-level fields only the archive carries.
  if (!zipped.info.install_instructions.empty())
    manifest.info.install_instructions = zipped.info.install_instructions;
  if (!zipped.info.game_versions.empty())
    manifest.info.game_versions = zipped.info.game_versions;
  if (!zipped.load_order.plugin_hint.empty())
    manifest.load_order.plugin_hint = zipped.load_order.plugin_hint;
  if (!zipped.info.description.empty() && manifest.info.description.empty())
    manifest.info.description = zipped.info.description;

  // Per-mod fields only the archive carries. A mod the metadata query listed is
  // updated in place so its id - and any rule already pointing at it - lives;
  // one it did not list is appended, since the curator's list is the fuller of
  // the two whenever they disagree.
  std::unordered_map<std::string, std::string> id_rewrite;
  std::unordered_set<std::string> used;
  for (const auto &mod : manifest.mods)
    used.insert(mod.id);
  for (auto &mod : zipped.mods) {
    if (auto *nx = std::get_if<SourceNexus>(&mod.source); nx && nx->game_domain.empty())
      nx->game_domain = nexus_domain;
  }
  SourceIndex metadata(manifest.mods);
  SourceIndex archive(zipped.mods);
  for (const auto &zmod : zipped.mods) {
    const auto *zsrc = std::get_if<SourceNexus>(&zmod.source);
    const auto key = SourceIndex::file_key(zmod);
    auto match = metadata.files[key];
    bool ambiguous = match.count && archive.files[key].count > 1;
    if (!match.count && zsrc && zsrc->mod_id > 0) {
      const auto mod = SourceIndex::mod_key(*zsrc);
      // Different known file ids are distinct files, even for a single mod.
      if (zsrc->file_id <= 0 || metadata.missing_file.contains(mod)) {
        match = metadata.mods[mod];
        ambiguous = match.count && archive.mods[mod].count > 1;
      }
    }
    if (ambiguous || match.count > 1) {
      manifest.unresolved.push_back({zmod.name + " (" + zmod.id + ")",
                                     "ambiguous archive match, metadata left unchanged"});
      continue;
    }
    if (!match.count) {
      auto &added = manifest.mods.emplace_back(zmod);
      added.id = allocate_id(added, used);
      id_rewrite[zmod.id] = added.id;
      continue;
    }
    ModEntry &target = manifest.mods[match.index];
    id_rewrite[zmod.id] = target.id;
    if (!zmod.hashes.empty())
      target.hashes = zmod.hashes;
    if (!zmod.instructions.empty())
      target.instructions = zmod.instructions;
    if (!zmod.installer_choices.type.empty())
      target.installer_choices = zmod.installer_choices;
    if (const auto *direct = std::get_if<SourceDirect>(&zmod.source)) {
      auto &destination = std::get<SourceDirect>(target.source);
      if (!direct->md5.empty())
        destination.md5 = direct->md5;
      if (destination.version.empty())
        destination.version = direct->version;
      if (destination.file_name.empty())
        destination.file_name = direct->file_name;
    }
    auto *nx = std::get_if<SourceNexus>(&target.source);
    if (nx && zsrc) {
      // The archive's digest, tag and file size are the curator's record of
      // the archive this entry names; the metadata query returns none of them.
      if (nx->file_id <= 0 && zsrc->file_id > 0)
        nx->file_id = zsrc->file_id;
      if (nx->file_name.empty())
        nx->file_name = zsrc->file_name;
      if (nx->version.empty())
        nx->version = zsrc->version;
      if (!zsrc->md5.empty())
        nx->md5 = zsrc->md5;
      if (!zsrc->tag.empty())
        nx->tag = zsrc->tag;
      if (nx->file_size == 0)
        nx->file_size = zsrc->file_size;
    }
  }

  // Rules: the archive's, re-pointed at the merged ids. A rule whose end
  // names a mod that is not in the merged list is reported rather than kept
  // dangling.
  for (auto rule : zipped.rules) {
    const auto from = id_rewrite.find(rule.from);
    const auto to   = id_rewrite.find(rule.to);
    if (from == id_rewrite.end() || to == id_rewrite.end()) {
      Unresolved u;
      u.what   = "modRules -> " + rule.from + " -> " + rule.to;
      u.reason = "could not bind both ends to unique collection entries";
      manifest.unresolved.push_back(std::move(u));
      continue;
    }
    if (!valid_endpoints(manifest.mods, from->second, to->second)) {
      manifest.unresolved.push_back({"modRules -> " + rule.from + " -> " + rule.to,
                                     "invalid or ambiguous endpoint after merge"});
      continue;
    }
    rule.from = from->second;
    rule.to   = to->second;
    manifest.rules.push_back(std::move(rule));
  }

  // Carry over what the archive declared that parse() could not bind.
  manifest.unresolved.insert(manifest.unresolved.end(), zipped.unresolved.begin(),
                             zipped.unresolved.end());

  // collectionConfig.recommendNewProfile asks the installer to create a fresh
  // profile rather than install into the current one. Our manifest has nowhere
  // to put it and no consumer for it, so it is reported as unread rather than
  // silently dropped - and never acted on, because we cannot honour it.
  if (json_str.find("recommendNewProfile") != std::string_view::npos) {
    Unresolved u;
    u.what   = "collectionConfig.recommendNewProfile";
    u.reason = "not represented in our manifest; this import does not create a "
               "profile of its own";
    manifest.unresolved.push_back(std::move(u));
  }
}

Manifest parse_file(const std::string &path) {
  std::ifstream f(path);
  if (!f)
    throw ParseError("cannot open file: " + path);
  std::ostringstream ss;
  ss << f.rdbuf();
  return parse(ss.str());
}

}  // namespace engine::Collection::Nexus
