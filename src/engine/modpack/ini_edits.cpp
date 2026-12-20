#include "engine/modpack/ini_edits.h"

#include "engine/modpack/gmmpack/sha256.h"
#include "engine/profile/safe_write_file.h"

#include <algorithm>
#include <cctype>
#include <fstream>
#include <map>
#include <set>
#include <sstream>
#include <stdexcept>
#include <string_view>
#include <tuple>
#include <utility>

#include <nlohmann/json.hpp>

namespace engine::modpack {
namespace {

  // ASCII lowercase copy.
  std::string lower(std::string s) {
    for (auto &c : s)
      c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return s;
  }

  std::string trim(const std::string &s) {
    size_t b = 0;
    while (b < s.size() && std::isspace(static_cast<unsigned char>(s[b])))
      ++b;
    size_t e = s.size();
    while (e > b && std::isspace(static_cast<unsigned char>(s[e - 1])))
      --e;
    return s.substr(b, e - b);
  }

  // Case-insensitive match key for target paths, sections, and keys.
  std::string norm_path(const std::string &p) {
    std::string out = p;
    std::replace(out.begin(), out.end(), '\\', '/');
    return lower(trim(out));
  }

  std::string norm_token(const std::string &t) {
    return lower(trim(t));
  }

  bool same_source(const std::optional<std::string> &a,
                   const std::optional<std::string> &b) {
    if (!a.has_value() != !b.has_value())
      return false;
    return !a.has_value() || *a == *b;
  }

  // A ';' starts a trailing comment only at the value start or after
  // whitespace (a ';' inside a value such as a path is kept as-is).
  size_t comment_pos(const std::string &rhs) {
    for (size_t i = 0; i < rhs.size(); ++i) {
      if (rhs[i] != ';')
        continue;
      if (i == 0 || rhs[i - 1] == ' ' || rhs[i - 1] == '\t')
        return i;
    }
    return std::string::npos;
  }

  // The single INI line grammar. Classifies one raw line; shared by the
  // document model (parse_doc) and the tweak content parser
  // (parse_ini_content) so there is exactly one definition of what an INI
  // line means.
  struct IniLine {
    enum class Kind { Blank, Comment, Section, Key, Other };
    Kind kind = Kind::Other;
    std::string section_name;  // Section: name between brackets, trimmed
    std::string key;           // Key: trimmed key text (empty = stray "= x" line)
    std::string value;         // Key: trimmed value, trailing comment stripped
    std::string comment;       // Key: trailing comment incl. ';', may be empty
    size_t eq_pos = std::string::npos;  // Key: '=' offset in the raw line
  };

  IniLine classify_ini_line(const std::string &raw) {
    IniLine line;
    const std::string t = trim(raw);
    if (t.empty()) {
      line.kind = IniLine::Kind::Blank;
    } else if (t[0] == ';' || t[0] == '#') {
      line.kind = IniLine::Kind::Comment;
    } else if (t.front() == '[') {
      const auto close = t.find(']');
      if (close == std::string::npos)
        return line;
      const auto tail = trim(t.substr(close + 1));
      if (!tail.empty() && tail.front() != ';' && tail.front() != '#')
        return line;
      line.section_name = trim(t.substr(1, close - 1));
      if (!line.section_name.empty())
        line.kind = IniLine::Kind::Section;
    } else if (const size_t eq = raw.find('='); eq != std::string::npos) {
      line.kind       = IniLine::Kind::Key;
      line.eq_pos     = eq;
      line.key        = trim(raw.substr(0, eq));
      std::string rhs = raw.substr(eq + 1);
      if (const size_t c = comment_pos(rhs); c != std::string::npos) {
        line.comment = rhs.substr(c);
        rhs          = rhs.substr(0, c);
      }
      line.value = trim(rhs);
    }
    return line;
  }

  // Line-preserving INI document: every line keeps its kind so apply/retract
  // rewrite values without touching order, comments, or blank lines.
  struct DocLine {
    enum class Kind { Blank, Comment, Section, Key, Other };
    Kind kind = Kind::Other;
    std::string ending;   // exact original line ending, possibly empty
    std::string text;     // raw line (no EOL)
    std::string section;  // for Key: enclosing section, raw casing
    std::string lhs;      // for Key: raw text before '=' (key + spacing)
    std::string value;    // for Key: trimmed value without trailing comment
    std::string comment;  // for Key: trailing comment incl. ';', may be empty
  };

  constexpr const char *kEolLf   = "\n";
  constexpr const char *kEolCrlf = "\r\n";

  constexpr std::string_view bom = "\xef\xbb\xbf";

  struct IniDoc {
    bool has_bom = false;
    std::vector<DocLine> lines;
    std::string eol = kEolLf;
  };

  IniDoc parse_doc(const std::string &text) {
    IniDoc doc;
    doc.has_bom = text.starts_with(bom);
    doc.eol = text.find(kEolCrlf) != std::string::npos ? kEolCrlf : kEolLf;
    std::string cur;
    std::string section;
    auto flush = [&] {
      const IniLine parsed = classify_ini_line(cur);
      DocLine line;
      line.text = cur;
      switch (parsed.kind) {
      case IniLine::Kind::Blank:
        line.kind = DocLine::Kind::Blank;
        break;
      case IniLine::Kind::Comment:
        line.kind = DocLine::Kind::Comment;
        break;
      case IniLine::Kind::Section:
        line.kind = DocLine::Kind::Section;
        section = line.section = parsed.section_name;
        break;
      case IniLine::Kind::Key:
        // An empty key name is not a setting (e.g. a stray "= x").
        if (parsed.key.empty()) {
          line.kind = DocLine::Kind::Other;
        } else {
          line.kind    = DocLine::Kind::Key;
          line.section = section;
          line.lhs     = cur.substr(0, parsed.eq_pos);
          line.value   = parsed.value;
          line.comment = parsed.comment;
        }
        break;
      case IniLine::Kind::Other:
        break;
      }
      doc.lines.push_back(std::move(line));
      cur.clear();
    };
    for (size_t begin = doc.has_bom ? bom.size() : 0; begin < text.size();) {
      const auto end = text.find('\n', begin);
      const bool crlf = end != std::string::npos && end > begin && text[end - 1] == '\r';
      const auto length = end == std::string::npos ? end : end - begin - (crlf ? 1 : 0);
      cur = text.substr(begin, length);
      flush();
      if (end == std::string::npos)
        break;
      doc.lines.back().ending = crlf ? kEolCrlf : kEolLf;
      begin = end + 1;
    }
    return doc;
  }

  std::string render_doc(const IniDoc &doc) {
    std::string out;
    if (doc.has_bom)
      out += bom;
    for (const auto &line : doc.lines) {
      out += line.text;
      out += line.ending;
    }
    return out;
  }

  // Apply and retract use the same last-wins rule as the parser.
  size_t find_key(const IniDoc &doc, const std::string &section,
                  const std::string &key) {
    const std::string want_s = norm_token(section);
    const std::string want_k = norm_token(key);
    for (size_t i = doc.lines.size(); i-- > 0;) {
      const auto &line = doc.lines[i];
      if (line.kind != DocLine::Kind::Key)
        continue;
      if (norm_token(line.section) == want_s && norm_token(trim(line.lhs)) == want_k)
        return i;
    }
    return std::string::npos;
  }

  std::string make_key_line(const std::string &key, const std::string &value) {
    return key + "=" + value;
  }

  void set_key_line(DocLine &line, const std::string &value) {
    // Keep the original "key = " prefix and trailing comment, swap the value.
    const auto start = line.lhs.size() + 1;
    const auto end = line.text.size() - line.comment.size();
    size_t pos = start;
    while (pos < end && std::isspace(static_cast<unsigned char>(line.text[pos])))
      ++pos;
    std::string replacement = value;
    if (!line.comment.empty() && pos == end && !value.empty())
      replacement += ' ';
    line.text.replace(pos, line.value.size(), replacement);
    line.value = value;
  }

  // Insert "key=value" at the end of section (before the next section header
  // or EOF), creating the section header when missing.
  bool insert_key(IniDoc &doc, const std::string &section, const std::string &key,
                  const std::string &value) {
    const std::string want = norm_token(section);
    size_t header          = std::string::npos;
    size_t insert_at       = doc.lines.size();
    for (size_t i = doc.lines.size(); i-- > 0;) {
      if (doc.lines[i].kind != DocLine::Kind::Section)
        continue;
      if (norm_token(doc.lines[i].section) == want) {
        header = i;
        break;
      }
      insert_at = i;
    }
    DocLine line;
    line.kind    = DocLine::Kind::Key;
    line.section = section;
    line.lhs     = key;
    line.value   = value;
    line.text    = make_key_line(key, value);
    line.ending  = doc.eol;
    if ((header == std::string::npos || insert_at == doc.lines.size()) && !doc.lines.empty() &&
        doc.lines.back().ending.empty()) {
      doc.lines.back().ending = doc.eol;
      line.ending.clear();
    }
    if (header == std::string::npos) {
      DocLine hdr;
      hdr.ending = doc.eol;
      hdr.kind = DocLine::Kind::Section;
      hdr.section = section;
      hdr.text = "[" + section + "]";
      doc.lines.push_back(hdr);
      doc.lines.push_back(line);
    } else {
      doc.lines.insert(doc.lines.begin() + insert_at, line);
    }
    return header == std::string::npos;
  }

  // Only restore raw spacing when the current line is exactly what applying
  // the recorded value to the original would produce. Keep newer comments.
  void restore_key(DocLine &line, const AppliedEdit &rec) {
    if (rec.prior_line) {
      auto original = parse_doc(*rec.prior_line);
      if (original.lines.size() == 1 && original.lines.front().kind == DocLine::Kind::Key &&
          original.lines.front().value == rec.prior_value) {
        auto &candidate = original.lines.front();
        set_key_line(candidate, rec.applied_value);
        if (candidate.text == line.text) {
          line.text = *rec.prior_line;
          line.value = rec.prior_value;
          return;
        }
      }
    }
    set_key_line(line, rec.prior_value);
  }

  // Shared retract core: removes every state entry matching pred, restoring
  // prior values (or dropping added lines); user-changed values are left alone
  // and reported as skipped. Non-matching entries pass through untouched.
  template <typename Pred>
  RetractOutcome retract_matching(const std::string &current_text,
                                  const std::vector<AppliedEdit> &state,
                                  const std::string &target_file, Pred match) {
    if (state.empty())
      return {current_text, state, {}};
    const auto target = norm_path(target_file.empty() ? state.front().target_file : target_file);
    if (target_file.empty() && std::any_of(state.begin(), state.end(), [&](const auto &rec) {
          return norm_path(rec.target_file) != target;
        }))
      return {current_text, state, {}};

    IniDoc doc = parse_doc(current_text);
    const bool unterminated = !doc.lines.empty() && doc.lines.back().ending.empty();
    std::set<std::string> headers;
    std::map<std::string, size_t> section_counts;
    for (const auto &line : doc.lines) {
      if (line.kind == DocLine::Kind::Section)
        ++section_counts[norm_token(line.section)];
    }
    RetractOutcome out;
    for (const auto &rec : state) {
      if (norm_path(rec.target_file) != target || !match(rec)) {
        out.applied.push_back(rec);
        continue;
      }
      const size_t at = find_key(doc, rec.section, rec.key);
      if (at == std::string::npos)
        continue;  // already gone: drop the record, nothing to do
      if (trim(doc.lines[at].value) != trim(rec.applied_value)) {
        // User changed it after us: leave the value, drop the record.
        out.skipped.push_back(UserModified{rec.target_file, rec.section, rec.key,
                                           rec.applied_value, doc.lines[at].value});
        continue;
      }
      if (rec.had_prior) {
        restore_key(doc.lines[at], rec);
      } else if (!doc.lines[at].comment.empty()) {
        // Keep a comment the user attached to a key we inserted.
        doc.lines[at].text = doc.lines[at].comment;
        doc.lines[at].kind = DocLine::Kind::Comment;
      } else {
        if (!rec.created_header.empty())
          headers.insert(rec.created_header);
        doc.lines.erase(doc.lines.begin() + at);
      }
    }
    // Remove only an unchanged, now-empty generated header. An intervening
    // comment, blank line or another writer's key keeps the section alive.
    for (size_t i = doc.lines.size(); i-- > 0;) {
      const auto &line = doc.lines[i];
      if (line.kind == DocLine::Kind::Section && headers.contains(line.text) &&
          section_counts.at(norm_token(line.section)) == 1 &&
          (i + 1 == doc.lines.size() || doc.lines[i + 1].kind == DocLine::Kind::Section))
        doc.lines.erase(doc.lines.begin() + i);
    }
    if (unterminated && !doc.lines.empty())
      doc.lines.back().ending.clear();
    out.text = render_doc(doc);
    return out;
  }

}  // namespace

bool valid_ini_target(const std::string &name) {
  const auto target = lower(name);
  if (trim(name) != name || target.size() <= 4 || !target.ends_with(".ini") ||
      target.front() == '.' || target.find_first_of("/\\:*?\"<>|") != std::string::npos ||
      std::any_of(name.begin(), name.end(), [](unsigned char c) { return c < 32 || c == 127; }))
    return false;
  const auto stem = trim(target.substr(0, target.find('.')));
  if (stem == "con" || stem == "prn" || stem == "aux" || stem == "nul" ||
      stem == "conin$" || stem == "conout$" ||
      ((stem.starts_with("com") || stem.starts_with("lpt")) &&
       ((stem.size() == 4 && stem.back() >= '0' && stem.back() <= '9') ||
        stem.substr(3) == "¹" || stem.substr(3) == "²" || stem.substr(3) == "³")))
    return false;
  return target != "settings.ini" && target != "initweaks.ini" && target != "savepath.ini" &&
         target != "desktop.ini" && target != "meta.ini";
}

std::string normalize_ini_target(const std::string &target) {
  return norm_path(target);
}

std::string ini_tweak_key(const std::string &target, const std::string &id) {
  return norm_path(target) + "::" + id;
}

std::optional<std::vector<IniEdit>>
parse_ini_content(const std::string &content, std::string *error,
                  std::vector<std::string> *warnings) {
  auto fail = [&](const std::string &msg) -> std::optional<std::vector<IniEdit>> {
    if (error)
      *error = msg;
    return std::nullopt;
  };
  std::vector<IniEdit> edits;
  std::map<std::pair<std::string, std::string>, size_t> slot;  // last-wins
  std::string section;
  bool have_section = false;
  std::string cur;
  size_t line_no = 0;
  auto flush     = [&]() -> bool {
    ++line_no;
    const IniLine parsed = classify_ini_line(cur);
    cur.clear();
    switch (parsed.kind) {
    case IniLine::Kind::Blank:
    case IniLine::Kind::Comment:
      break;
    case IniLine::Kind::Section:
      section      = parsed.section_name;
      have_section = true;
      break;
    case IniLine::Kind::Key: {
      if (!have_section) {
        fail("line " + std::to_string(line_no) + ": key outside any section");
        return false;
      }
      if (parsed.key.empty()) {
        fail("line " + std::to_string(line_no) + ": empty key");
        return false;
      }
      const auto k = std::make_pair(norm_token(section), norm_token(parsed.key));
      IniEdit edit{section, parsed.key, parsed.value, std::nullopt, std::nullopt};
      if (auto it = slot.find(k); it != slot.end()) {
        edits[it->second] = edit;  // last wins
        if (warnings)
          warnings->push_back("line " + std::to_string(line_no) + ": duplicate key '" +
                              parsed.key + "' in section '" + section +
                              "': earlier value overridden");
      } else {
        slot[k] = edits.size();
        edits.push_back(std::move(edit));
      }
      break;
    }
    case IniLine::Kind::Other:
      fail("line " + std::to_string(line_no) + ": expected key=value");
      return false;
    }
    return true;
  };
  for (size_t i = content.starts_with(bom) ? bom.size() : 0; i < content.size(); ++i) {
    if (content[i] == '\r' && i + 1 < content.size() && content[i + 1] == '\n')
      continue;  // CRLF pair handled at '\n'
    if (content[i] == '\r' || content[i] == '\0')
      return fail("invalid INI control character");
    if (content[i] == '\n') {
      if (!flush())
        return std::nullopt;
    } else {
      cur.push_back(content[i]);
    }
  }
  if (!cur.empty()) {
    if (!flush())
      return std::nullopt;
  }
  return edits;
}

std::optional<IniEditFile> parse_ini_edit_file(const std::string &json_text,
                                               std::string *error) {
  try {
    return parse_ini_document(nlohmann::json::parse(json_text), error);
  } catch (const std::exception &e) {
    if (error)
      *error = std::string("invalid JSON: ") + e.what();
    return std::nullopt;
  }
}

std::optional<IniEditFile> parse_ini_document(const nlohmann::json &doc,
                                              std::string *error) {
  auto fail = [&](const std::string &msg) -> std::optional<IniEditFile> {
    if (error)
      *error = msg;
    return std::nullopt;
  };
  if (!doc.is_object())
    return fail("root must be an object");
  if (!doc.contains("targetFile") || !doc["targetFile"].is_string())
    return fail("missing string 'targetFile'");
  if (!doc.contains("tweaks") || !doc["tweaks"].is_array())
    return fail("missing array 'tweaks'");
  IniEditFile file;
  file.target_file = doc["targetFile"].get<std::string>();
  if (!valid_ini_target(file.target_file))
    return fail("'targetFile' must be a single safe .ini filename");
  if (doc["tweaks"].empty())
    return fail("missing INI tweaks");
  std::map<std::string, size_t> seen_id;
  std::map<std::string, size_t> seen_name;
  size_t idx = 0;
  for (const auto &t : doc["tweaks"]) {
    auto tfail = [&](const std::string &msg) {
      return fail("tweaks[" + std::to_string(idx) + "]: " + msg);
    };
    if (!t.is_object())
      return tfail("must be an object");
    for (const char *f :
         {"id", "name", "status", "enabled", "sourceModId", "content"}) {
      if (!t.contains(f))
        return tfail(std::string("missing '") + f + "'");
    }
    if (!t["id"].is_string() || !t["name"].is_string() || !t["status"].is_string() ||
        !t["content"].is_string())
      return tfail("'id'/'name'/'status'/'content' must be strings");
    if (!t["enabled"].is_boolean())
      return tfail("'enabled' must be a boolean");
    if (!t["sourceModId"].is_null() && !t["sourceModId"].is_string())
      return tfail("'sourceModId' must be a string or null");
    IniTweak tweak;
    tweak.id   = t["id"].get<std::string>();
    tweak.name = t["name"].get<std::string>();
    if (tweak.id.find('\0') != std::string::npos || tweak.name.find('\0') != std::string::npos)
      return tfail("invalid INI tweak identity");
    if (trim(tweak.id).empty())
      return tfail("'id' must not be empty");
    if (trim(tweak.name).empty())
      return tfail("'name' must not be empty");
    if (auto it = seen_id.find(tweak.id); it != seen_id.end())
      return tfail("duplicate id '" + tweak.id + "' (first at index " +
                   std::to_string(it->second) + ")");
    if (auto it = seen_name.find(tweak.name); it != seen_name.end())
      return tfail("duplicate name '" + tweak.name + "' (first at index " +
                   std::to_string(it->second) + ")");
    seen_id[tweak.id]        = idx;
    seen_name[tweak.name]    = idx;
    const std::string status = t["status"].get<std::string>();
    if (status == "required") {
      tweak.status = TweakStatus::Required;
    } else if (status == "recommended") {
      tweak.status = TweakStatus::Recommended;
    } else {
      return tfail("'status' must be 'required' or 'recommended'");
    }
    tweak.enabled = tweak.status == TweakStatus::Required || t["enabled"].get<bool>();
    if (t["sourceModId"].is_string())
      tweak.source_mod_id = t["sourceModId"].get<std::string>();
    if (tweak.source_mod_id &&
        (trim(*tweak.source_mod_id).empty() || tweak.source_mod_id->find('\0') != std::string::npos))
      return tfail("invalid sourceModId");
    tweak.content = t["content"].get<std::string>();
    if (tweak.content.empty())
      return tfail("'content' must not be empty");
    std::string content_err;
    std::vector<std::string> warnings;
    const auto parsed = parse_ini_content(tweak.content, &content_err, &warnings);
    if (!warnings.empty())
      return tfail(warnings.front());
    if (parsed && parsed->empty())
      return tfail("no INI settings");
    if (!parsed) {
      return tfail("tweak '" + tweak.id + "': " + content_err);
    }
    file.tweaks.push_back(std::move(tweak));
    ++idx;
  }
  return file;
}

IniDirLoad load_ini_dir(const std::filesystem::path &ini_dir) {
  IniDirLoad out;
  std::error_code ec;
  if (!std::filesystem::exists(ini_dir, ec))
    return out;                                          // pack without INI edits
  std::map<std::string, std::filesystem::path> ordered;  // filename order
  for (std::filesystem::directory_iterator it(ini_dir, ec), end; it != end && !ec;
       it.increment(ec)) {
    if (!it->is_regular_file(ec))
      continue;
    if (it->path().extension() != ".json")
      continue;
    ordered[it->path().filename().string()] = it->path();
  }
  if (ec) {
    out.errors.push_back(ini_dir.string() + ": cannot list directory");
    return out;
  }
  for (const auto &[name, path] : ordered) {
    std::ifstream in(path, std::ios::binary);
    if (!in) {
      out.errors.push_back(name + ": cannot open file");
      continue;
    }
    std::ostringstream ss;
    ss << in.rdbuf();
    std::string err;
    if (auto file = parse_ini_edit_file(ss.str(), &err)) {
      out.files.push_back(std::move(*file));
    } else {
      out.errors.push_back(name + ": " + err);
    }
  }
  return out;
}

std::vector<MergedTarget> merge_ini_edits(const std::vector<IniEditFile> &files) {
  // Phase A: expand enabled tweaks to edits carrying tweak provenance.
  struct Provenance {
    std::string target_file;  // file's casing
    IniEdit edit;
  };
  std::vector<Provenance> expanded;
  for (const auto &file : files) {
    for (const auto &tweak : file.tweaks) {
      if (!tweak.enabled)
        continue;
      // Content was validated at load; hand-built files must be valid.
      auto edits = parse_ini_content(tweak.content);
      if (!edits)
        continue;
      for (auto &edit : *edits) {
        edit.source_mod_id = tweak.source_mod_id;
        edit.tweak_id      = tweak.id;
        expanded.push_back(Provenance{file.target_file, edit});
      }
    }
  }
  // Phase B: key-level merge, unchanged semantics (pack-author beats
  // mod-attributed, otherwise last in input order wins).
  std::vector<MergedTarget> targets;
  std::map<std::string, size_t> by_target;
  struct KeySlot {
    size_t edit_idx;      // index into MergedTarget::edits
    size_t conflict_idx;  // index into MergedTarget::conflicts, or npos
  };
  std::vector<std::map<std::pair<std::string, std::string>, KeySlot>> slots;
  for (const auto &item : expanded) {
    const std::string norm_t = norm_path(item.target_file);
    size_t ti;
    if (auto it = by_target.find(norm_t); it != by_target.end()) {
      ti = it->second;
    } else {
      ti                = targets.size();
      by_target[norm_t] = ti;
      targets.push_back(MergedTarget{item.target_file, {}, {}});
      slots.emplace_back();
    }
    const IniEdit &edit = item.edit;
    const auto k = std::make_pair(norm_token(edit.section), norm_token(edit.key));
    auto found   = slots[ti].find(k);
    if (found == slots[ti].end()) {
      slots[ti][k] = KeySlot{targets[ti].edits.size(), std::string::npos};
      targets[ti].edits.push_back(edit);
      continue;
    }
    KeySlot &slot              = found->second;
    IniEdit &cur               = targets[ti].edits[slot.edit_idx];
    const bool incoming_author = !edit.source_mod_id.has_value();
    const bool current_author  = !cur.source_mod_id.has_value();
    const IniEdit *winner      = &edit;
    const IniEdit *loser       = &cur;
    if (current_author && !incoming_author) {
      winner = &cur;
      loser  = &edit;
    }
    if (trim(winner->value) == trim(loser->value) &&
        same_source(winner->source_mod_id, loser->source_mod_id))
      continue;  // identical duplicate, no conflict
    if (slot.conflict_idx == std::string::npos) {
      slot.conflict_idx = targets[ti].conflicts.size();
      IniConflict c;
      c.target_file = targets[ti].target_file;
      c.section     = winner->section;
      c.key         = winner->key;
      c.winner      = *winner;
      c.overridden.push_back(*loser);
      c.winner_tweak_id = winner->tweak_id;
      c.overridden_tweak_id.push_back(loser->tweak_id.value_or(std::string{}));
      targets[ti].conflicts.push_back(std::move(c));
    } else {
      IniConflict &c = targets[ti].conflicts[slot.conflict_idx];
      c.overridden.push_back(*loser);
      c.overridden_tweak_id.push_back(loser->tweak_id.value_or(std::string{}));
      c.winner          = *winner;
      c.winner_tweak_id = winner->tweak_id;
      c.section         = winner->section;
      c.key             = winner->key;
    }
    cur = *winner;
  }
  return targets;
}

ApplyOutcome apply_ini_edits(const std::string &current_text,
                             const MergedTarget &merged,
                             const std::vector<AppliedEdit> &prior_state) {
  IniDoc doc               = parse_doc(current_text);
  const std::string norm_t = norm_path(merged.target_file);
  ApplyOutcome out;
  out.text = current_text;

  if (!valid_ini_target(merged.target_file))
    throw std::invalid_argument("Invalid INI target");
  std::map<std::string, std::string> created;

  // Index this target's prior entries by (section, key).
  std::map<std::pair<std::string, std::string>, const AppliedEdit *> prior;
  // New state: start with all of this target's prior entries (skipped
  // user-modified keys keep their record); overwritten below on write.
  std::map<std::pair<std::string, std::string>, AppliedEdit> next;
  for (const auto &p : prior_state) {
    if (norm_path(p.target_file) != norm_t)
      continue;
    const auto k = std::make_pair(norm_token(p.section), norm_token(p.key));
    if (!p.created_header.empty())
      created[k.first] = p.created_header;
    prior[k]     = &p;
    next[k]      = p;
  }

  for (const auto &edit : merged.edits) {
    const auto k    = std::make_pair(norm_token(edit.section), norm_token(edit.key));
    const size_t at = find_key(doc, edit.section, edit.key);
    const std::string current = at == std::string::npos ? "" : doc.lines[at].value;
    const bool exists         = at != std::string::npos;
    if (auto it = prior.find(k); it != prior.end()) {
      const AppliedEdit *p = it->second;
      if (exists && trim(current) != trim(p->applied_value) &&
          trim(current) != trim(edit.value)) {
        // User (or game) changed the value after us: flag, keep.
        out.user_modified.push_back(UserModified{merged.target_file, edit.section,
                                                 edit.key, p->applied_value, current});
        continue;
      }
    }
    AppliedEdit rec;
    rec.target_file = merged.target_file;
    rec.section     = edit.section;
    rec.key         = edit.key;
    if (auto it = prior.find(k); it != prior.end()) {
      // Re-apply keeps the ORIGINAL pre-first-apply value so a later
      // retract restores what was there before us, not an intermediate.
      rec.prior_line = it->second->prior_line;
      rec.had_prior = it->second->had_prior;
      rec.prior_value = it->second->prior_value;
    } else {
      if (exists)
        rec.prior_line = doc.lines[at].text;
      rec.had_prior   = exists;
      rec.prior_value = current;
    }
    rec.applied_value = edit.value;
    rec.source_mod_id = edit.source_mod_id;
    rec.tweak_id      = edit.tweak_id;
    if (exists) {
      if (trim(current) != trim(edit.value)) {
        // Rebase on original spacing when transitioning through an empty value.
        if (rec.prior_line && prior.contains(k))
          restore_key(doc.lines[at], *prior.at(k));
        set_key_line(doc.lines[at], edit.value);
      }
    } else if (insert_key(doc, edit.section, edit.key, edit.value)) {
      created[k.first] = "[" + edit.section + "]";
    }
    if (!rec.had_prior && created.contains(k.first))
      rec.created_header = created.at(k.first);
    next[k] = std::move(rec);
  }
  for (const auto &[k, rec] : next)
    out.applied.push_back(rec);
  // Carry other targets' entries through untouched.
  for (const auto &p : prior_state) {
    if (norm_path(p.target_file) != norm_t)
      out.applied.push_back(p);
  }
  out.text = render_doc(doc);
  return out;
}

RetractOutcome retract_ini_edits(const std::string &current_text,
                                 const std::vector<AppliedEdit> &state,
                                 const std::optional<std::string> &source,
                                 const std::string &target_file) {
  return retract_matching(current_text, state, target_file, [&](const AppliedEdit &rec) {
    return same_source(rec.source_mod_id, source);
  });
}

RetractOutcome retract_ini_tweak(const std::string &current_text,
                                 const std::vector<AppliedEdit> &state,
                                 const std::string &tweak_id,
                                 const std::string &target_file) {
  return retract_matching(current_text, state, target_file, [&](const AppliedEdit &rec) {
    return rec.tweak_id.has_value() && *rec.tweak_id == tweak_id;
  });
}

std::string applied_state_to_json(const std::vector<AppliedEdit> &state) {
  nlohmann::json arr = nlohmann::json::array();
  for (const auto &r : state) {
    nlohmann::json o;
    o["targetFile"]   = r.target_file;
    o["section"]      = r.section;
    o["key"]          = r.key;
    o["hadPrior"]     = r.had_prior;
    o["priorValue"]   = r.prior_value;
    o["appliedValue"] = r.applied_value;
    if (r.prior_line)
      o["priorLine"] = *r.prior_line;
    if (!r.created_header.empty())
      o["createdHeader"] = r.created_header;
    if (r.source_mod_id.has_value())
      o["sourceModId"] = *r.source_mod_id;
    else
      o["sourceModId"] = nullptr;
    if (r.tweak_id.has_value())
      o["tweakId"] = *r.tweak_id;
    else
      o["tweakId"] = nullptr;
    arr.push_back(std::move(o));
  }
  return arr.dump(2);
}

std::vector<AppliedEdit> applied_state_from_json(const std::string &json_text,
                                                 std::string *error) {
  auto fail = [&](const std::string &msg) {
    if (error)
      *error = msg;
    return std::vector<AppliedEdit>{};
  };
  nlohmann::json arr;
  try {
    arr = nlohmann::json::parse(json_text);
  } catch (const std::exception &e) {
    return fail(std::string("invalid JSON: ") + e.what());
  }
  if (!arr.is_array())
    return fail("root must be an array");
  std::vector<AppliedEdit> out;
  std::set<std::tuple<std::string, std::string, std::string>> seen;
  size_t idx = 0;
  for (const auto &o : arr) {
    if (!o.is_object())
      return fail("entry " + std::to_string(idx) + ": must be object");
    AppliedEdit r;
    try {
      r.target_file   = o.at("targetFile").get<std::string>();
      r.section       = o.at("section").get<std::string>();
      r.key           = o.at("key").get<std::string>();
      r.had_prior     = o.at("hadPrior").get<bool>();
      r.prior_value   = o.at("priorValue").get<std::string>();
      r.applied_value = o.at("appliedValue").get<std::string>();
      if (!valid_ini_target(r.target_file) || trim(r.key).empty() || trim(r.section).empty() ||
          r.prior_value.find_first_of("\r\n\0", 0, 3) != std::string::npos ||
          r.applied_value.find_first_of("\r\n\0", 0, 3) != std::string::npos ||
          !seen.emplace(norm_path(r.target_file), norm_token(r.section), norm_token(r.key)).second)
        return fail("Invalid or duplicate INI history key");
      if (o.contains("priorLine")) {
        r.prior_line = o.at("priorLine").get<std::string>();
        if (!r.had_prior || r.prior_line->find_first_of("\r\n\0", 0, 3) != std::string::npos ||
            r.prior_line->starts_with(bom))
          return fail("Invalid original INI line");
      }
      r.created_header = o.value("createdHeader", std::string{});
      if (!r.created_header.empty() &&
          (r.had_prior || lower(r.created_header) != "[" + lower(r.section) + "]"))
        return fail("Invalid created INI section");
      const auto &src = o.at("sourceModId");
      if (src.is_string())
        r.source_mod_id = src.get<std::string>();
      else if (!src.is_null())
        return fail("entry " + std::to_string(idx) +
                    ": 'sourceModId' must be string or null");
      // tweakId is additive: pre-tweak state files omit it entirely.
      if (o.contains("tweakId")) {
        const auto &tw = o.at("tweakId");
        if (tw.is_string())
          r.tweak_id = tw.get<std::string>();
        else if (!tw.is_null())
          return fail("entry " + std::to_string(idx) +
                      ": 'tweakId' must be string or null");
      }
    } catch (const std::exception &e) {
      return fail("entry " + std::to_string(idx) + ": " + e.what());
    }
    out.push_back(std::move(r));
    ++idx;
  }
  return out;
}

namespace {

  namespace fs = std::filesystem;
  using Json = nlohmann::json;
  using Key = std::pair<std::string, std::string>;
  using gmmpack::sha256_hex;

  // There is no game-specific path mapping here. Only a unique, already
  // present profile INI can be selected. Never join a manifest path to disk.
  fs::path profile_target(const fs::path &directory, const std::string &name) {
    const auto target = norm_path(name);
    if (!directory.is_absolute() || directory.lexically_normal() != directory ||
        !fs::is_directory(fs::symlink_status(directory)) ||
        fs::canonical(directory) != directory ||
        !fs::is_regular_file(fs::symlink_status(directory / "settings.ini")) ||
        !valid_ini_target(name))
      throw std::runtime_error("Not an eligible profile INI");

    fs::path match;
    for (const auto &entry : fs::directory_iterator(directory)) {
      if (lower(entry.path().filename().string()) != target)
        continue;
      if (!match.empty())
        throw std::runtime_error("Ambiguous INI filename");
      match = entry.path();
    }
    if (match.empty())
      throw std::runtime_error("INI not found in the selected profile");
    return match;
  }

  constexpr size_t max_ini_bytes = 8 * 1024 * 1024;
  constexpr size_t max_state_bytes = 32 * 1024 * 1024;

  std::string read_regular(const fs::path &path, size_t limit) {
    if (!fs::is_regular_file(fs::symlink_status(path)) || fs::hard_link_count(path) != 1 ||
        fs::canonical(path) != path)
      throw std::runtime_error("Unsafe INI or undo file");
    const auto size = fs::file_size(path);
    if (size > limit)
      throw std::runtime_error("Oversized INI or undo file");
    std::ifstream in(path, std::ios::binary);
    std::string bytes(static_cast<size_t>(size), '\0');
    if (!in.read(bytes.data(), static_cast<std::streamsize>(size)) ||
        in.peek() != std::char_traits<char>::eof() || in.bad())
      throw std::runtime_error("Could not read the complete INI or undo file");
    return bytes;
  }

  void check_document(const std::string &text) {
    if (text.find('\0') != std::string::npos)
      throw std::runtime_error("Unsupported INI encoding");
    // parse_doc stores several strings per line. A byte limit alone
    // doesn't bound expansion of a file made mostly of blank lines.
    if (std::count(text.begin(), text.end(), '\n') > 100000)
      throw std::runtime_error("Too many INI lines");
    std::set<Key> keys;
    const auto doc = parse_doc(text);
    for (const auto &line : doc.lines) {
      if (line.kind == DocLine::Kind::Other || line.text.find('\r') != std::string::npos ||
          (line.kind == DocLine::Kind::Section && line.section.empty()) ||
          (line.kind == DocLine::Kind::Key &&
           !keys.emplace(norm_token(line.section), norm_token(line.lhs)).second))
        throw std::runtime_error("Ambiguous INI syntax or duplicate key");
    }
  }

  struct Snapshot {
    ProfileIni preview;
    fs::path record;
    std::string text;
    Json state;
    std::map<std::string, std::map<std::string, bool>> choices_by_pack;
    std::vector<AppliedEdit> applied;
  };

  Snapshot snapshot(const fs::path &directory, const std::string &pack_id,
                    const IniEditFile &file) {
    const auto target = norm_path(file.target_file);
    Snapshot snap;
    snap.preview.path = profile_target(directory, file.target_file);
    snap.record = directory / (".gmm-pack-ini-" + sha256_hex(target) + ".json");
    snap.text = read_regular(snap.preview.path, max_ini_bytes);
    check_document(snap.text);
    std::set<std::string> ids, names;
    if (trim(pack_id).empty() || file.tweaks.empty())
      throw std::runtime_error("Missing pack or tweak identity");
    for (const auto &t : file.tweaks) {
      if (trim(t.id).empty() || !ids.insert(t.id).second || trim(t.name).empty() ||
          !names.insert(t.name).second || t.content.size() > max_ini_bytes)
        throw std::runtime_error("Invalid or duplicate INI tweak");
      check_document(t.content);
      const auto edits = parse_ini_content(t.content);
      if (!edits || edits->empty())
        throw std::runtime_error("Invalid INI tweak content");
    }

    const auto hash = sha256_hex(snap.text);
    const bool present = fs::exists(fs::symlink_status(snap.record));
    const std::string raw = present ? read_regular(snap.record, max_state_bytes) : "";
    snap.preview.stamp = hash + (present ? sha256_hex(raw) : "absent");
    if (!present)
      return snap;

    Json state = Json::parse(raw);
    // An interrupted replacement is recoverable only if the file still
    // matches exactly one side of the journal. Otherwise leave both alone.
    if (state.contains("pending")) {
      const auto &pending = state.at("pending");
      if (pending.at("after") == hash)
        snap.state = pending.at("next");
      else if (pending.at("before") == hash)
        snap.state = pending.at("previous");
      else
        throw std::runtime_error("INI changed during an interrupted save");
      if (snap.state.is_null() && pending.at("before") == hash)
        return snap;
    } else {
      snap.state = std::move(state);
    }
    const auto &saved = snap.state;
    if (saved.at("version") != 1 || saved.at("target") != target ||
        !saved.at("packId").is_string() || !saved.at("revision").is_number_integer() ||
        !saved.at("writtenHash").is_string() || !saved.contains("original") ||
        !saved.at("choices").is_object())
      throw std::runtime_error("Incompatible INI undo file");
    saved.at("choices").get_to(snap.choices_by_pack);
    snap.preview.choices = snap.choices_by_pack[pack_id];
    std::string error;
    snap.applied = applied_state_from_json(saved.at("applied").dump(), &error);
    if (!error.empty())
      throw std::runtime_error("Invalid INI undo file");
    // A file has a single writer until its last owned key is retracted.
    // Inactive packs keep their choices, never another pack's undo rights.
    if (!snap.applied.empty() && saved.at("packId") != pack_id)
      throw std::runtime_error("Another pack owns this INI");
    for (const auto &r : snap.applied) {
      if (norm_path(r.target_file) != target || !r.tweak_id ||
          !snap.preview.choices.at(*r.tweak_id))
        throw std::runtime_error("Invalid INI undo entry");
      if (!ids.contains(*r.tweak_id))
        throw std::runtime_error("Reopen the original pack to undo missing tweaks first");
    }
    snap.preview.can_undo = !snap.applied.empty();
    return snap;
  }

}  // namespace

std::optional<ProfileIni> load_profile_ini(const fs::path &directory,
                                           const std::string &pack_id,
                                           const IniEditFile &file, std::string &error) {
  try {
    error.clear();
    return snapshot(directory, pack_id, file).preview;
  } catch (const std::exception &e) {
    error = e.what();
    return std::nullopt;
  }
}

static bool update_profile_ini(const ProfileIni &preview, const std::string &pack_id,
                               int revision, const IniEditFile &file, bool undo_all,
                               size_t &skipped, std::string &error) {
  try {
    error.clear();
    skipped = 0;
    auto snap = snapshot(preview.path.parent_path(), pack_id, file);
    if (preview.path != snap.preview.path || preview.stamp != snap.preview.stamp)
      throw std::runtime_error("INI or undo file changed. Reopen to review it again");

    if (undo_all && snap.applied.empty())
      throw std::runtime_error("No saved edits to undo for this pack");

    auto selected = file;
    auto &choices = snap.choices_by_pack[pack_id];
    for (auto &tweak : selected.tweaks) {
      if (undo_all)
        tweak.enabled = false;
      else if (tweak.status == TweakStatus::Required && !tweak.enabled)
        throw std::runtime_error("Required tweaks must be enabled when saving");
      choices[tweak.id] = tweak.enabled;
    }
    auto targets = merge_ini_edits({selected});
    MergedTarget desired{file.target_file, {}, {}};
    if (!targets.empty())
      desired = std::move(targets.front());

    // A surviving writer takes over the original prior value, even if a
    // different tweak used to win. Never re-add deleted keys or adopt a
    // user's new value as ours merely because a new winner wants it too.
    std::map<Key, const IniEdit *> wanted;
    for (const auto &e : desired.edits)
      wanted.emplace(Key{norm_token(e.section), norm_token(e.key)}, &e);
    const auto doc = parse_doc(snap.text);
    std::set<Key> drift;
    std::vector<AppliedEdit> keep;
    std::map<std::string, std::vector<AppliedEdit>> retract;
    for (const auto &r : snap.applied) {
      const Key key{norm_token(r.section), norm_token(r.key)};
      const auto at = find_key(doc, r.section, r.key);
      const bool changed = at == std::string::npos || doc.lines[at].value != r.applied_value;
      if (changed)
        drift.insert(key);
      if (!wanted.count(key)) {
        retract[*r.tweak_id].push_back(r);
      } else {
        auto record = r;
        if (changed) {
          // Carry the guard with the surviving tweak until it too is disabled.
          record.tweak_id = wanted.at(key)->tweak_id;
          record.source_mod_id = wanted.at(key)->source_mod_id;
        }
        keep.push_back(std::move(record));
      }
    }
    skipped = drift.size();
    std::erase_if(desired.edits, [&](const IniEdit &e) {
      return drift.count({norm_token(e.section), norm_token(e.key)}) != 0;
    });
    std::string text = snap.text;
    for (const auto &[id, entries] : retract)
      text = retract_ini_tweak(text, entries, id, file.target_file).text;
    auto result = apply_ini_edits(text, desired, keep);
    if (result.text.size() > max_ini_bytes)
      throw std::runtime_error("Resulting INI is too large");
    // Legacy records lack header ownership. Only trim their leftover suffix
    // when it restores the exact original bytes and no user edit intervened.
    Json original;
    if (snap.applied.empty()) {
      original = {{"size", snap.text.size()}, {"hash", sha256_hex(snap.text)}};
    } else if (snap.state.at("writtenHash") == sha256_hex(snap.text)) {
      original = snap.state.at("original");
    }
    if (result.applied.empty() && !original.is_null()) {
      const auto size = original.at("size").get<size_t>();
      if (size < result.text.size() &&
          sha256_hex(result.text.substr(0, size)) == original.at("hash").get<std::string>()) {
        const auto suffix = parse_doc(result.text.substr(size));
        if (std::all_of(suffix.lines.begin(), suffix.lines.end(), [](const DocLine &line) {
              return line.kind == DocLine::Kind::Blank || line.kind == DocLine::Kind::Section;
            }))
          result.text.resize(size);
      }
    }
    check_document(result.text);
    Json next = {{"version", 1}, {"packId", pack_id}, {"revision", revision},
                 {"target", norm_path(file.target_file)}, {"choices", snap.choices_by_pack},
                 {"original", original}, {"writtenHash", sha256_hex(result.text)},
                 {"applied", Json::parse(applied_state_to_json(result.applied))}};
    const auto committed = next.dump(2);
    if (committed.size() > max_state_bytes)
      throw std::runtime_error("Undo record is too large");

    // Recheck after merging as well as at the beginning of the save. Do
    // not replace a record changed by another writer since confirmation.
    const auto record_stamp = [&]() -> std::string {
      if (!fs::exists(fs::symlink_status(snap.record)))
        return "absent";
      return sha256_hex(read_regular(snap.record, max_state_bytes));
    };
    auto expected = record_stamp();
    if (sha256_hex(snap.text) + expected != preview.stamp ||
        read_regular(preview.path, max_ini_bytes) != snap.text)
      throw std::runtime_error("INI or undo record changed during save");
    if (snap.text != result.text) {
      Json pending = {{"before", sha256_hex(snap.text)}, {"after", sha256_hex(result.text)},
                      {"previous", snap.state}, {"next", next}};
      const auto journal = Json{{"pending", pending}}.dump();
      if (journal.size() > max_state_bytes || !profile::safe_write_file(snap.record, journal))
        throw std::runtime_error("Could not prepare INI undo record");
      expected = sha256_hex(journal);
      if (record_stamp() != expected ||
          profile_target(preview.path.parent_path(), file.target_file) != preview.path ||
          read_regular(preview.path, max_ini_bytes) != snap.text ||
          !profile::safe_write_file(preview.path, result.text))
        throw std::runtime_error("Could not confirm INI replacement. Undo journal retained");
    }
    if (read_regular(preview.path, max_ini_bytes) != result.text ||
        record_stamp() != expected ||
        !profile::safe_write_file(snap.record, committed))
      throw std::runtime_error("Could not confirm undo record. Reopen before retrying");
    return true;
  } catch (const std::exception &e) {
    error = e.what();
    return false;
  }
}

bool save_profile_ini(const ProfileIni &preview, const std::string &pack_id,
                      int revision, const IniEditFile &file, size_t &skipped,
                      std::string &error) {
  return update_profile_ini(preview, pack_id, revision, file, false, skipped, error);
}

bool undo_profile_ini(const ProfileIni &preview, const std::string &pack_id,
                      int revision, const IniEditFile &file, size_t &skipped,
                      std::string &error) {
  return update_profile_ini(preview, pack_id, revision, file, true, skipped, error);
}

}  // namespace engine::modpack
