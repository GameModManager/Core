#pragma once

#include <toml++/toml.hpp>

#include <filesystem>
#include <functional>
#include <optional>
#include <string>

namespace engine {

// Parse an instance.toml file with toml++. Legacy files written before the
// toml++ migration stored the `executables` array as JSON-style inline tables
// ({"path":"SkyrimSE.exe"}), which is not valid TOML. When a strict parse
// fails, a bounded repair pass converts JSON-style inline tables to TOML
// syntax and re-parses. Returns nullopt when the file cannot be read or
// parsed.
[[nodiscard]] std::optional<toml::table>
parse_instance_toml(const std::filesystem::path &path);

// Content overload (tests, in-memory callers).
[[nodiscard]] std::optional<toml::table>
parse_instance_toml_content(const std::string &content);

// Read fresh bytes, apply the edit, and atomically replace instance.toml.
// Only a missing file starts empty. Read, parse and save failures return false.
[[nodiscard]] bool mutate_instance_toml(const std::filesystem::path &path,
                                        const std::function<void(toml::table &)> &edit);

// Drop the cached parse for `path`, if any. Every instance.toml writer must
// call this after a successful write: the path-keyed cache below is
// validated by mtime+size, and a same-tick rewrite would otherwise risk
// serving the pre-write table to the next reader.
void invalidate_instance_toml_cache(const std::filesystem::path &path);

// Drop all cached parses. Intended for test isolation.
void clear_instance_toml_cache();

// Serialize a table back to TOML text (trailing newline included).
[[nodiscard]] std::string serialize_instance_toml(const toml::table &tbl);

}  // namespace engine