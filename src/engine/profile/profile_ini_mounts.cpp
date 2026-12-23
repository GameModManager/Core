#include "engine/profile/profile_ini_mounts.h"

#include <algorithm>
#include <cctype>
#include <map>
#include <system_error>

namespace engine::profile {
namespace fs = std::filesystem;

namespace {

std::string lower(std::string s) {
  std::transform(s.begin(), s.end(), s.begin(),
                 [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
  return s;
}

// Regular game INIs by lower-cased file name -> real path. Symlinks and
// special files are skipped so a bind never follows a planted link.
std::map<std::string, fs::path> game_inis(const fs::path &dir) {
  std::map<std::string, fs::path> out;
  std::error_code ec;
  for (fs::directory_iterator it(dir, ec), end; !ec && it != end; it.increment(ec)) {
    const auto status = it->symlink_status(ec);
    if (ec || !fs::is_regular_file(status) || !is_profile_game_ini(it->path()))
      continue;
    out.emplace(lower(it->path().filename().string()), it->path());
  }
  return out;
}

}  // namespace

bool is_profile_game_ini(const fs::path &file) {
  const auto name = lower(file.filename().string());
  if (name.size() < 5 || !name.ends_with(".ini"))
    return false;
  return name != "settings.ini" && name != "initweaks.ini" && name != "savepath.ini" &&
         !name.ends_with(".gmm-savepath.ini") && name != "meta.ini";
}

bool profile_ini_mounts(const fs::path &profile_dir, const fs::path &mygames_dir,
                        std::vector<BindMount> &mounts, std::string &error) {
  std::error_code ec;
  if (profile_dir.empty() || mygames_dir.empty() || !fs::is_directory(profile_dir, ec))
    return true;
  const auto real = game_inis(mygames_dir);
  auto profile = game_inis(profile_dir);

  for (const auto &[key, path] : real) {
    if (profile.count(key))
      continue;
    const auto copy = profile_dir / path.filename();
    fs::copy_file(path, copy, fs::copy_options::none, ec);
    if (ec) {
      error = "Cannot copy " + path.string() + " into the profile: " + ec.message();
      return false;
    }
    profile.emplace(key, copy);
  }
  for (const auto &[key, path] : profile) {
    const auto found = real.find(key);
    mounts.push_back({path, found != real.end() ? found->second
                                                : mygames_dir / path.filename()});
  }
  return true;
}

}  // namespace engine::profile
