// DeployLedger: v2 round trip (incl. awkward paths), v1 compatibility, and the
// "is this still ours?" check that cleanup relies on.

#include "engine/deploy/deploy_ledger.h"

#include <catch2/catch_test_macros.hpp>

#include <filesystem>
#include <fstream>

using engine::DeployLedger;
using engine::LedgerEntry;
using engine::TargetState;
namespace fs = std::filesystem;

namespace {
struct TempDir {
  fs::path path;
  TempDir() {
    path = fs::temp_directory_path() / ("gmm_ledger_test_" + std::to_string(::rand()));
    fs::create_directories(path);
  }
  ~TempDir() {
    std::error_code ec;
    fs::remove_all(path, ec);
  }
};
void write(const fs::path &p, const std::string &s) {
  fs::create_directories(p.parent_path());
  std::ofstream(p) << s;
}
}  // namespace

TEST_CASE("ledger v2 round-trips kinds and awkward paths", "[deploy][ledger]") {
  TempDir d;
  DeployLedger l;
  LedgerEntry link;
  link.source = "/mods/a/b.esp";
  link.kind   = LedgerEntry::Kind::Link;
  LedgerEntry copy;
  copy.source = "/mods/a/x.exe";
  copy.kind   = LedgerEntry::Kind::Copy;
  copy.size   = 1234;
  copy.mtime  = -42;
  copy.owner = "Mod A";
  copy.root = "/game";
  copy.backup_root = "/game/Original_Files";
  copy.parked = "_drift/1/we\tird\nname\\.exe";
  copy.staged = ".gmm-pending-1/0";
  l.entries["/game/Data/b.esp"]        = link;
  l.entries["/game/we\tird\nname\\.exe"] = copy;
  REQUIRE(l.save(d.path / "ledger"));

  const auto r = DeployLedger::load(d.path / "ledger");
  REQUIRE(r.valid());
  REQUIRE(r.entries.size() == 2);
  const auto &c = r.entries.at("/game/we\tird\nname\\.exe");
  REQUIRE(c.kind == LedgerEntry::Kind::Copy);
  REQUIRE(c.size == 1234);
  REQUIRE(c.mtime == -42);
  REQUIRE(c.owner == copy.owner);
  REQUIRE(c.root == copy.root);
  REQUIRE(c.backup_root == copy.backup_root);
  REQUIRE(c.parked == copy.parked);
  REQUIRE(c.staged == copy.staged);
  REQUIRE(c.source == fs::path("/mods/a/x.exe"));
  REQUIRE(r.entries.at("/game/Data/b.esp").kind == LedgerEntry::Kind::Link);
}

TEST_CASE("ledger v1 files still load", "[deploy][ledger]") {
  TempDir d;
  write(d.path / "ledger", "/game/a.esp\t/mods/m/a.esp\n/game/b.esp\t/mods/m/b.esp\n");
  const auto r = DeployLedger::load(d.path / "ledger");
  REQUIRE(r.valid());
  REQUIRE(r.entries.size() == 2);
  REQUIRE(r.entries.at("/game/a.esp").kind == LedgerEntry::Kind::Unknown);
  REQUIRE(r.sources().at("/game/b.esp") == fs::path("/mods/m/b.esp"));
}

TEST_CASE("state_of recognises what is still ours", "[deploy][ledger]") {
  TempDir d;
  const auto src = d.path / "mods" / "a.txt";
  write(src, "mod");

  SECTION("symlink") {
    const auto t = d.path / "game" / "a.txt";
    fs::create_directories(t.parent_path());
    fs::create_symlink(src, t);
    const auto e = DeployLedger::describe(t, src);
    REQUIRE(e.kind == LedgerEntry::Kind::Link);
    REQUIRE(DeployLedger::state_of(t, e) == TargetState::Ours);

    fs::remove(t);
    REQUIRE(DeployLedger::state_of(t, e) == TargetState::Missing);

    write(t, "user file");  // a real file replaced our link
    REQUIRE(DeployLedger::state_of(t, e) == TargetState::Changed);
  }

  SECTION("copy") {
    const auto t = d.path / "game" / "tool.exe";
    write(t, "copy-of-exe");
    const auto e = DeployLedger::describe(t, src);
    REQUIRE(e.kind == LedgerEntry::Kind::Copy);
    REQUIRE(DeployLedger::state_of(t, e) == TargetState::Ours);

    write(t, "the user replaced this file with something longer");
    REQUIRE(DeployLedger::state_of(t, e) == TargetState::Changed);
  }

  SECTION("a directory is never ours") {
    const auto t = d.path / "game" / "folder";
    fs::create_directories(t);
    LedgerEntry e;
    e.source = src;
    e.kind   = LedgerEntry::Kind::Link;
    REQUIRE(DeployLedger::state_of(t, e) == TargetState::Changed);
  }
}
