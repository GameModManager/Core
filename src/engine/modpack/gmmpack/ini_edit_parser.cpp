#include "engine/modpack/gmmpack/ini_edit_parser.h"

#include <stdexcept>

namespace engine::gmmpack {

IniEntry parse_ini_entry(const nlohmann::json &j) {
  std::string error;
  auto file = modpack::parse_ini_document(j, &error);
  if (!file)
    throw std::invalid_argument(error);

  IniEntry ie;
  ie.target_file = std::move(file->target_file);
  for (auto &t : file->tweaks) {
    IniTweak tweak;
    tweak.id = std::move(t.id);
    tweak.name = std::move(t.name);
    tweak.status = t.status == modpack::TweakStatus::Required ? "required" : "recommended";
    tweak.enabled = t.enabled;
    tweak.content = std::move(t.content);
    if (t.source_mod_id) {
      tweak.source_mod_id = std::move(*t.source_mod_id);
      tweak.has_source_mod_id = true;
    }
    ie.tweaks.push_back(std::move(tweak));
  }
  return ie;
}

modpack::IniEditFile to_edit_file(const IniEntry &entry) {
  modpack::IniEditFile file;
  file.target_file = entry.target_file;
  for (const auto &tweak : entry.tweaks) {
    modpack::IniTweak out;
    out.id      = tweak.id;
    out.name    = tweak.name;
    out.status  = tweak.status == "required" ? modpack::TweakStatus::Required
                                             : modpack::TweakStatus::Recommended;
    out.enabled = tweak.enabled;
    if (tweak.has_source_mod_id)
      out.source_mod_id = tweak.source_mod_id;
    out.content = tweak.content;
    file.tweaks.push_back(std::move(out));
  }
  return file;
}

}  // namespace engine::gmmpack
