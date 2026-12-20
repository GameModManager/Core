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
// fails, repair only known fields in that root array. Both overloads reject
// input over 16 MiB. File reads reuse a parsed table only for identical bytes.
// Returns nullopt on read or parse failure.
[[nodiscard]] std::optional<toml::table>
parse_instance_toml(const std::filesystem::path &path);

// Content overload (tests, in-memory callers).
[[nodiscard]] std::optional<toml::table>
parse_instance_toml_content(const std::string &content);

enum class MissingInstanceFile { Create, Reject };

// Read fresh bytes, apply the edit, and atomically replace instance.toml.
// Callers editing an existing instance can reject a missing file.
[[nodiscard]] bool mutate_instance_toml(const std::filesystem::path &path,
                                        const std::function<void(toml::table &)> &edit,
                                        MissingInstanceFile missing = MissingInstanceFile::Create);

// Release the cached bytes and parsed table for this path after writing.
void invalidate_instance_toml_cache(const std::filesystem::path &path);

// Drop all cached parses. Intended for test isolation.
void clear_instance_toml_cache();

// Serialize a table back to TOML text (trailing newline included).
[[nodiscard]] std::string serialize_instance_toml(const toml::table &tbl);

}  // namespace engine
