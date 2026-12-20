#include "engine/modpack/gmmpack/patch.h"

#include "engine/modpack/gmmpack/bsdiff.h"
#include "engine/modpack/gmmpack/codec.h"
#include "engine/modpack/gmmpack/sha256.h"
#include "platform/platform.h"

#include <algorithm>
#include <cctype>
#include <atomic>
#include <deque>
#include <set>
#include <utility>
#include <limits>
#include <fstream>
#include <map>
#include <nlohmann/json.hpp>
#include <stdexcept>

// model.h re-exports its preview PatchChain under the same name as the
// standalone binary engine. Share the archive helpers without importing it.
namespace engine::modpack {
std::optional<std::pair<std::string, int>> parse_patch_filename(const std::string &path);
}

namespace engine::gmmpack {
bool valid_archive_path(std::string_view path);
std::string archive_path_key(std::string_view path);
namespace fs = std::filesystem;

namespace {

  bool is_hex_sha256(const std::string &s) {
    if (s.size() != 64)
      return false;
    for (char c : s) {
      if (!std::isxdigit(static_cast<unsigned char>(c)))
        return false;
    }
    for (char c : s) {
      if (std::isupper(static_cast<unsigned char>(c)))
        return false;
    }
    return true;
  }

  bool regular(const fs::path &path, fs::perms &mode) {
    std::error_code ec;
    const auto status = fs::symlink_status(path, ec);
    mode = status.permissions();
    return !ec && fs::is_regular_file(status) && mode != fs::perms::unknown &&
           (mode & (fs::perms::set_uid | fs::perms::set_gid | fs::perms::sticky_bit)) ==
               fs::perms::none &&
           fs::hard_link_count(path, ec) == 1 && !ec;
  }

  bool read_file(const std::filesystem::path &p, std::vector<uint8_t> &out,
                 std::string &error) {
    std::ifstream in(p, std::ios::binary);
    if (!in) {
      error = "cannot open " + p.string();
      return false;
    }
    in.seekg(0, std::ios::end);
    const std::streamoff size = in.tellg();
    if (size < 0 || size > static_cast<std::streamoff>(kPatchFileLimit)) {
      error = "invalid or oversized patch input " + p.string();
      return false;
    }
    in.seekg(0, std::ios::beg);
    out.resize(static_cast<size_t>(size));
    if (size > 0 && !in.read(reinterpret_cast<char *>(out.data()), size)) {
      error = "cannot read " + p.string();
      return false;
    }
    return true;
  }

}  // namespace

bool parse_patch_json(const std::string &json_text, const std::string &filename,
                      BinaryPatch &out, std::string &error) {
  const auto name = modpack::parse_patch_filename(
      filename.starts_with("patches/") ? filename : "patches/" + filename);
  if (!name || json_text.size() > kPatchFileLimit) {
    error = "bad patch filename or oversized document: " + filename;
    return false;
  }
  const auto &[file_mod, file_seq] = *name;
  nlohmann::json doc;
  try {
    using Event = nlohmann::json::parse_event_t;
    std::set<std::string> keys;
    doc = nlohmann::json::parse(json_text, [&](int depth, Event event, nlohmann::json &value) {
      if (depth > 1 || event == Event::array_start ||
          (event == Event::object_start && depth != 0) ||
          (event == Event::key && !keys.insert(value.get<std::string>()).second))
        throw std::invalid_argument("expected unique scalar patch fields");
      return true;
    });
  } catch (const std::exception &e) {
    error = filename + ": invalid JSON: " + e.what();
    return false;
  }
  if (!doc.is_object()) {
    error = filename + ": patch must be a JSON object";
    return false;
  }
  auto need_str = [&](const char *key, std::string &v) {
    auto it = doc.find(key);
    if (it == doc.end() || !it->is_string() || it->get<std::string>().empty()) {
      error = filename + ": missing/invalid '" + key + "'";
      return false;
    }
    v = it->get<std::string>();
    return true;
  };
  BinaryPatch p;
  if (!need_str("modId", p.mod_id))
    return false;
  if (!need_str("targetPath", p.target_path))
    return false;
  if (!need_str("baseFileSha256", p.base_file_sha256))
    return false;
  std::string algorithm;
  if (!need_str("algorithm", algorithm))
    return false;
  if (!need_str("payloadBase64", p.payload_base64))
    return false;

  if (!valid_archive_path(p.mod_id) || !valid_archive_path(p.target_path)) {
    error = filename + ": invalid patch reference";
    return false;
  }
  if (algorithm != "bsdiff") {
    error = filename + ": unsupported algorithm '" + algorithm + "'";
    return false;
  }
  if (!is_hex_sha256(p.base_file_sha256)) {
    error = filename + ": baseFileSha256 must be lowercase hex sha256";
    return false;
  }
  std::vector<uint8_t> payload;
  if (!base64_decode(p.payload_base64, payload) || payload.empty()) {
    error = filename + ": payloadBase64 is not valid base64";
    return false;
  }
  auto seq_it = doc.find("sequence");
  if (seq_it != doc.end() && !seq_it->is_null()) {
    if (!seq_it->is_number_integer()) {
      error = filename + ": sequence must be an integer";
      return false;
    }
    if (*seq_it < 1 || seq_it->get<uint64_t>() > std::numeric_limits<int>::max()) {
      error = filename + ": sequence out of range";
      return false;
    }
    p.sequence = seq_it->get<int>();
  }
  if (p.mod_id != file_mod) {
    error = filename + ": modId '" + p.mod_id + "' does not match filename";
    return false;
  }
  if (file_seq == 0 && p.sequence.has_value()) {
    error = filename + ": sequence present but filename has no -N suffix";
    return false;
  }
  if (file_seq != 0 && (!p.sequence.has_value() || *p.sequence != file_seq)) {
    error = filename + ": sequence does not match filename suffix";
    return false;
  }
  out = std::move(p);
  return true;
}

bool group_patches(std::vector<BinaryPatch> entries,
                   std::vector<PatchChain> &out_chains, std::string &error) {
  out_chains.clear();
  std::map<std::string, std::vector<BinaryPatch>> by_mod;
  std::map<std::string, std::string> mod_names;
  for (auto &entry : entries) {
    if (!valid_archive_path(entry.mod_id) || entry.mod_id.find('/') != std::string::npos ||
        !valid_archive_path(entry.target_path) ||
        mod_names.emplace(archive_path_key(entry.mod_id), entry.mod_id).first->second !=
            entry.mod_id) {
      error = "invalid or ambiguous patch reference";
      return false;
    }
    by_mod[entry.mod_id].push_back(std::move(entry));
  }

  std::vector<PatchChain> chains;
  for (auto &[mod_id, steps] : by_mod) {
    std::sort(steps.begin(), steps.end(),
              [](const BinaryPatch &a, const BinaryPatch &b) {
                return a.sequence < b.sequence;
              });
    // Archive numbering spans every target of the mod. Only split by
    // file after validation so each file can still be applied atomically.
    std::map<std::string, std::vector<BinaryPatch>> targets;
    for (size_t i = 0; i < steps.size(); ++i) {
      auto &step = steps[i];
      if (!step.sequence && steps.size() > 1) {
        error = mod_id + ": multiple patches require a sequence on every entry";
        return false;
      }
      if (step.sequence && *step.sequence != static_cast<int>(i + 1)) {
        error = mod_id + ": sequence gap or duplicate (want 1..N)";
        return false;
      }
      auto &target = targets[archive_path_key(step.target_path)];
      if (!target.empty() && target.front().target_path != step.target_path) {
        error = mod_id + ": ambiguous patch target spelling";
        return false;
      }
      target.push_back(std::move(step));
    }
    for (auto &[target, patches] : targets)
      chains.push_back({mod_id, patches.front().target_path, std::move(patches)});
  }
  out_chains = std::move(chains);
  return true;
}

PatchPlan build_plan(std::vector<PatchChain> chains) {
  PatchPlan plan;
  plan.chains = std::move(chains);
  for (auto &c : plan.chains) {
    if (std::find(plan.affected_mods.begin(), plan.affected_mods.end(), c.mod_id) ==
        plan.affected_mods.end()) {
      plan.affected_mods.push_back(c.mod_id);
    }
  }
  std::sort(plan.affected_mods.begin(), plan.affected_mods.end());
  return plan;
}

namespace {
  // The format has no result digest. Retain a verified base beside the file
  // so an interrupted plan can reconstruct and recognize already-applied steps.
  struct StagedPatch {
    OutputDirectory parent;
    fs::path target, backup, temp;
    fs::perms mode{};
    std::string base, result;
    bool published = false;

    bool attached() const { return parent.matches(target.parent_path()); }

    ~StagedPatch() {
      try {
        if (!temp.empty() && attached()) {
          std::error_code ec;
          fs::remove(temp, ec);
        }
      } catch (const std::exception &) {
        // Leave the temporary file if the original directory cannot be verified.
      }
    }

    bool stage(const std::vector<uint8_t> &data, fs::perms access) {
      static std::atomic<uint64_t> serial{0};
      if (!attached() || !temp.empty())
        return false;
      for (int attempt = 0; attempt < 64; ++attempt) {
        auto path = target.parent_path() / (".gmm-patch-" +
            std::to_string(current_process_id()) + "-" + std::to_string(serial++));
        auto written = write_exclusive_stream(path, [&](const FileSink &sink) {
          return data.empty() ||
                 sink({reinterpret_cast<const char *>(data.data()), data.size()});
        }, access);
        if (written == ExclusiveWriteResult::Exists)
          continue;
        if (written != ExclusiveWriteResult::Written)
          return false;
        temp = std::move(path);
        fs::perms actual;
        return attached() && regular(temp, actual) && actual == access;
      }
      return false;
    }

    bool matches(const fs::path &path, const std::string &digest) const {
      fs::perms access;
      std::vector<uint8_t> data;
      std::string ignored;
      return attached() && regular(path, access) && access == mode &&
             read_file(path, data, ignored) && sha256_hex(data) == digest;
    }

    bool commit() {
      if (temp.empty())
        return matches(target, result);
      if (!matches(target, base) || !matches(temp, result) || !attached() ||
          !parent.move_in(temp, target.filename()))
        return false;
      published = true;
      temp.clear();
      return attached() && sync_replacement_directory(target.parent_path());
    }

    bool restore() {
      fs::perms access;
      std::vector<uint8_t> data;
      std::string ignored;
      if (!attached() || !regular(backup, access) || !read_file(backup, data, ignored) ||
          sha256_hex(data) != base || !stage(data, mode) || !matches(target, result) ||
          !parent.move_in(temp, target.filename()))
        return false;
      temp.clear();
      return attached() && sync_replacement_directory(target.parent_path());
    }
  };

  bool prepare(const PatchChain &chain, const fs::path &dir, StagedPatch &file,
               std::string &error) {
    if (dir.empty() || !valid_archive_path(chain.target_path) || chain.steps.empty() ||
        !valid_archive_path(chain.mod_id) || chain.mod_id.find('/') != std::string::npos) {
      error = "invalid patch chain";
      return false;
    }
    const fs::path rel(std::u8string(chain.target_path.begin(), chain.target_path.end()));
    file.target = dir / rel;
    bool created = false;
    if (rel.has_root_path() ||
        archive_path_key(chain.target_path.substr(chain.target_path.rfind('/') + 1))
            .starts_with(".gmm-patch-") ||
        !file.parent.open_tree(file.target.parent_path(), false, created) ||
        !regular(file.target, file.mode)) {
      error = "unsafe or unsupported patch target: " + chain.target_path;
      return false;
    }
    file.base = chain.steps.front().base_file_sha256;
    if (!is_hex_sha256(file.base)) {
      error = "invalid base digest";
      return false;
    }
    file.backup = file.target.parent_path() /
        (".gmm-patch-base-" + sha256_hex(chain.target_path + ":" + file.base));
    std::vector<uint8_t> current;
    if (!read_file(file.target, current, error))
      return false;
    const auto observed = sha256_hex(current);
    if (observed != file.base) {
      fs::perms access;
      if (!file.attached() || !regular(file.backup, access) ||
          !read_file(file.backup, current, error) || sha256_hex(current) != file.base) {
        error = chain.target_path + ": base file changed and no verified original";
        return false;
      }
    }
    int previous = 0;
    for (const auto &step : chain.steps) {
      if (step.mod_id != chain.mod_id || step.target_path != chain.target_path ||
          (!step.sequence && chain.steps.size() != 1) ||
          (step.sequence && *step.sequence <= previous) ||
          sha256_hex(current) != step.base_file_sha256) {
        error = chain.target_path + ": inconsistent patch chain or base hash";
        return false;
      }
      previous = step.sequence.value_or(0);
      std::vector<uint8_t> payload, next;
      if (step.payload_base64.size() > kPatchFileLimit ||
          !base64_decode(step.payload_base64, payload)) {
        error = chain.mod_id + ": invalid or oversized patch payload";
        return false;
      }
      if (!bsdiff_apply(current.data(), current.size(), payload.data(), payload.size(),
                        next, error))
        return false;
      current = std::move(next);
    }
    file.result = sha256_hex(current);
    if (observed == file.result)
      return true;
    if (observed != file.base || !file.stage(current, file.mode)) {
      error = chain.target_path + ": changed target or staging failed";
      return false;
    }
    return true;
  }

  bool retain_original(StagedPatch &file) {
    if (file.temp.empty())
      return true;
    if (!file.attached())
      return false;
    std::error_code ec;
    const auto status = fs::symlink_status(file.backup, ec);
    if (status.type() == fs::file_type::not_found) {
      StagedPatch copy;
      copy.target = file.target;
      bool created = false;
      std::vector<uint8_t> original;
      std::string ignored;
      fs::perms access;
      if (!copy.parent.open_tree(file.target.parent_path(), false, created) ||
          !regular(file.target, access) || access != file.mode ||
          !read_file(file.target, original, ignored) || sha256_hex(original) != file.base ||
          !copy.stage(original, file.mode) || !file.attached() ||
          rename_no_replace(copy.temp, file.backup))
        return false;
      copy.temp.clear();
    }
    return file.matches(file.backup, file.base) &&
           sync_replacement_directory(file.target.parent_path());
  }

  using ModDirs = std::unordered_map<std::string, fs::path>;

  bool apply(const PatchChain *chains, size_t count, const ModDirs &dirs,
             std::string &error) {
    std::deque<StagedPatch> files;
    try {
      for (size_t i = 0; i < count; ++i) {
        const auto &chain = chains[i];
        const auto dir = dirs.find(chain.mod_id);
        if (dir == dirs.end()) {
          error = "no installed dir for patched mod '" + chain.mod_id + "'";
          return false;
        }
        auto &file = files.emplace_back();
        if (!prepare(chain, dir->second, file, error))
          return false;
        for (const auto &other : files) {
          if (&other != &file && fs::equivalent(file.target, other.target)) {
            error = "duplicate patch target: " + chain.target_path;
            return false;
          }
        }
      }
      for (auto &file : files) {
        if (!retain_original(file)) {
          error = "cannot retain verified original for patch";
          return false;
        }
      }
      for (auto &file : files) {
        if (!file.commit())
          throw std::runtime_error("patch commit failed");
      }
      return true;
    } catch (const std::exception &e) {
      error = e.what();
    }
    for (auto it = files.rbegin(); it != files.rend(); ++it) {
      if (!it->published)
        continue;
      try {
        if (it->restore())
          continue;
      } catch (const std::exception &) {
        // Keep restoring other targets even when one filesystem operation fails.
      }
      error += "; rollback failed, original retained in " + it->backup.filename().string();
    }
    return false;
  }
}  // namespace

bool apply_chain(const PatchChain &chain, const fs::path &mod_dir, std::string &error) {
  return apply(&chain, 1, {{chain.mod_id, mod_dir}}, error);
}

bool apply_plan(const PatchPlan &plan, const ModDirs &mod_dirs, std::string &error) {
  // Public callers can construct a plan without group_patches. Recheck the
  // archive-wide sequence without duplicating encoded payloads.
  std::vector<BinaryPatch> references;
  for (const auto &chain : plan.chains)
    for (const auto &step : chain.steps)
      references.push_back({step.mod_id, step.sequence, step.target_path, {}, {}});
  std::vector<PatchChain> grouped;
  if (!group_patches(std::move(references), grouped, error))
    return false;
  if (grouped.size() != plan.chains.size()) {
    error = "empty or duplicate patch chain";
    return false;
  }
  return apply(plan.chains.data(), plan.chains.size(), mod_dirs, error);
}

}  // namespace engine::gmmpack
