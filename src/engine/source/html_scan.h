#pragma once

#include <cctype>
#include <optional>
#include <string>
#include <string_view>

namespace engine::Source::HtmlScan {

using View = std::string_view;

inline bool equal(View a, View b) {
  if (a.size() != b.size())
    return false;
  for (size_t i = 0; i < a.size(); ++i)
    if (std::tolower(static_cast<unsigned char>(a[i])) !=
        std::tolower(static_cast<unsigned char>(b[i])))
      return false;
  return true;
}

inline constexpr View whitespace = " \t\r\n\f\v";

inline View trim(View text) {
  auto first = text.find_first_not_of(whitespace);
  if (first == View::npos)
    return {};
  return text.substr(first, text.find_last_not_of(whitespace) - first + 1);
}

struct Tag {
  size_t start;
  size_t end;  // Exclusive.
  View attributes;

  std::optional<View> attribute(View key) const {
    size_t pos = 0;
    while ((pos = attributes.find_first_not_of(" /\t\r\n\f\v", pos)) != View::npos) {
      size_t start = pos;
      pos = attributes.find_first_of("= /\t\r\n\f\v", pos);
      if (pos == View::npos)
        break;
      View name = attributes.substr(start, pos - start);
      pos = attributes.find_first_not_of(whitespace, pos);
      if (pos == View::npos)
        break;
      if (attributes[pos] != '=')
        continue;
      pos = attributes.find_first_not_of(whitespace, pos + 1);
      if (pos == View::npos)
        break;
      const char quote = attributes[pos];
      const bool quoted = quote == '"' || quote == '\'';
      start = quoted ? pos + 1 : pos;
      pos = quoted ? attributes.find(quote, start)
                   : attributes.find_first_of(whitespace, start);
      if (equal(name, key))
        return attributes.substr(start, pos - start);
      if (pos == View::npos)
        break;
      ++pos;
    }
    return std::nullopt;
  }
};

// Scan from the caller's cursor. Never retry a failed terminator search
// from another opener inside the same unfinished fragment.
inline std::optional<Tag> next(View html, size_t &pos, View name,
                               bool include_closing = false) {
  while ((pos = html.find('<', pos)) != View::npos) {
    const size_t start = pos++;
    if (include_closing && pos < html.size() && html[pos] == '/')
      ++pos;
    if (!equal(html.substr(pos, name.size()), name))
      continue;
    size_t attrs = pos + name.size();
    if (attrs == html.size() ||
        View(" />\t\r\n\f\v").find(html[attrs]) == View::npos)
      continue;
    pos = attrs;
    while (pos < html.size()) {
      const char c = html[pos++];
      if (c == '>')
        return Tag{start, pos, html.substr(attrs, pos - attrs - 1)};
      if (c == '<') {
        --pos;
        break;
      }
      if (c == '"' || c == '\'') {
        auto end = html.find(c, pos);
        if (end == View::npos) {
          pos = View::npos;
          return std::nullopt;
        }
        pos = end + 1;
      }
    }
  }
  return std::nullopt;
}

// Walk nested divs in a single pass, consuming each complete tag once.
inline std::optional<View> div_content(View html, size_t open_end) {
  size_t depth = 1;
  size_t pos = open_end;
  while (auto div = next(html, pos, "div", true)) {
    if (html[div->start + 1] != '/') {
      ++depth;
    } else if (trim(div->attributes).empty() && --depth == 0) {
      return html.substr(open_end, div->start - open_end);
    }
  }
  return std::nullopt;
}

// Keep the providers' case-insensitive class substring matches. The
// mod.pub pair allows arbitrary whitespace between the two class names.
inline bool has_classes(View classes, View first, View second = {}) {
  for (size_t pos = 0; pos < classes.size(); ++pos) {
    if (!equal(classes.substr(pos, first.size()), first))
      continue;
    if (second.empty())
      return true;
    const auto after = pos + first.size();
    const auto start = classes.find_first_not_of(whitespace, after);
    if (start != View::npos && start > after &&
        equal(classes.substr(start, second.size()), second))
      return true;
  }
  return false;
}

inline View meta(View html, View key) {
  size_t pos = 0;
  while (auto tag = next(html, pos, "meta")) {
    if (equal(tag->attribute("property").value_or(""), key) ||
        equal(tag->attribute("name").value_or(""), key)) {
      if (auto content = tag->attribute("content"))
        return *content;
    }
  }
  return {};
}

inline std::optional<View> json_ld(View html, size_t &pos) {
  while (auto script = next(html, pos, "script")) {
    auto close = next(html, pos, "/script");
    if (!close)
      break;
    if (equal(script->attribute("type").value_or(""), "application/ld+json"))
      return html.substr(script->end, close->start - script->end);
  }
  return std::nullopt;
}

// Rewrite non-overlapping elements into a separate buffer so converted text
// is never searched again. Leave an unmatched tail intact.
template <typename Rewrite>
void rewrite(std::string &html, View name, View closing, Rewrite emit) {
  std::string out;
  out.reserve(html.size());
  size_t pos = 0, copied = 0;
  while (auto open = next(html, pos, name)) {
    // A named anchor without href must not consume a later link.
    if (name == "a" && !open->attribute("href"))
      continue;
    auto close = next(html, pos, closing);
    if (!close)
      break;
    out.append(html, copied, open->start - copied);
    View inner = View(html).substr(open->end, close->start - open->end);
    View whole = View(html).substr(open->start, pos - open->start);
    emit(out, *open, inner, whole);
    copied = pos;
  }
  out.append(html, copied);
  html.swap(out);
}

}  // namespace engine::Source::HtmlScan
