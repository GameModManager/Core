// OverlayFsLauncher::strip_markers: overlayfs bookkeeping must not outlive a
// launch, real files must.

#include "engine/deploy/launch/overlay_launcher.h"

#include <catch2/catch_test_macros.hpp>

#ifdef __linux__
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <sys/xattr.h>

#include <filesystem>
#include <fstream>

namespace fs = std::filesystem;

TEST_CASE("whiteouts and opaque markers are removed, real files are kept") {
  const auto root = fs::temp_directory_path() / "gmm_strip_markers";
  fs::remove_all(root);
  fs::create_directories(root / "dir/sub");
  std::ofstream(root / "dir/new.txt") << "keep";
  std::ofstream(root / "plain.txt") << "keep";

  // A whiteout is a 0:0 character device; an unprivileged process may make one.
  if (mknod((root / "gone.txt").c_str(), S_IFCHR, makedev(0, 0)) != 0)
    SKIP("cannot create a whiteout device here");
  REQUIRE(mknod((root / "dir/sub/gone2.txt").c_str(), S_IFCHR, makedev(0, 0)) == 0);
  const bool has_xattr =
      setxattr((root / "dir").c_str(), "user.overlay.opaque", "y", 1, 0) == 0;

  const auto removed = engine::OverlayFsLauncher::strip_markers(root);

  CHECK(removed == (has_xattr ? 3u : 2u));
  CHECK_FALSE(fs::exists(root / "gone.txt"));
  CHECK_FALSE(fs::exists(root / "dir/sub/gone2.txt"));
  CHECK(fs::exists(root / "plain.txt"));
  CHECK(fs::exists(root / "dir/new.txt"));
  if (has_xattr)
    CHECK(getxattr((root / "dir").c_str(), "user.overlay.opaque", nullptr, 0) < 0);
  CHECK(engine::OverlayFsLauncher::strip_markers(root) == 0);
  fs::remove_all(root);
}

TEST_CASE("a symlink to a directory is never followed") {
  const auto root = fs::temp_directory_path() / "gmm_strip_markers_link";
  fs::remove_all(root);
  fs::create_directories(root / "outside");
  fs::create_directories(root / "upper");
  if (mknod((root / "outside/w").c_str(), S_IFCHR, makedev(0, 0)) != 0)
    SKIP("cannot create a whiteout device here");
  fs::create_directory_symlink(root / "outside", root / "upper/link");
  CHECK(engine::OverlayFsLauncher::strip_markers(root / "upper") == 0);
  CHECK(fs::exists(root / "outside/w"));
  fs::remove_all(root);
}
#endif
