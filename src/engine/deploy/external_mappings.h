#pragma once

#include <filesystem>
#include <string>
#include <vector>

// Plugin file mappings whose destination is outside the game folder, such as
// Documents or AppData in a Proton prefix. They are linked for one run of the
// game and undone afterwards; what was there before is set aside and restored.
namespace engine::external_mappings {

struct Mapping {
  std::filesystem::path source;
  std::filesystem::path target;  // absolute
  bool directory     = false;
  bool create_target = false;  // a directory that receives what the game writes
};

// Restores the previous run first. Targets outside allowed_root are skipped.
// Returns one message per mapping that could not be linked.
std::vector<std::string> apply(const std::vector<Mapping> &mappings,
                               const std::filesystem::path &allowed_root,
                               const std::filesystem::path &ledger);

// Undoes the links. A file the game replaced is copied back to its source.
// False when something could not be restored; the ledger then keeps it.
bool restore(const std::filesystem::path &ledger);

}  // namespace engine::external_mappings
