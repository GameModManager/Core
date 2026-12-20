#pragma once

#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace engine {

// Header-only so prefix resolution can use the same reader without linking
// the platform library against the engine.
namespace steam_metadata {
  namespace fs = std::filesystem;

  inline std::string display_path(const fs::path &path) {
    const auto utf8 = path.u8string();
    return {reinterpret_cast<const char *>(utf8.data()), utf8.size()};
  }

  // Steam writes quoted KeyValues pairs and nested sections. Keep the section
  // stack so app IDs in "apps" cannot be mistaken for legacy library paths.
  template <typename Visitor>
  bool read_pairs(const fs::path &file, Visitor visit) {
    std::error_code ec;
    if (!fs::is_regular_file(file, ec)) {
      if (ec && ec != std::errc::no_such_file_or_directory)
        std::clog << "Cannot inspect Steam metadata " << display_path(file) << ": " << ec.message() << '\n';
      return false;
    }
    std::ifstream in(file, std::ios::binary);
    if (!in) {
      std::clog << "Cannot open Steam metadata " << display_path(file) << '\n';
      return false;
    }
    if (in.peek() == 0xef) {
      in.get();
      if (in.get() != 0xbb || in.get() != 0xbf)
        return false;
    }
    auto skip = [&] {
      while (in >> std::ws && in.peek() == '/') {
        in.get();
        if (in.get() != '/')
          return false;
        std::string comment;
        std::getline(in, comment);
      }
      return !in.bad();
    };
    auto quoted = [&](std::string &text) {
      if (in.get() != '"')
        return false;
      char ch;
      while (in.get(ch)) {
        if (ch == '"')
          return true;
        if (ch == '\0' || ch == '\n' || ch == '\r')
          return false;
        if (ch == '\\' && (in.peek() == '\\' || in.peek() == '"'))
          in.get(ch);
        text += ch;
      }
      return false;
    };
    std::vector<std::string> sections;
    while (skip()) {
      if (in.eof())
        return sections.empty();
      if (in.peek() == '}') {
        if (sections.empty())
          return false;
        in.get();
        sections.pop_back();
        continue;
      }
      std::string key, value;
      if (!quoted(key) || !skip())
        return false;
      if (in.peek() == '{') {
        in.get();
        sections.push_back(std::move(key));
      } else {
        if (!quoted(value))
          return false;
        visit(sections, key, value);
      }
    }
    return false;
  }

  inline std::vector<fs::path> libraries(const fs::path &root) {
    std::vector<fs::path> paths;
    auto add = [&](const fs::path &path) {
      std::error_code ec;
      if (!path.is_absolute() || !fs::is_directory(path / "steamapps", ec)) {
        std::clog << "Unavailable Steam library " << display_path(path) << ": "
                  << (ec ? ec.message() : "missing steamapps") << '\n';
        return;
      }
      for (const auto &known : paths)
        if (known == path || fs::equivalent(known, path, ec))
          return;
      paths.push_back(path);
    };
    auto numbered = [](const std::string &s) {
      return !s.empty() && s.find_first_not_of("0123456789") == std::string::npos;
    };
    const auto index = root / "steamapps" / "libraryfolders.vdf";
    read_pairs(index, [&](const auto &sections, const auto &key, const auto &value) {
      if (sections.empty() || (sections[0] != "libraryfolders" &&
                               sections[0] != "LibraryFolders"))
        return;
      if ((sections.size() == 1 && numbered(key)) ||
          (sections.size() == 2 && numbered(sections[1]) && key == "path")) {
        try {
          add(fs::u8path(value));
        } catch (const fs::filesystem_error &) {
          std::clog << "Invalid Steam library path encoding\n";
        }
      }
    });
    add(root);
    return paths;
  }
}  // namespace steam_metadata

struct DetectedGame {
  std::string game_id;
  std::string name;
  uint32_t steam_appid = 0;
  std::filesystem::path install_path;
};

class GameDetector {
public:
  struct SteamPaths {
    std::filesystem::path steam_root;
    std::vector<std::filesystem::path> library_folders;
  };

  static std::vector<DetectedGame> detect_steam_games(uint32_t steam_appid,
                                                      const std::string &game_id,
                                                      const std::string &game_name);

  static std::vector<DetectedGame> detect_steam_games_multi(
      const std::vector<std::pair<uint32_t, std::pair<std::string, std::string>>>
          &games);

private:
  static std::optional<SteamPaths> find_steam();
  static std::optional<std::filesystem::path>
  find_app_install(const std::filesystem::path &library_folder, uint32_t appid);
};

}  // namespace engine
