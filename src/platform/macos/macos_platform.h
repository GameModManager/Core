#pragma once

#include "platform/platform.h"

#include <cstdint>
#include <filesystem>
#include <string>
#include <vector>

namespace engine {

// macOS platform module - Library paths, Steam discovery, fork+exec launch.
class MacOSPlatform : public Platform {
public:
  // The nxm prompt may repair these schemes only if no other app owns them.
  [[nodiscard]] static bool needs_secondary_repair(ProtocolHandler protocol);

  [[nodiscard]] std::string platform_name() const override { return "macos"; }

  [[nodiscard]] std::filesystem::path data_dir() const override;
  [[nodiscard]] std::filesystem::path config_dir() const override;
  [[nodiscard]] std::filesystem::path cache_dir() const override;

  [[nodiscard]] std::filesystem::path find_steam_root() const override;
  [[nodiscard]] std::vector<std::filesystem::path> steam_library_paths() const override;
  [[nodiscard]] std::filesystem::path find_proton() const override { return {}; }
  [[nodiscard]] std::vector<std::string> native_icon_names(std::string_view key) const override;
  [[nodiscard]] std::filesystem::path native_documents_dir() const override;
  [[nodiscard]] std::filesystem::path steam_userdata_dir() const override;

  [[nodiscard]] bool
  register_protocol_handler(ProtocolHandler protocol,
                            const std::filesystem::path &exe_path) const override;
  [[nodiscard]] bool
  unregister_protocol_handler(ProtocolHandler protocol) const override;
  [[nodiscard]] bool
  is_protocol_handler_registered(ProtocolHandler protocol) const override;
  [[nodiscard]] std::string
  current_protocol_handler(ProtocolHandler protocol) const override;

  [[nodiscard]] bool
  launch_executable(const std::filesystem::path &executable,
                    const std::vector<std::string> &args = {}) const override;

  [[nodiscard]] bool is_elevated() const override;
  [[nodiscard]] bool symlinks_available() const override { return true; }
  [[nodiscard]] bool junctions_available() const override { return false; }

  [[nodiscard]] std::filesystem::path home_dir() const override;
  [[nodiscard]] std::filesystem::path temp_dir() const override;
  void set_thread_low_priority() const override;
};

}  // namespace engine
