#include "engine/plugin_host/builtin_diagnostics.h"

#include <algorithm>
#include <cctype>
#include <sstream>

namespace engine {

namespace {

  std::string to_lower_ascii(std::string s) {
    std::transform(s.begin(), s.end(), s.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return s;
  }

  std::string html_escape(const std::string &in) {
    std::string out;
    out.reserve(in.size());
    for (char c : in) {
      switch (c) {
      case '&': out += "&amp;"; break;
      case '<': out += "&lt;"; break;
      case '>': out += "&gt;"; break;
      case '"': out += "&quot;"; break;
      case '\'': out += "&#39;"; break;
      default: out += c; break;
      }
    }
    return out;
  }

  bool directory_has_regular_file(const std::filesystem::path &dir) {
    if (dir.empty())
      return false;
    std::error_code ec;
    if (!std::filesystem::is_directory(dir, ec) || ec)
      return false;
    for (std::filesystem::recursive_directory_iterator it(
             dir, std::filesystem::directory_options::skip_permission_denied, ec),
         end;
         !ec && it != end; it.increment(ec)) {
      std::error_code entry_ec;
      if (it->is_regular_file(entry_ec) && !entry_ec)
        return true;
    }
    return false;
  }

  std::filesystem::path overwrite_check_root(const DiagnosticSnapshot &snapshot) {
    if (snapshot.overwrite_dir.empty())
      return {};
    if (snapshot.mods_subpath.empty())
      return snapshot.overwrite_dir;
    const auto sub = snapshot.overwrite_dir / snapshot.mods_subpath;
    std::error_code ec;
    if (std::filesystem::is_directory(sub, ec) && !ec)
      return sub;
    return snapshot.overwrite_dir;
  }

}  // namespace

bool game_checks_form_43(const std::string &game_id) {
  const std::string id = to_lower_ascii(game_id);
  return id == "skyrimse" || id == "skyrimspecialedition" || id == "skyrim_se" ||
         id == "skyrimse_gog" || id == "skyrimvr";
}

std::vector<DiagnoseRegistry::Problem>
collect_builtin_diagnostics(const DiagnosticSnapshot &snapshot,
                            const DiagnosticActions &actions) {
  std::vector<DiagnoseRegistry::Problem> out;

  // 1. Form 43 plugins (Skyrim SE/AE/VR).
  if (snapshot.check_form_43) {
    std::vector<const DiagnosticPluginEntry *> legacy;
    for (const auto &p : snapshot.plugins) {
      if (p.form_version > 0 && p.form_version < 44)
        legacy.push_back(&p);
    }
    if (!legacy.empty()) {
      std::ostringstream full;
      full << "<p>The following plugins have an older TES4 form version (below 44). "
              "Old Skyrim (Form 43) plugins can cause instability or save issues in "
              "Skyrim Special Edition / AE. Re-save them in the Creation Kit for "
              "Special Edition if they are not known-safe.</p><ul>";
      for (const auto *p : legacy) {
        full << "<li><b>" << html_escape(p->name) << "</b> (Form " << p->form_version
             << (p->enabled ? ", enabled" : ", disabled") << ")</li>";
      }
      full << "</ul>";

      DiagnoseRegistry::Problem prob;
      prob.short_description =
          "Plugins with older form version (" + std::to_string(legacy.size()) + ")";
      prob.full_description = full.str();
      out.push_back(std::move(prob));
    }
  }

  // 2. Missing masters on enabled plugins.
  {
    std::vector<const DiagnosticPluginEntry *> broken;
    for (const auto &p : snapshot.plugins) {
      if (p.enabled && !p.missing_masters.empty())
        broken.push_back(&p);
    }
    if (!broken.empty()) {
      std::ostringstream full;
      full << "<p>The following enabled plugins are missing required master files. "
              "The game will likely crash on startup until the missing masters are "
              "installed and enabled, or these plugins are disabled.</p><ul>";
      for (const auto *p : broken) {
        full << "<li><b>" << html_escape(p->name) << "</b> requires: ";
        for (size_t i = 0; i < p->missing_masters.size(); ++i) {
          if (i > 0)
            full << ", ";
          full << html_escape(p->missing_masters[i]);
        }
        full << "</li>";
      }
      full << "</ul>";

      DiagnoseRegistry::Problem prob;
      prob.short_description =
          "Missing masters (" + std::to_string(broken.size()) + ")";
      prob.full_description = full.str();
      out.push_back(std::move(prob));
    }
  }

  // 3. Dual light + medium flagged plugins.
  {
    std::vector<const DiagnosticPluginEntry *> dual;
    for (const auto &p : snapshot.plugins) {
      if (p.is_light_flagged && p.is_medium_flagged)
        dual.push_back(&p);
    }
    if (!dual.empty()) {
      std::ostringstream full;
      full << "<p>The following plugins have both the light (ESL) and medium (ESH) "
              "header flags set. This combination is invalid and may cause the game "
              "to ignore or mis-index records.</p><ul>";
      for (const auto *p : dual)
        full << "<li><b>" << html_escape(p->name) << "</b></li>";
      full << "</ul>";

      DiagnoseRegistry::Problem prob;
      prob.short_description =
          "Plugins flagged as both light and medium (" + std::to_string(dual.size()) + ")";
      prob.full_description = full.str();
      out.push_back(std::move(prob));
    }
  }

  // 4. Files in Overwrite.
  if (directory_has_regular_file(overwrite_check_root(snapshot))) {
    DiagnoseRegistry::Problem prob;
    prob.short_description = "There are files in your Overwrite folder";
    prob.full_description =
        "<p>Files in the Overwrite folder have the highest priority and win over "
        "every enabled mod. Move generated files into a dedicated mod or clear "
        "Overwrite if they are unwanted.</p>";
    if (actions.open_overwrite) {
      prob.has_guided_fix   = 1;
      prob.start_guided_fix = actions.open_overwrite;
    }
    out.push_back(std::move(prob));
  }

  // 5. Failed plugins (MO2 PluginContainer parity).
  if (!snapshot.failed_plugins.empty()) {
    std::ostringstream full;
    full << "<p>The following plugins could not be loaded. The reason may be "
            "missing dependencies, an ABI mismatch, or an interrupted previous "
            "load:</p><ul>";
    for (const auto &f : snapshot.failed_plugins) {
      const std::string name = std::filesystem::path(f.path).filename().string();
      full << "<li><b>" << html_escape(name.empty() ? f.path : name) << "</b>";
      if (!f.detail.empty())
        full << ": " << html_escape(f.detail);
      full << "</li>";
    }
    full << "</ul>";

    DiagnoseRegistry::Problem prob;
    prob.short_description =
        "Some plugins could not be loaded (" +
        std::to_string(snapshot.failed_plugins.size()) + ")";
    prob.full_description = full.str();
    out.push_back(std::move(prob));
  }

  return out;
}

}  // namespace engine
