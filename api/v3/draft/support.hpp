// Qt-free stand-ins for the Qt types MO2's API mentions. Hand-written draft.
#pragma once
#include <chrono>
#include <cstdint>
#include <string>
#include <variant>
#include <vector>

namespace MOBase {
using TimePoint = std::chrono::system_clock::time_point;
using ProcessHandle = std::uintptr_t;
using Variant = std::variant<std::monostate, bool, std::int64_t, double, std::string,
                             std::vector<std::string>>;
// Opaque UI handles: only meaningful with the optional Qt module.
struct Widget; struct MainWindow; struct Object;
struct Url { std::string value; };
struct Size { int width = 0, height = 0; };
struct ByteArray { std::string data; };
struct Icon { std::string path; };
struct Color { std::uint32_t rgba = 0; };
struct VersionNumber { std::vector<int> segments; };
struct RegularExpression { std::string pattern; };
template <class T> struct GuessedValue { T value; std::vector<T> variants; };
template <class E> struct Flags { std::uint64_t bits = 0; };
}
