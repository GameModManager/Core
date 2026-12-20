#include "engine/modpack/gmmpack/schema_validator.h"

#include <algorithm>
#include <cmath>
#include <iterator>
#include <limits>
#include <regex>
#include <set>
#include <stdexcept>
#include <string_view>

#include <QByteArray>
#include <QUrl>

namespace engine::gmmpack {

// ---------------------------------------------------------------------------
// Helpers
// ---------------------------------------------------------------------------

static constexpr size_t max_errors = 1024;

void SchemaValidator::add_error(Diagnostics &diag, const std::string &path,
                                const std::string &message) {
  if (diag.size() >= max_errors)
    throw std::length_error("too many validation errors");
  diag.push_back({Diagnostic::Severity::Error, path, message});
}

const nlohmann::json &SchemaValidator::resolve_ref(const nlohmann::json &ref,
                                                   const nlohmann::json &root_schema) {
  // Only local $ref like "#/$defs/foo"
  std::string ref_str = ref.get<std::string>();
  if (ref_str.rfind("#/$defs/", 0) != 0) {
    static const nlohmann::json null_json;
    return null_json;
  }
  std::string def_name = ref_str.substr(8);
  if (root_schema.contains("$defs") && root_schema["$defs"].contains(def_name)) {
    return root_schema["$defs"][def_name];
  }
  static const nlohmann::json null_json;
  return null_json;
}

namespace {

using Json = nlohmann::json;
constexpr std::string_view slug = "^[a-z0-9]+(-[a-z0-9]+)*$";
constexpr std::string_view version = R"(^1\.\d+\.\d+$)";
constexpr std::string_view md5 = "^[a-f0-9]{32}$";
constexpr std::string_view sha = "^[a-f0-9]{64}$";
constexpr std::string_view tagged_sha = "^sha256:[a-f0-9]{64}$";

bool matches_pattern(std::string_view s, std::string_view pattern) {
  if (s.empty() || s.size() > 1024)
    return false;
  if (pattern == slug) {
    bool need_word = true;
    for (char c : s) {
      if ((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9'))
        need_word = false;
      else if (c == '-' && !need_word)
        need_word = true;
      else
        return false;
    }
    return !need_word;
  }
  if (pattern == version) {
    if (!s.starts_with("1."))
      return false;
    s.remove_prefix(2);
    const auto dot = s.find('.');
    return dot != s.npos && dot != 0 && dot + 1 < s.size() &&
           s.find_first_not_of("0123456789") == dot &&
           s.find_first_not_of("0123456789", dot + 1) == s.npos;
  }
  if (pattern == tagged_sha) {
    if (!s.starts_with("sha256:"))
      return false;
    s.remove_prefix(7);
  }
  return s.size() == (pattern == md5 ? 32u : 64u) &&
         s.find_first_not_of("0123456789abcdef") == s.npos;
}

bool valid_uri(const std::string &s) {
  if (s.size() > 8192 || std::any_of(s.begin(), s.end(), [](unsigned char c) {
        return c <= 0x20 || c >= 0x7f;
      }))
    return false;
  const auto url = QUrl::fromEncoded(QByteArray::fromStdString(s), QUrl::StrictMode);
  return url.isValid() && !url.isRelative() &&
         ((url.scheme() != QStringLiteral("http") && url.scheme() != QStringLiteral("https")) ||
          !url.host().isEmpty());
}

// Bound even unconstrained subtrees before comparing composite JSON values.
void check_size(const Json &j, size_t depth, size_t &remaining) {
  if (depth > 64 || remaining == 0)
    throw std::length_error("JSON depth or node limit exceeded");
  --remaining;
  if (j.is_structured()) {
    for (const auto &child : j)
      check_size(child, depth + 1, remaining);
  } else if (j.is_number_float() && !std::isfinite(j.get<double>())) {
    throw std::invalid_argument("non-finite JSON number");
  }
}

bool valid_type(const Json &v) {
  return v == "object" || v == "array" || v == "string" || v == "integer" ||
         v == "number" || v == "boolean" || v == "null";
}

bool string_list(const Json &list, bool types) {
  if (!list.is_array() || (types && list.empty()))
    return false;
  std::set<std::string_view> seen;
  for (const auto &item : list) {
    if (!item.is_string() || (types && !valid_type(item)) ||
        !seen.insert(item.get_ref<const std::string &>()).second)
      return false;
  }
  return true;
}

}  // namespace

// Check every branch, including unused definitions, before evaluating any
// alternatives. Invalid rules must never count as a failed oneOf candidate.
void SchemaValidator::check_schema(const Json &schema, const Json &root) {
  if (!schema.is_object())
    throw std::invalid_argument("expected schema object");
  for (const auto &[key, rule] : schema.items()) {
    bool valid = false;
    if (key == "properties" || key == "$defs") {
      valid = rule.is_object();
      if (valid)
        for (const auto &child : rule)
          check_schema(child, root);
    } else if (key == "additionalProperties" && rule.is_boolean()) {
      valid = true;
    } else if (key == "additionalProperties" || key == "items" || key == "if" ||
               key == "then" || key == "else") {
      check_schema(rule, root);
      valid = true;
    } else if (key == "oneOf" || key == "allOf" || key == "anyOf") {
      valid = rule.is_array() && !rule.empty();
      if (valid)
        for (const auto &child : rule)
          check_schema(child, root);
    } else if (key == "$ref") {
      valid = rule.is_string() && resolve_ref(rule, root).is_object();
    } else if (key == "type") {
      valid = valid_type(rule) || string_list(rule, true);
    } else if (key == "required") {
      valid = string_list(rule, false);
    } else if (key == "enum") {
      valid = rule.is_array() && !rule.empty();
    } else if (key == "uniqueItems") {
      valid = rule.is_boolean();
    } else if (key == "minimum" || key == "maximum" || key == "exclusiveMinimum") {
      valid = rule.is_number();
    } else if (key == "minItems" || key == "maxItems" || key == "minLength" ||
               key == "maxLength" || key == "minProperties" || key == "maxProperties") {
      valid = rule.is_number() && rule.get<double>() >= 0 &&
              rule.get<double>() < std::ldexp(1.0, std::numeric_limits<size_t>::digits) &&
              std::trunc(rule.get<double>()) == rule.get<double>();
    } else if (key == "pattern" && rule.is_string()) {
      const auto &p = rule.get_ref<const std::string &>();
      valid = p == slug || p == version || p == sha || p == tagged_sha || p == md5;
    } else if (key == "format") {
      valid = rule == "uuid" || rule == "uri" || rule == "date-time";
    } else if (key == "$schema") {
      valid = rule == "https://json-schema.org/draft/2020-12/schema";
    } else if (key == "title" || key == "description" || key == "$id" ||
               key == "$comment" || key == "contentEncoding") {
      valid = rule.is_string();  // annotations, including draft 2020-12 contentEncoding
    } else if (key == "const" || key == "default") {
      valid = true;
    }
    if (!valid)
      throw std::invalid_argument("unsupported or malformed schema rule: " + key);
  }
}

// ---------------------------------------------------------------------------
// Main validate entry points
// ---------------------------------------------------------------------------

void SchemaValidator::check_rules(const Json &schema) {
  size_t nodes = 250000;
  check_size(schema, 0, nodes);
  check_schema(schema, schema);
}

Diagnostics SchemaValidator::validate(const nlohmann::json &value,
                                      const nlohmann::json &schema) {
  return validate(value, schema, schema);
}

Diagnostics SchemaValidator::validate(const nlohmann::json &value,
                                      const nlohmann::json &schema,
                                      const nlohmann::json &root_schema) {
  try {
    size_t schema_nodes = 250000;
    check_size(root_schema, 0, schema_nodes);
    check_schema(root_schema, root_schema);
    if (&schema != &root_schema) {
      check_size(schema, 0, schema_nodes);
      check_schema(schema, root_schema);
    }
    size_t nodes = 250000;
    check_size(value, 0, nodes);
    size_t evaluations = 1000000;
    return validate_impl(value, schema, root_schema, "", 0, evaluations);
  } catch (const std::exception &e) {
    return {{Diagnostic::Severity::Error, "", e.what()}};
  }
}

// ---------------------------------------------------------------------------
// Type name helper
// ---------------------------------------------------------------------------

static std::string type_name(const nlohmann::json &v) {
  switch (v.type()) {
  case nlohmann::json::value_t::null:
    return "null";
  case nlohmann::json::value_t::boolean:
    return "boolean";
  case nlohmann::json::value_t::number_integer:
  case nlohmann::json::value_t::number_unsigned:
    return "integer";
  case nlohmann::json::value_t::number_float:
    return "number";
  case nlohmann::json::value_t::string:
    return "string";
  case nlohmann::json::value_t::array:
    return "array";
  case nlohmann::json::value_t::object:
    return "object";
  default:
    return "unknown";
  }
}

static bool is_integer(const nlohmann::json &v) {
  return v.is_number_integer() ||
         (v.is_number_float() && std::trunc(v.get<double>()) == v.get<double>());
}

static bool is_number(const nlohmann::json &v) {
  return v.is_number();
}

// Check if JSON value matches JSON Schema type string
static bool matches_type(const nlohmann::json &value,
                         const nlohmann::json &type_schema) {
  if (type_schema.is_string()) {
    std::string t = type_schema.get<std::string>();
    if (t == "string")
      return value.is_string();
    if (t == "integer")
      return is_integer(value);
    if (t == "number")
      return is_number(value);
    if (t == "boolean")
      return value.is_boolean();
    if (t == "array")
      return value.is_array();
    if (t == "object")
      return value.is_object();
    if (t == "null")
      return value.is_null();
    return false;
  }
  if (type_schema.is_array()) {
    for (const auto &t : type_schema) {
      if (matches_type(value, t))
        return true;
    }
    return false;
  }
  return true;  // no type constraint
}

// Keep non-recursive checks and their temporaries off the recursive call stack.
void SchemaValidator::check_constraints(const Json &value, const Json &schema,
                                        const std::string &path, Diagnostics &diag) {
  if (schema.contains("type") && !matches_type(value, schema["type"]))
    add_error(diag, path,
              "expected type " + schema["type"].dump() + ", got " + type_name(value));
  if (schema.contains("const") && value != schema["const"])
    add_error(diag, path, "value does not match const");
  if (schema.contains("enum")) {
    const auto &choices = schema["enum"];
    if (std::find(choices.begin(), choices.end(), value) == choices.end())
      add_error(diag, path, "value not in enum");
  }

  // --- object-specific ---
  if (value.is_object()) {
    // minProperties / maxProperties
    if (schema.contains("minProperties")) {
      if (value.size() < schema["minProperties"].get<size_t>()) {
        add_error(diag, path,
                  "object too short: " + std::to_string(value.size()) +
                      " < minProperties " + schema["minProperties"].dump());
      }
    }
    if (schema.contains("maxProperties")) {
      if (value.size() > schema["maxProperties"].get<size_t>()) {
        add_error(diag, path,
                  "object too long: " + std::to_string(value.size()) +
                      " > maxProperties " + schema["maxProperties"].dump());
      }
    }
    // required
    if (schema.contains("required")) {
      for (const auto &req : schema["required"]) {
        std::string key = req.get<std::string>();
        if (!value.contains(key)) {
          add_error(diag, path, "missing required property: " + key);
        }
      }
    }
  }

  // --- array-specific ---
  if (value.is_array()) {
    if (schema.contains("minItems")) {
      if (value.size() < schema["minItems"].get<size_t>()) {
        add_error(diag, path,
                  "array too short: " + std::to_string(value.size()) + " < " +
                      schema["minItems"].dump());
      }
    }
    if (schema.contains("maxItems")) {
      if (value.size() > schema["maxItems"].get<size_t>()) {
        add_error(diag, path,
                  "array too long: " + std::to_string(value.size()) + " > " +
                      schema["maxItems"].dump());
      }
    }
    if (schema.contains("uniqueItems") && schema["uniqueItems"].get<bool>()) {
      std::set<std::string_view> strings;
      std::set<Json> others;
      for (size_t i = 0; i < value.size(); ++i) {
        const auto &item = value[i];
        const bool inserted = item.is_string()
            ? strings.insert(item.get_ref<const std::string &>()).second
            : others.insert(item).second;
        if (!inserted) {
          add_error(diag, path, "duplicate items at index " + std::to_string(i));
          break;
        }
      }
    }
  }

  // --- string-specific ---
  if (value.is_string()) {
    const auto &s = value.get_ref<const std::string &>();
    if (schema.contains("minLength") || schema.contains("maxLength")) {
      // Parsed JSON is UTF-8. Each non-continuation byte starts a code point.
      const size_t length = std::count_if(s.begin(), s.end(), [](unsigned char c) {
        return (c & 0xc0) != 0x80;
      });
      if (schema.contains("minLength") && length < schema["minLength"].get<size_t>())
        add_error(diag, path, "string too short for minLength");
      if (schema.contains("maxLength") && length > schema["maxLength"].get<size_t>())
        add_error(diag, path, "string too long for maxLength");
    }
    // std::regex can recurse once per input character. Pack patterns only
    // constrain identifiers, hashes and versions, never free-form content.
    if ((schema.contains("pattern") ||
         (schema.contains("format") && schema["format"] == "date-time")) &&
        s.size() > 1024) {
      add_error(diag, path, "pattern input length limit exceeded");
      return;
    }
    if (schema.contains("pattern")) {
      const auto &pattern = schema["pattern"].get_ref<const std::string &>();
      if (!matches_pattern(s, pattern))
        add_error(diag, path, "string does not match pattern: " + pattern);
    }
    if (schema.contains("format")) {
      std::string fmt = schema["format"].get<std::string>();
      if (fmt == "uuid") {
        // Basic UUID check: 8-4-4-4-12 hex
        static const std::regex uuid_re("^[0-9a-fA-F]{8}-[0-9a-fA-F]{4}-[0-9a-fA-F]{4}-"
                                        "[0-9a-fA-F]{4}-[0-9a-fA-F]{12}$");
        if (s.size() != 36 || !std::regex_match(s, uuid_re)) {
          add_error(diag, path, "invalid UUID format");
        }
      } else if (fmt == "uri") {
        if (!valid_uri(s)) {
          add_error(diag, path, "invalid URI format");
        }
      } else if (fmt == "date-time") {
        // Basic ISO 8601 check: YYYY-MM-DDTHH:MM:SS[.sss][Z|+HH:MM]
        static const std::regex dt_re("^\\d{4}-\\d{2}-\\d{2}T\\d{2}:\\d{2}:\\d{2}"
                                      "(\\.\\d+)?(Z|[+-]\\d{2}:\\d{2})?$");
        if (s.size() > 64 || !std::regex_match(s, dt_re)) {
          add_error(diag, path, "invalid date-time format");
        }
      }
    }
  }

  // --- number-specific ---
  if (is_number(value)) {
    if (schema.contains("minimum")) {
      if (value < schema["minimum"]) {
        add_error(diag, path,
                  "value " + value.dump() + " < minimum " + schema["minimum"].dump());
      }
    }
    if (schema.contains("maximum")) {
      if (value > schema["maximum"]) {
        add_error(diag, path,
                  "value " + value.dump() + " > maximum " + schema["maximum"].dump());
      }
    }
    if (schema.contains("exclusiveMinimum")) {
      if (value <= schema["exclusiveMinimum"]) {
        add_error(diag, path,
                  "value " + value.dump() + " <= exclusiveMinimum " +
                      schema["exclusiveMinimum"].dump());
      }
    }
  }
}

// ---------------------------------------------------------------------------
// Recursive validator
// ---------------------------------------------------------------------------

Diagnostics SchemaValidator::validate_impl(const nlohmann::json &value,
                                           const nlohmann::json &schema,
                                           const nlohmann::json &root_schema,
                                           const std::string &path, size_t depth,
                                           size_t &remaining) {
  // Abort the entire validation, even inside oneOf, anyOf or if.
  if (depth > 160 || remaining == 0)
    throw std::length_error("schema evaluation depth or work limit exceeded");
  --remaining;
  Diagnostics diag;
  auto evaluate = [&](const Json &child, const Json &rule, const std::string &where) {
    return validate_impl(child, rule, root_schema, where, depth + 1, remaining);
  };
  auto append = [&](Diagnostics errors) {
    if (diag.size() + errors.size() > max_errors)
      throw std::length_error("too many validation errors");
    diag.insert(diag.end(), std::make_move_iterator(errors.begin()),
                std::make_move_iterator(errors.end()));
  };

  if (schema.contains("$ref"))
    append(evaluate(value, resolve_ref(schema["$ref"], root_schema), path));

  check_constraints(value, schema, path, diag);
  if (value.is_object()) {
    // properties + additionalProperties
    if (schema.contains("properties") || schema.contains("additionalProperties")) {
      const auto props = schema.find("properties");
      const auto extra = schema.find("additionalProperties");
      for (const auto &[key, child] : value.items()) {
        const auto where = path.empty() ? key : path + "." + key;
        if (props != schema.end() && props->contains(key))
          append(evaluate(child, props->at(key), where));
        else if (extra != schema.end()) {
          if (extra->is_object())
            append(evaluate(child, *extra, where));
          else if (!extra->get<bool>())
            add_error(diag, path, "unknown property: " + key);
        }
      }
    }
  }

  if (value.is_array() && schema.contains("items")) {
    for (size_t i = 0; i < value.size(); ++i)
      append(evaluate(value[i], schema["items"], path + "[" + std::to_string(i) + "]"));
  }

  if (schema.contains("oneOf")) {
    size_t matches = 0;
    for (const auto &rule : schema["oneOf"])
      if (evaluate(value, rule, path).empty())
        ++matches;
    if (matches != 1)
      add_error(diag, path, "oneOf: expected exactly 1 match, got " + std::to_string(matches));
  }
  if (schema.contains("allOf")) {
    for (const auto &rule : schema["allOf"])
      append(evaluate(value, rule, path));
  }
  if (schema.contains("anyOf")) {
    const auto &rules = schema["anyOf"];
    if (std::none_of(rules.begin(), rules.end(), [&](const Json &rule) {
          return evaluate(value, rule, path).empty();
        }))
      add_error(diag, path, "anyOf: no match found");
  }
  if (schema.contains("if")) {
    const auto branch = evaluate(value, schema["if"], path).empty() ? "then" : "else";
    if (schema.contains(branch))
      append(evaluate(value, schema[branch], path));
  }

  return diag;
}

}  // namespace engine::gmmpack
