#include "engine/modpack/gmmpack/tree_parser.h"

#include <utility>
#include <unordered_set>

namespace engine::gmmpack {

namespace {

// The schema pass caps the entire JSON document at 64 levels and 250000
// values. Each tree level has an array and a node, each valid node at
// least four values. Apply limits here too for standalone snapshots and
// programmatically constructed trees.
struct TreeBudget {
  std::size_t remaining = 100000;

  void visit(std::size_t depth) {
    if (depth > 32 || remaining == 0)
      throw nlohmann::json::out_of_range::create(
          408, "tree exceeds depth or node limit", nullptr);
    --remaining;
  }
};

}  // namespace

// ---------------------------------------------------------------------------
// Parse (JSON -> typed structs, recursive)
// ---------------------------------------------------------------------------

static TreeNode parse_tree_node(const nlohmann::json &j, TreeBudget &budget,
                                std::size_t depth) {
  budget.visit(depth);
  std::string type = j.value("type", "");
  if (type == "separator") {
    SeparatorNode sep;
    sep.name      = j.value("name", "");
    sep.collapsed = j.value("collapsed", false);
    sep.color     = j.value("color", "");
    if (j.contains("children")) {
      for (const auto &child : j["children"]) {
        sep.children.push_back(parse_tree_node(child, budget, depth + 1));
      }
    }
    return TreeNode{std::move(sep)};
  }
  ModNode mod;
  mod.id      = j.at("id").get<std::string>();
  mod.enabled = j.value("enabled", true);
  return TreeNode{std::move(mod)};
}

TreeRoot parse_tree(const nlohmann::json &j) {
  TreeRoot tree;
  TreeBudget budget;
  if (j.contains("nodes")) {
    for (const auto &node : j["nodes"]) {
      tree.nodes.push_back(parse_tree_node(node, budget, 1));
    }
  }
  return tree;
}

// ---------------------------------------------------------------------------
// Flatten (recursive)
// ---------------------------------------------------------------------------

static void flatten_nodes(const std::vector<TreeNode> &nodes,
                          std::vector<std::string> &path,
                          std::vector<FlattenedMod> &out, TreeBudget &budget) {
  for (const auto &node : nodes) {
    budget.visit(path.size() + 1);
    if (auto *sep = std::get_if<SeparatorNode>(&node.data)) {
      path.push_back(sep->name);
      flatten_nodes(sep->children, path, out, budget);
      path.pop_back();
    } else if (auto *mod = std::get_if<ModNode>(&node.data)) {
      out.push_back({mod->id, mod->enabled, path});
    }
  }
}

std::vector<FlattenedMod> flatten_tree(const TreeRoot &tree) {
  std::vector<FlattenedMod> result;
  std::vector<std::string> path;
  TreeBudget budget;
  flatten_nodes(tree.nodes, path, result, budget);
  return result;
}

// ---------------------------------------------------------------------------
// Count (recursive)
// ---------------------------------------------------------------------------

static void count_nodes(const std::vector<TreeNode> &nodes, std::size_t &mods,
                        std::size_t &seps, TreeBudget &budget, std::size_t depth) {
  for (const auto &node : nodes) {
    budget.visit(depth);
    if (auto *sep = std::get_if<SeparatorNode>(&node.data)) {
      ++seps;
      count_nodes(sep->children, mods, seps, budget, depth + 1);
    } else if (std::get_if<ModNode>(&node.data)) {
      ++mods;
    }
  }
}

std::size_t count_tree_mods(const TreeRoot &tree) {
  std::size_t mods = 0, seps = 0;
  TreeBudget budget;
  count_nodes(tree.nodes, mods, seps, budget, 1);
  return mods;
}

std::size_t count_tree_separators(const TreeRoot &tree) {
  std::size_t mods = 0, seps = 0;
  TreeBudget budget;
  count_nodes(tree.nodes, mods, seps, budget, 1);
  return seps;
}

// ---------------------------------------------------------------------------
// Serialize
// ---------------------------------------------------------------------------

static nlohmann::json serialize_node(const TreeNode &node, TreeBudget &budget,
                                     std::size_t depth) {
  budget.visit(depth);
  if (auto *sep = std::get_if<SeparatorNode>(&node.data)) {
    nlohmann::json j;
    j["type"]      = "separator";
    j["name"]      = sep->name;
    j["collapsed"] = sep->collapsed;
    if (!sep->color.empty())
      j["color"] = sep->color;
    j["children"] = nlohmann::json::array();
    for (const auto &child : sep->children) {
      j["children"].push_back(serialize_node(child, budget, depth + 1));
    }
    return j;
  }
  if (auto *mod = std::get_if<ModNode>(&node.data)) {
    return {{"type", "mod"}, {"id", mod->id}, {"enabled", mod->enabled}};
  }
  return nullptr;
}

nlohmann::json serialize_tree(const TreeRoot &tree) {
  nlohmann::json j;
  TreeBudget budget;
  j["nodes"] = nlohmann::json::array();
  for (const auto &node : tree.nodes) {
    j["nodes"].push_back(serialize_node(node, budget, 1));
  }
  return j;
}

// ---------------------------------------------------------------------------
// Validate
// ---------------------------------------------------------------------------

static void validate_nodes(const std::vector<TreeNode> &nodes,
                           const std::string &prefix,
                           std::unordered_set<std::string> &seen_ids,
                           Diagnostics &diag, TreeBudget &budget, std::size_t depth) {
  for (size_t i = 0; i < nodes.size(); ++i) {
    budget.visit(depth);
    const auto &node = nodes[i];
    std::string loc  = prefix + "nodes[" + std::to_string(i) + "]";

    if (auto *sep = std::get_if<SeparatorNode>(&node.data)) {
      if (sep->name.empty()) {
        diag.push_back({Diagnostic::Severity::Error, loc + ".name",
                        "separator name must not be empty"});
      }
      validate_nodes(sep->children, loc + ".children.", seen_ids, diag, budget,
                     depth + 1);
    } else if (auto *mod = std::get_if<ModNode>(&node.data)) {
      if (mod->id.empty()) {
        diag.push_back(
            {Diagnostic::Severity::Error, loc + ".id", "mod id must not be empty"});
      }
      if (!seen_ids.insert(mod->id).second) {
        diag.push_back(
            {Diagnostic::Severity::Error, loc + ".id", "duplicate mod id: " + mod->id});
      }
    } else {
      diag.push_back({Diagnostic::Severity::Error, loc, "unknown node type"});
    }
  }
}

Diagnostics validate_tree(const TreeRoot &tree) {
  Diagnostics diag;
  std::unordered_set<std::string> seen_ids;
  TreeBudget budget;
  try {
    validate_nodes(tree.nodes, "", seen_ids, diag, budget, 1);
  } catch (const nlohmann::json::out_of_range &e) {
    diag.push_back({Diagnostic::Severity::Error, "nodes", e.what()});
  }
  return diag;
}

}  // namespace engine::gmmpack
