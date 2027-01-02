#include "engine/game/registry/game_features/game_feature_registry.h"

#include "engine/log/logger.h"
#include "engine/util/fs_utils.h"

#include <algorithm>
#include <filesystem>
#include <sstream>
#include <utility>

namespace engine {

namespace {
  constexpr const char *kModDataCheckerType = "mod_data_checker";
  constexpr const char *kGamePluginsType    = "game_plugins";
}  // namespace

namespace Game {
  namespace Features {

    Registry &Registry::instance() {
      static Registry registry;
      return registry;
    }

    bool Registry::register_feature(const std::string &game_id,
                                    const std::string &feature_type, int priority,
                                    std::shared_ptr<GameFeature> feature,
                                    const std::string &source, const void *owner) {
      if (feature_type.empty() || !feature) {
        Logger::instance().warn(
            "Registry: refused registration with empty type/null feature");
        return false;
      }
      RegisteredGameFeature entry;
      entry.game_id      = game_id;
      entry.feature_type = feature_type;
      entry.priority     = priority;
      entry.source       = source;
      entry.owner        = owner;
      entry.feature      = std::move(feature);
      features_.push_back(std::move(entry));
      return true;
    }

    std::shared_ptr<GameFeature>
    Registry::resolve(const std::string &game_id,
                      const std::string &feature_type) const {
      std::shared_ptr<GameFeature> best;
      int best_priority = 0;
      bool have_best    = false;
      // Iterate in registration order; strictly higher priority replaces, equal
      // priority keeps the LAST registration (later plugin supersedes earlier).
      for (const auto &entry : features_) {
        if (entry.game_id != game_id || entry.feature_type != feature_type)
          continue;
        if (!have_best || entry.priority >= best_priority) {
          best          = entry.feature;
          best_priority = entry.priority;
          have_best     = true;
        }
      }
      return best;
    }

    std::shared_ptr<const ModDataCheckerFeature>
    Registry::resolve_mod_data_checker(const std::string &game_id) const {
      std::vector<std::string> folders;
      std::vector<std::string> extensions;
      bool any = false;
      for (const auto &entry : features_) {
        if (entry.game_id != game_id || entry.feature_type != kModDataCheckerType)
          continue;
        auto *checker = dynamic_cast<ModDataCheckerFeature *>(entry.feature.get());
        if (!checker)
          continue;
        any = true;
        for (const auto &d : checker->folder_names())
          folders.push_back(d);
        for (const auto &e : checker->file_extensions())
          extensions.push_back(e);
      }
      if (!any)
        return nullptr;
      return std::make_shared<const ModDataCheckerFeature>(std::move(folders),
                                                           std::move(extensions));
    }

    std::shared_ptr<const GamePluginsFeature>
    Registry::resolve_game_plugins(const std::string &game_id) const {
      return resolve_feature<GamePluginsFeature>(game_id);
    }

    std::vector<RegisteredGameFeature>
    Registry::features_for(const std::string &game_id,
                           const std::string &feature_type) const {
      std::vector<RegisteredGameFeature> out;
      for (const auto &entry : features_) {
        if (entry.game_id != game_id || entry.feature_type != feature_type)
          continue;
        out.push_back(entry);
      }
      return out;
    }

    void Registry::clear_owner(const void *owner) {
      if (owner)
        std::erase_if(features_,
                      [owner](const auto &entry) { return entry.owner == owner; });
    }

    void Registry::clear() {
      features_.clear();
    }

  }  // namespace Features
}  // namespace Game

std::string native_plugins_csv(const GameKnowledge &knowledge,
                               const std::string &game_id) {
  if (auto feature =
          Game::Features::Registry::instance().resolve_game_plugins(game_id)) {
    std::string out;
    for (const auto &plugin : feature->plugins()) {
      if (plugin.empty())
        continue;
      if (!out.empty())
        out += ",";
      out += plugin;
    }
    return out;
  }
  return knowledge.get(game_id, "game_native_plugins", "");
}

std::vector<std::string> unmanaged_mods_for(const std::string &game_id) {
  if (auto feature =
          Game::Features::Registry::instance().resolve_feature<UnmanagedModsFeature>(
              game_id)) {
    return feature->mods();
  }
  return {};
}

// -- mod_data_content ------------------------------------------------

namespace {
  const ModDataContentFeature::Content kPluginContent = {
      ModContentId::Plugin, "Plugins (ESP/ESM/ESL)", "plugin", false};
  const ModDataContentFeature::Content kOptionalContent = {
      ModContentId::Optional, "Optional Plugins", "", true};
  const ModDataContentFeature::Content kInterfaceContent = {
      ModContentId::Interface, "Interface", "interface", false};
  const ModDataContentFeature::Content kMeshContent = {ModContentId::Mesh, "Meshes",
                                                       "mesh", false};
  const ModDataContentFeature::Content kBsaContent = {ModContentId::Bsa,
                                                      "Bethesda Archive", "bsa", false};
  const ModDataContentFeature::Content kScriptContent = {
      ModContentId::Script, "Scripts (Papyrus)", "script", false};
  const ModDataContentFeature::Content kSkseContent = {
      ModContentId::Skse, "Script Extender Plugin", "skse", false};
  const ModDataContentFeature::Content kSkseFilesContent = {
      ModContentId::SkseFiles, "Script Extender Files", "", true};
  const ModDataContentFeature::Content kSkyprocContent = {
      ModContentId::Skyproc, "SkyProc Patcher", "skyproc", false};
  const ModDataContentFeature::Content kSoundContent = {
      ModContentId::Sound, "Sound or Music", "sound", false};
  const ModDataContentFeature::Content kTextureContent = {ModContentId::Texture,
                                                          "Textures", "texture", false};
  const ModDataContentFeature::Content kMcmContent     = {
      ModContentId::Mcm, "MCM Configuration", "mcm", false};
  const ModDataContentFeature::Content kIniContent = {ModContentId::Ini, "INI Files",
                                                      "ini", false};
  const ModDataContentFeature::Content kFacegenContent = {
      ModContentId::Facegen, "FaceGen Data", "facegen", false};
  const ModDataContentFeature::Content kModgroupContent = {
      ModContentId::Modgroup, "ModGroup Files", "modgroup", false};
}  // namespace

std::vector<ModDataContentFeature::Content> mod_content_catalog() {
  return {kPluginContent,  kOptionalContent, kInterfaceContent, kMeshContent,
          kBsaContent,     kScriptContent,   kSkseContent,      kSkseFilesContent,
          kSkyprocContent, kSoundContent,    kTextureContent,   kMcmContent,
          kIniContent,     kFacegenContent,  kModgroupContent};
}

int mod_content_id_from_string(const std::string &id) {
  const std::string lc = toLower(id);
  if (lc == "plugin")
    return ModContentId::Plugin;
  if (lc == "optional")
    return ModContentId::Optional;
  if (lc == "interface")
    return ModContentId::Interface;
  if (lc == "mesh")
    return ModContentId::Mesh;
  if (lc == "bsa")
    return ModContentId::Bsa;
  if (lc == "script")
    return ModContentId::Script;
  if (lc == "skse")
    return ModContentId::Skse;
  if (lc == "skse_files")
    return ModContentId::SkseFiles;
  if (lc == "skyproc")
    return ModContentId::Skyproc;
  if (lc == "sound")
    return ModContentId::Sound;
  if (lc == "texture")
    return ModContentId::Texture;
  if (lc == "mcm")
    return ModContentId::Mcm;
  if (lc == "ini")
    return ModContentId::Ini;
  if (lc == "facegen")
    return ModContentId::Facegen;
  if (lc == "modgroup")
    return ModContentId::Modgroup;
  return -1;
}

std::string mod_content_string_from_id(int id) {
  for (const auto &c : mod_content_catalog())
    if (c.id == id)
      return c.name;
  return "";
}

std::vector<ModDataContentFeature::Content>
ModDataContentFeature::all_contents() const {
  std::vector<Content> catalog = mod_content_catalog();
  std::vector<Content> out;
  for (auto &c : catalog) {
    for (const auto &cc : custom_contents_)
      if (cc.id == c.id) {
        c = cc;
        break;
      }
    if (std::find(enabled_ids_.begin(), enabled_ids_.end(), c.id) !=
        enabled_ids_.end()) {
      out.push_back(std::move(c));
    }
  }
  return out;
}

namespace {
  bool content_enabled(const std::vector<int> &enabled, int id) {
    return std::find(enabled.begin(), enabled.end(), id) != enabled.end();
  }
}  // namespace

std::vector<int> ModDataContentFeature::contents_for(
    const std::shared_ptr<const FileTree> &tree,
    const std::string &script_extender_plugin_path) const {
  std::vector<int> out;
  if (!tree)
    return out;

  auto push = [&](int id) {
    if (content_enabled(enabled_ids_, id))
      out.push_back(id);
  };

  for (const auto &entry : *tree) {
    if (entry->is_file()) {
      const std::string suf = toLower(entry->suffix());
      if (suf == "esp" || suf == "esm" || suf == "esl") {
        push(ModContentId::Plugin);
      } else if (suf == "bsa" || suf == "ba2") {
        push(ModContentId::Bsa);
      } else if (suf == "ini" && entry->compare("meta.ini") != 0) {
        push(ModContentId::Ini);
      } else if (suf == "modgroups") {
        push(ModContentId::Modgroup);
      }
    } else {
      const std::string n = toLower(entry->name());
      if (n == "textures" || n == "icons" || n == "bookart") {
        push(ModContentId::Texture);
      } else if (n == "meshes") {
        push(ModContentId::Mesh);
      } else if (n == "interface" || n == "menus") {
        push(ModContentId::Interface);
      } else if (n == "music" || n == "sound") {
        push(ModContentId::Sound);
      } else if (n == "scripts") {
        push(ModContentId::Script);
      } else if (n == "skyproc patchers") {
        push(ModContentId::Skyproc);
      } else if (n == "mcm") {
        push(ModContentId::Mcm);
      } else if (n == "optional") {
        // MO2: an "Optional" folder only counts when it has contents.
        auto sub = entry->as_tree();
        if (sub && sub->size() > 0)
          push(ModContentId::Optional);
      }
    }
  }

  if (content_enabled(enabled_ids_, ModContentId::Facegen)) {
    if (tree->find_directory("meshes/actors/character/facegendata") ||
        tree->find_directory("textures/actors/character/facegendata")) {
      out.push_back(ModContentId::Facegen);
    }
  }

  if (!script_extender_plugin_path.empty()) {
    auto e = tree->find_directory(script_extender_plugin_path);
    if (e) {
      if (content_enabled(enabled_ids_, ModContentId::SkseFiles)) {
        out.push_back(ModContentId::SkseFiles);
      }
      if (content_enabled(enabled_ids_, ModContentId::Skse)) {
        for (const auto &f : *e) {
          if (f->has_suffix("dll")) {
            out.push_back(ModContentId::Skse);
            break;
          }
        }
      }
    }
  }

  return out;
}

namespace {
  std::filesystem::path find_dir_ci(const std::filesystem::path &base,
                                    const std::string &rel_path) {
    namespace fs = std::filesystem;
    fs::path cur = base;
    size_t pos   = 0;
    while (pos < rel_path.size()) {
      const size_t slash    = rel_path.find_first_of("/\\", pos);
      const size_t end      = (slash == std::string::npos) ? rel_path.size() : slash;
      const std::string seg = rel_path.substr(pos, end - pos);
      pos = (slash == std::string::npos) ? rel_path.size() : slash + 1;
      if (seg.empty() || seg == ".")
        continue;
      const std::string seg_lc = toLower(seg);
      std::error_code ec;
      fs::path next;
      for (fs::directory_iterator it(cur, ec), it_end; !ec && it != it_end;
           it.increment(ec)) {
        if (!it->is_directory(ec))
          continue;
        if (toLower(it->path().filename().string()) == seg_lc) {
          next = it->path();
          break;
        }
      }
      if (next.empty())
        return {};
      cur = std::move(next);
    }
    return cur;
  }

  bool dir_has_any_entry(const std::filesystem::path &dir) {
    std::error_code ec;
    std::filesystem::directory_iterator it(dir, ec), end;
    return !ec && it != end;
  }

  bool dir_has_dll(const std::filesystem::path &dir) {
    std::error_code ec;
    for (std::filesystem::directory_iterator it(dir, ec), end; !ec && it != end;
         it.increment(ec)) {
      if (!it->is_regular_file(ec))
        continue;
      const std::string name = it->path().filename().string();
      const auto dot         = name.find_last_of('.');
      if (dot != std::string::npos && toLower(name.substr(dot + 1)) == "dll")
        return true;
    }
    return false;
  }

  void push_unique_id(std::vector<int> &out, const std::vector<int> &enabled, int id) {
    if (!content_enabled(enabled, id))
      return;
    if (std::find(out.begin(), out.end(), id) == out.end())
      out.push_back(id);
  }
}  // namespace

std::vector<int> ModDataContentFeature::contents_for_folder(
    const std::filesystem::path &folder,
    const std::string &script_extender_plugin_path) const {
  std::vector<int> out;
  std::error_code ec;
  if (folder.empty() || !std::filesystem::is_directory(folder, ec))
    return out;

  bool has_meshes   = false;
  bool has_textures = false;
  std::string se_top_lc;
  if (!script_extender_plugin_path.empty()) {
    const size_t slash = script_extender_plugin_path.find_first_of("/\\");
    se_top_lc = toLower(slash == std::string::npos
                            ? script_extender_plugin_path
                            : script_extender_plugin_path.substr(0, slash));
  }
  bool has_se_top = false;

  for (std::filesystem::directory_iterator it(folder, ec), end; !ec && it != end;
       it.increment(ec)) {
    const std::string name = it->path().filename().string();
    const std::string lc   = toLower(name);
    if (it->is_regular_file(ec)) {
      const auto dot = lc.find_last_of('.');
      if (dot == std::string::npos)
        continue;
      const std::string suf = lc.substr(dot + 1);
      if (suf == "esp" || suf == "esm" || suf == "esl") {
        push_unique_id(out, enabled_ids_, ModContentId::Plugin);
      } else if (suf == "bsa" || suf == "ba2") {
        push_unique_id(out, enabled_ids_, ModContentId::Bsa);
      } else if (suf == "ini" && lc != "meta.ini") {
        push_unique_id(out, enabled_ids_, ModContentId::Ini);
      } else if (suf == "modgroups") {
        push_unique_id(out, enabled_ids_, ModContentId::Modgroup);
      }
    } else if (it->is_directory(ec)) {
      if (lc == "textures" || lc == "icons" || lc == "bookart") {
        push_unique_id(out, enabled_ids_, ModContentId::Texture);
        if (lc == "textures")
          has_textures = true;
      } else if (lc == "meshes") {
        push_unique_id(out, enabled_ids_, ModContentId::Mesh);
        has_meshes = true;
      } else if (lc == "interface" || lc == "menus") {
        push_unique_id(out, enabled_ids_, ModContentId::Interface);
      } else if (lc == "music" || lc == "sound") {
        push_unique_id(out, enabled_ids_, ModContentId::Sound);
      } else if (lc == "scripts") {
        push_unique_id(out, enabled_ids_, ModContentId::Script);
      } else if (lc == "skyproc patchers") {
        push_unique_id(out, enabled_ids_, ModContentId::Skyproc);
      } else if (lc == "mcm") {
        push_unique_id(out, enabled_ids_, ModContentId::Mcm);
      } else if (lc == "optional") {
        if (dir_has_any_entry(it->path()))
          push_unique_id(out, enabled_ids_, ModContentId::Optional);
      }
      if (!se_top_lc.empty() && lc == se_top_lc)
        has_se_top = true;
    }
  }

  if (content_enabled(enabled_ids_, ModContentId::Facegen)) {
    const bool mesh_fg =
        has_meshes && !find_dir_ci(folder, "meshes/actors/character/facegendata").empty();
    const bool tex_fg =
        !mesh_fg && has_textures &&
        !find_dir_ci(folder, "textures/actors/character/facegendata").empty();
    if (mesh_fg || tex_fg)
      push_unique_id(out, enabled_ids_, ModContentId::Facegen);
  }

  if (has_se_top && !script_extender_plugin_path.empty()) {
    const auto se_dir = find_dir_ci(folder, script_extender_plugin_path);
    if (!se_dir.empty()) {
      push_unique_id(out, enabled_ids_, ModContentId::SkseFiles);
      if (content_enabled(enabled_ids_, ModContentId::Skse) && dir_has_dll(se_dir))
        push_unique_id(out, enabled_ids_, ModContentId::Skse);
    }
  }

  std::sort(out.begin(), out.end());
  return out;
}

// -- register_game_feature_data (the 7 structured-data feature types) --

namespace {

  // First value for `key`, or "" when absent.
  std::string kv_get(const std::vector<std::pair<std::string, std::string>> &kv,
                     const std::string &key) {
    for (const auto &[k, v] : kv)
      if (k == key)
        return v;
    return "";
  }

  void split_csv(const std::string &s, std::vector<std::string> &out) {
    std::istringstream ss(s);
    std::string part;
    while (std::getline(ss, part, ',')) {
      auto st = part.find_first_not_of(" \t");
      auto en = part.find_last_not_of(" \t");
      if (st == std::string::npos)
        continue;
      out.push_back(part.substr(st, en - st + 1));
    }
  }

}  // namespace

std::shared_ptr<const ModDataCheckerFeature>
data_checker_for(const GameKnowledge &knowledge, const std::string &game_id) {
  if (auto feature =
          Game::Features::Registry::instance().resolve_mod_data_checker(game_id)) {
    return feature;
  }
  std::vector<std::string> folders;
  std::vector<std::string> extensions;
  split_csv(knowledge.get(game_id, "mod_valid_dirs", ""), folders);
  split_csv(knowledge.get(game_id, "mod_valid_exts", ""), extensions);
  if (folders.empty() && extensions.empty())
    return nullptr;
  return std::make_shared<const ModDataCheckerFeature>(std::move(folders),
                                                       std::move(extensions));
}

std::shared_ptr<const ModDataContentFeature>
mod_data_content_for(const GameKnowledge &knowledge, const std::string &game_id) {
  if (auto feature =
          Game::Features::Registry::instance().resolve_feature<ModDataContentFeature>(
              game_id)) {
    return feature;
  }
  std::vector<std::string> extensions;
  split_csv(knowledge.get(game_id, "mod_valid_exts", ""), extensions);
  bool is_bethesda = false;
  for (const auto &ext : extensions) {
    const std::string lc = toLower(ext);
    if (lc == "esp" || lc == "esm" || lc == "esl") {
      is_bethesda = true;
      break;
    }
  }
  if (!is_bethesda)
    return nullptr;
  std::vector<int> enabled;
  enabled.reserve(ModContentId::Count);
  for (int id = 0; id < ModContentId::Count; ++id)
    enabled.push_back(id);
  return std::make_shared<const ModDataContentFeature>(std::move(enabled));
}

std::string script_extender_plugin_path_for(const GameKnowledge &knowledge,
                                            const std::string &game_id) {
  if (auto feature =
          Game::Features::Registry::instance().resolve_feature<ScriptExtenderFeature>(
              game_id)) {
    if (!feature->plugin_path().empty())
      return feature->plugin_path();
  }
  return knowledge.get(game_id, "script_extender_plugin_path", "");
}

bool register_game_feature_data(
    const std::string &game_id, const std::string &feature_type, int priority,
    const std::vector<std::pair<std::string, std::string>> &kv,
    const std::string &source, const void *owner) {
  if (game_id.empty() || feature_type.empty()) {
    Logger::instance().warn(
        "register_game_feature_data: empty game_id/feature_type - ignored");
    return false;
  }

  std::shared_ptr<GameFeature> feature;
  if (feature_type == "data_archives") {
    std::vector<std::string> archives;
    split_csv(kv_get(kv, "vanilla_archives"), archives);
    auto section = kv_get(kv, "archive_list_section");
    feature = std::make_shared<DataArchivesFeature>(
        std::move(archives), section.empty() ? "Archive" : section,
        kv_get(kv, "archive_list_key"));
  } else if (feature_type == "script_extender") {
    feature = std::make_shared<ScriptExtenderFeature>(
        kv_get(kv, "binary"), kv_get(kv, "plugin_path"), kv_get(kv, "loader_name"),
        kv_get(kv, "savegame_extension"));
  } else if (feature_type == "save_game_info") {
    std::vector<std::string> extensions;
    split_csv(kv_get(kv, "extensions"), extensions);
    feature = std::make_shared<SaveGameInfoFeature>(std::move(extensions));
  } else if (feature_type == "local_savegames") {
    feature = std::make_shared<LocalSavegamesFeature>(kv_get(kv, "saves_subpath"),
                                                      kv_get(kv, "ini_file"));
  } else if (feature_type == "unmanaged_mods") {
    std::vector<std::string> mods;
    split_csv(kv_get(kv, "mods"), mods);
    feature = std::make_shared<UnmanagedModsFeature>(std::move(mods));
  } else if (feature_type == "bsa_invalidation") {
    feature = std::make_shared<BSAInvalidationFeature>(kv_get(kv, "bsa_name"),
                                                       kv_get(kv, "bsa_version"));
  } else if (feature_type == "mod_data_content") {
    std::vector<int> enabled;
    std::vector<std::string> ids;
    split_csv(kv_get(kv, "enabled"), ids);
    for (const auto &id : ids) {
      int v = mod_content_id_from_string(id);
      if (v >= 0)
        enabled.push_back(v);
    }
    std::vector<ModDataContentFeature::Content> custom;
    const std::string prefix = "content:";
    for (const auto &[k, v] : kv) {
      if (k.rfind(prefix, 0) != 0)
        continue;
      int id = mod_content_id_from_string(k.substr(prefix.size()));
      if (id < 0)
        continue;
      ModDataContentFeature::Content c;
      c.id            = id;
      const size_t p1 = v.find('|');
      if (p1 == std::string::npos) {
        c.name = v;
      } else {
        c.name          = v.substr(0, p1);
        const size_t p2 = v.find('|', p1 + 1);
        if (p2 == std::string::npos) {
          c.icon = v.substr(p1 + 1);
        } else {
          c.icon                 = v.substr(p1 + 1, p2 - p1 - 1);
          const std::string flag = toLower(v.substr(p2 + 1));
          c.filter_only          = (flag == "1" || flag == "true" || flag == "filter");
        }
      }
      custom.push_back(std::move(c));
    }
    feature =
        std::make_shared<ModDataContentFeature>(std::move(enabled), std::move(custom));
  } else {
    Logger::instance().warn("register_game_feature_data: unknown feature type '" +
                            feature_type + "' - ignored");
    return false;
  }

  return Game::Features::Registry::instance().register_feature(
      game_id, feature_type, priority, std::move(feature), source, owner);
}

}  // namespace engine
