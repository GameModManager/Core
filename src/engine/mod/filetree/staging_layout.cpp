#include "engine/mod/filetree/staging_layout.h"

#include "engine/util/fs_utils.h"
#include "platform/platform.h"
#include "engine/mod/fomod/fomod_utils.h"
#include "engine/game/registry/game_features/game_feature.h"
#include "engine/game/registry/game_features/mod_data_checker.h"

#include <algorithm>
#include <cctype>
#include <unordered_map>
#include <unordered_set>
#include <utility>

namespace engine {

namespace {

  // Extend MO2's DataText rule only for split data folders: every sibling
  // directory must be game data and also present inside the data wrapper.
  bool is_data_text_top_layer(
      const std::shared_ptr<const FileTree> &tree, const std::string &data_folder_name,
      const std::shared_ptr<const ModDataCheckerFeature> &checker, bool valid_root) {
    static const std::unordered_set<std::string> junk = {
        "txt", "pdf", "md", "jpg", "jpeg", "png", "bmp",
    };
    if (data_folder_name.empty())
      return false;
    const auto directory_ci = [](const FileTree &parent, const std::string &name)
        -> std::shared_ptr<const FileTree> {
      for (const auto &entry : parent) {
        if (entry->is_dir() &&
            name_equals(entry->name(), name, NameCompare::CaseInsensitive))
          return entry->as_tree();
      }
      return nullptr;
    };
    const auto data = directory_ci(*tree, data_folder_name);
    if (!data)
      return false;
    const auto known_folder = [&](const std::string &name) {
      if (!checker)
        return ModDataChecker::folder_names().count(toLower(name)) != 0;
      const auto &folders = checker->folder_names();
      return std::any_of(folders.begin(), folders.end(), [&](const auto &folder) {
        return name_equals(folder, name, NameCompare::CaseInsensitive);
      });
    };
    // A game may recognize the wrapper name itself as content.
    if (valid_root && known_folder(data_folder_name))
      return false;
    bool overlap   = false;
    bool txt_found = false;
    for (const auto &entry : *tree) {
      if (entry->is_dir()) {
        if (entry->as_tree() == data)
          continue;
        if (!known_folder(entry->name()) || !directory_ci(*data, entry->name()))
          return false;
        overlap = true;
      } else {
        if (!junk.count(toLower(entry->suffix())))
          return false;
        txt_found = true;
      }
    }
    return txt_found && (!valid_root || (overlap && !find_fomod_dir(data)));
  }

  // Recursive core of analyze_staging_layout: exactly getSimpleArchiveBase's
  // loop, with GMM's FOMOD guard first. Descending a single-dir wrapper records
  // it in peel_chain (the first one becomes the name hint); the bottom of a
  // wrapper chain that never matched data raises needs_review and keeps the
  // chain so the caller can still peel - GMM's historical, more lenient
  // behavior vs MO2's nullptr.
  void analyze_rec(const std::shared_ptr<const FileTree> &tree,
                   const std::string &data_folder_name,
                   const std::shared_ptr<const ModDataCheckerFeature> &checker,
                   StagingNormalizeResult &result) {
    if (find_fomod_dir(tree)) {
      result.fomod = true;
      return;
    }
    // The declaring game's own allow-lists decide this; the engine's static
    // Bethesda set is only the fallback for a game that declares none.
    const bool valid_root = checker ? checker->data_looks_valid(tree)
                                    : ModDataChecker::data_looks_valid(tree);
    result.merged_data_dir =
        is_data_text_top_layer(tree, data_folder_name, checker, valid_root);
    if (valid_root || result.merged_data_dir) {
      result.simple = true;
      return;
    }
    if (tree->size() == 1) {
      auto only = tree->at(0);
      if (only->is_dir()) {
        if (result.peeled_folder_hint.empty()) {
          result.peeled_folder_hint = only->name();
        }
        result.peel_chain.push_back(only->name());
        analyze_rec(only->as_tree(), data_folder_name, checker, result);
        return;
      }
    }
    // MO2 returns nullptr here (getSimpleArchiveBase, installerquick.cpp:109):
    // no level in this chain is the game's data dir, none is a DataText top
    // layer, and there is no single-dir wrapper left to descend through. That
    // is the one branch that drops an archive into the manual layout dialog, so
    // it has to be said out loud rather than falling through silently.
    result.needs_review = true;
  }

}  // namespace

StagingNormalizeResult
analyze_staging_layout(const std::shared_ptr<const FileTree> &tree,
                       const std::string &data_folder_name,
                       std::shared_ptr<const ModDataCheckerFeature> checker) {
  StagingNormalizeResult result;
  if (tree)
    analyze_rec(tree, data_folder_name, checker, result);
  return result;
}

StagingNormalizeResult
analyze_staging_root(const std::filesystem::path &staging_root,
                     const std::string &data_folder_name,
                     std::shared_ptr<const ModDataCheckerFeature> checker) {
  // Mirror the disk exactly: a meta.ini at the staging root is a real entry
  // (ignore_meta_ini is for mod-folder roots, not extracted archives).
  auto tree =
      FileTree::make_tree_from_directory(staging_root, NameCompare::CaseInsensitive,
                                         /*ignore_meta_ini=*/false);
  if (!tree)
    return {};
  return analyze_staging_layout(tree, data_folder_name, std::move(checker));
}

LayoutVerdict layout_verdict(const std::filesystem::path &content_root,
                             std::shared_ptr<const ModDataCheckerFeature> checker) {
  // No declaration means nothing to check against, which is a different answer
  // from "checked and it does not match" - the dialog says so instead of
  // guessing.
  if (!checker)
    return LayoutVerdict::Unknown;
  // Mirror analyze_staging_root: an extracted archive's meta.ini is a real
  // entry, ignore_meta_ini is for mod-folder roots.
  auto tree = FileTree::make_tree_from_directory(
      content_root, NameCompare::CaseInsensitive, /*ignore_meta_ini=*/false);
  if (!tree)
    return LayoutVerdict::Unknown;
  return checker->data_looks_valid(tree) ? LayoutVerdict::Valid
                                         : LayoutVerdict::Invalid;
}

namespace {

std::string lower_ascii(std::string s) {
  for (auto &c : s)
    c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
  return s;
}

// Collect the whole merge before renaming anything, including conflicts in
// nested directories. Remove only directories emptied by successful moves.
struct MergePlan {
  std::vector<std::pair<std::filesystem::path, std::filesystem::path>> moves;
  std::vector<std::filesystem::path> emptied;
};

bool plan_merge(const std::filesystem::path &src, const std::filesystem::path &dst,
                MergePlan &plan) {
  namespace fs = std::filesystem;
  std::error_code ec;
  if (!fs::is_directory(fs::symlink_status(src, ec)) ||
      !fs::is_directory(fs::symlink_status(dst, ec)))
    return false;

  const auto key = [](const fs::path &path) {
    return lower_ascii(path_to_utf8(path.filename()));
  };
  std::unordered_map<std::string, fs::path> existing;
  for (auto it = fs::directory_iterator(dst, ec); it != fs::directory_iterator();
       it.increment(ec)) {
    if (ec || !existing.emplace(key(it->path()), it->path()).second)
      return false;
  }
  if (ec)
    return false;

  std::unordered_set<std::string> seen;
  for (auto it = fs::directory_iterator(src, ec); it != fs::directory_iterator();
       it.increment(ec)) {
    if (ec)
      return false;
    const auto &child = it->path();
    const auto type = it->symlink_status(ec);
    if (ec || (!fs::is_regular_file(type) && !fs::is_directory(type)))
      return false;
    const auto name = key(child);
    if (!seen.insert(name).second)
      return false;
    const auto target = existing.find(name);
    if (target == existing.end()) {
      const auto dest = dst / child.filename();
      // Native case folding can identify aliases missed by the ASCII key.
      if (fs::symlink_status(dest, ec).type() != fs::file_type::not_found ||
          (ec && ec != std::errc::no_such_file_or_directory))
        return false;
      ec.clear();
      plan.moves.emplace_back(child, dest);
    } else if (target->second == src || !fs::is_directory(type) ||
               !plan_merge(child, target->second, plan)) {
      return false;
    }
  }
  if (ec)
    return false;
  plan.emptied.push_back(src);
  return true;
}

}  // namespace

bool peel_staging_wrapper(const std::filesystem::path &wrapper) {
  MergePlan plan;
  if (!plan_merge(wrapper, wrapper.parent_path(), plan))
    return false;
  for (const auto &[from, to] : plan.moves) {
    if (rename_no_replace(from, to))
      return false;
  }
  std::error_code ec;
  for (const auto &dir : plan.emptied) {
    if (!std::filesystem::remove(dir, ec))
      return false;
  }
  return true;
}

StagingNormalizeResult
normalize_staging_root(const std::filesystem::path &staging_root,
                       const std::string &data_folder_name,
                       std::shared_ptr<const ModDataCheckerFeature> checker,
                       const std::filesystem::path &designated) {
  StagingNormalizeResult result;
  if (data_folder_name.empty() && designated.empty())
    return result;

  // The subtree the user designated is the root of the peel, so the levels
  // leading to it and the wrappers inside it are one chain - recorded below and
  // applied by the single rename loop.
  if (designated.has_root_path() ||
      std::any_of(designated.begin(), designated.end(), [](const auto &level) {
        return level == ".." || level == "." || level.empty();
      })) {
    result.incomplete = true;
    result.needs_review = true;
    return result;
  }
  const auto start = designated.empty() ? staging_root : staging_root / designated;
  result           = analyze_staging_root(start, data_folder_name, checker);
  if (result.fomod)
    return result;

  std::vector<std::string> chain;
  for (const auto &level : designated)
    chain.push_back(path_to_utf8(level));
  chain.insert(chain.end(), result.peel_chain.begin(), result.peel_chain.end());
  result.peel_chain = std::move(chain);
  // The designated level is the mod's own folder, so it names the mod when its
  // own wrappers gave no hint.
  if (result.peeled_folder_hint.empty() && !designated.empty())
    result.peeled_folder_hint = path_to_utf8(designated.filename());

  std::error_code ec;
  // Peel the recorded wrappers: move each wrapper's children up into the
  // root, then drop the wrapper (MO2's install() detach+merge, on disk).
  for (const auto &wrapper_name : result.peel_chain) {
    const auto wrapper = staging_root / path_from_utf8(wrapper_name);
    if (!peel_staging_wrapper(wrapper)) {
      result.incomplete   = true;
      result.needs_review = true;
      break;  // deeper levels are relative to a root that did not form
    }
  }

  // Merge a DataText data dir (<root>/<data_folder_name>/* -> <root>).
  if (result.merged_data_dir && !result.incomplete) {
    std::filesystem::path data_dir;
    for (auto it = std::filesystem::directory_iterator(staging_root, ec);
         it != std::filesystem::directory_iterator(); it.increment(ec)) {
      if (ec)
        break;
      const auto status = it->symlink_status(ec);
      if (ec)
        break;
      if (std::filesystem::is_directory(status) &&
          name_matches_ci(it->path(), data_folder_name)) {
        data_dir = it->path();
        break;
      }
    }
    if (data_dir.empty() || !peel_staging_wrapper(data_dir)) {
      result.incomplete   = true;
      result.needs_review = true;
    }
  }
  return result;
}

}  // namespace engine
