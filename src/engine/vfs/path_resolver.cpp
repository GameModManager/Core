#include "path_resolver.h"

#include "platform/platform.h"
#include "engine/log/logger.h"

#include <algorithm>
#include <cctype>
#include <system_error>

namespace engine::vfs {

namespace {

  // Lowercase a copy of the string.
  [[nodiscard]] std::string to_lower(std::string s) {
    std::transform(s.begin(), s.end(), s.begin(), [](unsigned char c) {
      return static_cast<char>(std::tolower(c));
    });
    return s;
  }

  // Translate Windows backslash separators to '/'.
  [[nodiscard]] std::string normalize_separators(std::string p) {
    std::replace(p.begin(), p.end(), '\\', '/');
    return p;
  }

  // Reject parent traversal and embedded drive roots before joining components.
  [[nodiscard]] bool has_parent_escape(std::string_view rel) {
    const std::filesystem::path p(rel);
    return std::any_of(p.begin(), p.end(), [](const std::filesystem::path &part) {
      return part == ".." || part.has_root_path();
    });
  }

}  // namespace

struct PathResolver::Impl {
  std::filesystem::path root;
  NameCompare cmp = NameCompare::CaseInsensitive;

  // Keep the physical spelling in the key: Meshes and meshes can coexist.
  struct Listing {
    std::filesystem::file_time_type modified;
    std::unordered_map<std::string, std::vector<std::string>> names;
  };
  std::unordered_map<std::filesystem::path, std::shared_ptr<const Listing>> dir_index;
  std::shared_mutex index_mu;

  std::string key(const std::string &name) const {
    return cmp == NameCompare::CaseInsensitive ? to_lower(name) : name;
  }

  std::shared_ptr<const Listing> listing(const std::filesystem::path &dir, std::error_code &ec) {
    auto modified = std::filesystem::last_write_time(dir, ec);
    if (ec)
      return {};
    {
      std::shared_lock lock(index_mu);
      auto it = dir_index.find(dir);
      if (it != dir_index.end() && it->second->modified == modified)
        return it->second;
    }

    std::unique_lock lock(index_mu);
    modified = std::filesystem::last_write_time(dir, ec);
    if (ec)
      return {};
    auto cached = dir_index.find(dir);
    if (cached != dir_index.end() && cached->second->modified == modified)
      return cached->second;

    auto result = std::make_shared<Listing>();
    result->modified = modified;
    for (std::filesystem::directory_iterator it(dir, ec), end; !ec && it != end;
         it.increment(ec)) {
      const auto name = it->path().filename().string();
      result->names[key(name)].push_back(name);
    }
    if (ec)
      return {};
    for (auto &[_, names] : result->names)
      std::sort(names.begin(), names.end());
    if (std::filesystem::last_write_time(dir, ec) == modified && !ec)
      dir_index[dir] = result;
    return result;
  }

  // Depth-first, exact spelling first. For creation keep the longest existing
  // directory prefix only after exhausting all possible complete matches.
  std::optional<std::filesystem::path> walk(const std::filesystem::path &rel,
                                             bool createDirs, std::error_code &error) {
    // An alternate spelling may succeed. Report lookup errors only on exhaustion.
    std::error_code first_error;
    auto remember = [&](std::error_code ec) {
      if (ec && ec != std::errc::no_such_file_or_directory && !first_error)
        first_error = ec;
    };
    std::vector<std::string> parts;
    for (const auto &part : rel)
      if (!part.empty() && part != ".")
        parts.push_back(part.string());

    using Candidate = std::pair<std::filesystem::path, size_t>;
    std::vector<Candidate> pending{{root, 0}};
    Candidate best{root, 0};
    while (!pending.empty()) {
      auto [dir, depth] = std::move(pending.back());
      pending.pop_back();
      std::error_code ec;
      if (depth && (createDirs || depth < parts.size()) &&
          !std::filesystem::is_directory(dir, ec)) {
        remember(ec);
        continue;
      }
      if (depth == parts.size()) {
        if (!depth || std::filesystem::exists(dir, ec))
          return dir;
        remember(ec);
        continue;
      }
      if (createDirs && depth > best.second)
        best = {dir, depth};
      const auto entries = listing(dir, ec);
      if (!entries)
        remember(ec);
      const auto &part = parts[depth];
      const auto folded = key(part);
      if (!entries || !entries->names.contains(folded)) {
        // Native case folding can cover characters outside to_lower's range.
        if (cmp == NameCompare::CaseInsensitive &&
            filesystem_is_case_insensitive(dir) &&
            std::filesystem::exists(dir / part, ec))
          pending.emplace_back(dir / part, depth + 1);
        remember(ec);
        continue;
      }
      const auto &names = entries->names.at(folded);
      bool exact = false;
      for (auto it = names.rbegin(); it != names.rend(); ++it) {
        if (*it == part)
          exact = true;
        else
          pending.emplace_back(dir / *it, depth + 1);
      }
      if (exact)
        pending.emplace_back(dir / part, depth + 1);
      else if (names.size() > 1)
        Logger::instance().warn("Ambiguous case-insensitive path " +
                                (dir / part).string() + ": trying " +
                                names.front() + " first");
    }
    if (!createDirs) {
      error = first_error;
      return std::nullopt;
    }
    for (auto i = best.second; i < parts.size(); ++i)
      best.first /= parts[i];
    return best.first;
  }
};

PathResolver::PathResolver(std::filesystem::path root, NameCompare cmp)
    : impl_(std::make_unique<Impl>()) {
  impl_->root = std::move(root);
  impl_->cmp  = cmp;
}

PathResolver::~PathResolver()                                   = default;
PathResolver::PathResolver(PathResolver &&) noexcept            = default;
PathResolver &PathResolver::operator=(PathResolver &&) noexcept = default;

const std::filesystem::path &PathResolver::root() const {
  return impl_->root;
}

bool PathResolver::is_native_ci() const {
  return filesystem_is_case_insensitive(impl_->root);
}

std::string PathResolver::normalize(std::string_view game_rel) const {
  std::string p = normalize_separators(std::string(game_rel));
  if (impl_->cmp == NameCompare::CaseInsensitive) {
    std::transform(p.begin(), p.end(), p.begin(), [](unsigned char c) {
      return static_cast<char>(std::tolower(c));
    });
  }
  return p;
}

// Walk `rel` (already separator-normalized, non-absolute, no "..") to its real
// on-disk absolute path, matching each component case-insensitively against the
// tree and caching every directory scanned. Returns nullopt when a component is
// not found.
std::optional<std::filesystem::path>
PathResolver::walk_to_absolute(PathResolver::Impl &self, const std::string &rel,
                               std::error_code &ec) {
  return self.walk(rel, false, ec);
}

// Walk `rel` (already separator-normalized, non-absolute, no "..") to the
// directory that contains its final component, matching every directory
// component case-insensitively against the tree and caching every directory
// scanned. Unlike walk_to_absolute, a component that does not exist on disk is
// kept at its requested spelling (the caller will create it) instead of
// failing, and the final filename component is never matched. Returns the
// resolved directory absolute path.
std::filesystem::path PathResolver::walk_to_dir(PathResolver::Impl &self,
                                                const std::string &rel) {
  std::error_code ec;
  return *self.walk(std::filesystem::path(rel).parent_path(), true, ec);
}

std::filesystem::path PathResolver::resolve_dir(std::string_view game_rel) const {
  const std::string rel = normalize_separators(std::string(game_rel));
  if (rel.empty())
    return impl_->root;
  const std::filesystem::path relp(rel);
  if (relp.has_root_path())
    return impl_->root;
  if (has_parent_escape(rel))
    return impl_->root;
  return PathResolver::walk_to_dir(*impl_, rel);
}

std::optional<GameFile> PathResolver::resolve(std::string_view game_rel) const {
  std::error_code ec;
  return resolve(game_rel, ec);
}

std::optional<GameFile> PathResolver::resolve(std::string_view game_rel,
                                              std::error_code &ec) const {
  ec.clear();
  const std::string rel = normalize_separators(std::string(game_rel));
  if (rel.empty()) {
    return std::nullopt;
  }
  const std::filesystem::path relp(rel);
  if (relp.has_root_path()) {
    return std::nullopt;
  }
  if (has_parent_escape(rel)) {
    return std::nullopt;
  }
  const auto abs = PathResolver::walk_to_absolute(*impl_, rel, ec);
  if (!abs) {
    return std::nullopt;
  }
  return GameFile{*abs, normalize(game_rel), std::string(game_rel)};
}

bool PathResolver::exists(std::string_view game_rel) const {
  const std::string rel = normalize_separators(std::string(game_rel));
  if (rel.empty()) {
    return false;
  }
  const std::filesystem::path relp(rel);
  if (relp.has_root_path()) {
    return false;
  }
  if (has_parent_escape(rel)) {
    return false;
  }
  std::error_code ec;
  return PathResolver::walk_to_absolute(*impl_, rel, ec).has_value();
}

std::vector<GameFile> PathResolver::list(std::string_view dir_rel) const {
  const std::string rel = normalize_separators(std::string(dir_rel));
  if (!rel.empty()) {
    const std::filesystem::path relp(rel);
    if (relp.has_root_path()) {
      return {};
    }
    if (has_parent_escape(rel)) {
      return {};
    }
  }

  std::error_code walk_ec;
  const auto abs_dir = PathResolver::walk_to_absolute(*impl_, rel, walk_ec);
  if (!abs_dir) {
    return {};
  }

  std::vector<GameFile> out;
  if (const auto entries = impl_->listing(*abs_dir, walk_ec)) {
    for (const auto &[_, names] : entries->names) {
      for (const auto &name : names) {
        const auto entry_rel = rel.empty() ? name : rel + "/" + name;
        out.emplace_back(GameFile{*abs_dir / name, normalize(entry_rel), entry_rel});
      }
    }
  }
  return out;
}

void PathResolver::invalidate(std::string_view game_rel) {
  auto rel = std::filesystem::path(normalize(game_rel)).lexically_normal();
  if (!rel.empty() && !rel.has_filename())
    rel = rel.parent_path();
  if (rel == ".")
    rel.clear();
  const auto target = rel.generic_string();
  const auto prefix = target + "/";
  const auto parent = rel.parent_path().generic_string();
  std::unique_lock lock(impl_->index_mu);
  std::erase_if(impl_->dir_index, [&](const auto &entry) {
    if (entry.first == impl_->root)
      return parent.empty() || rel.empty();
    const auto key =
        normalize(entry.first.lexically_relative(impl_->root).generic_string());
    return rel.empty() || key == parent || key == target ||
           key.starts_with(prefix);
  });
}

void PathResolver::invalidate_all() {
  std::unique_lock<std::shared_mutex> lock(impl_->index_mu);
  impl_->dir_index.clear();
}

}  // namespace engine::vfs
