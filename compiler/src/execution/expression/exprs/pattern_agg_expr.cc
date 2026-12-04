/** Copyright 2020 Alibaba Group Holding Limited.
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 * 	http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */

// CICO: the parser of NeuG's pattern_agg_expr.cc (IncGQ upstream develop
// 5eabcacf), unchanged; the evaluator (PatternAggExpr and its bound form)
// is execution code and is not included.

#include "neug/execution/expression/exprs/pattern_agg_expr.h"

#include <algorithm>
#include <cctype>
#include <regex>
#include <unordered_set>

#include "neug/utils/exception/exception.h"

namespace neug {
namespace execution {
namespace {

class Scanner {
 public:
  explicit Scanner(const std::string& text) : text_(text) {}

  bool eof() const { return pos_ >= text_.size(); }
  char cur() const { return text_[pos_]; }

  void skip_space() {
    while (!eof() && std::isspace(static_cast<unsigned char>(text_[pos_]))) {
      ++pos_;
    }
  }

  bool at(char candidate) const { return !eof() && cur() == candidate; }

  bool optional(char candidate) {
    skip_space();
    if (at(candidate)) {
      ++pos_;
      return true;
    }
    return false;
  }

  void eat(char expected) {
    skip_space();
    if (!at(expected)) {
      fail(std::string("expected '") + expected + "'");
    }
    ++pos_;
  }

  std::string name() {
    skip_space();
    size_t start = pos_;
    if (eof() || !is_name_start(text_[pos_])) {
      fail("expected a name");
    }
    ++pos_;
    while (!eof() && is_name_char(text_[pos_])) {
      ++pos_;
    }
    return text_.substr(start, pos_ - start);
  }

  std::string literal() {
    skip_space();
    if (eof()) {
      fail("expected a literal");
    }
    char quote = cur();
    if (quote == '\'' || quote == '"') {
      size_t closing = text_.find(quote, pos_ + 1);
      if (closing == std::string::npos) {
        fail("unterminated string literal");
      }
      std::string value = text_.substr(pos_ + 1, closing - pos_ - 1);
      pos_ = closing + 1;
      return quote + value + quote;
    }
    size_t start = pos_;
    while (!eof() &&
           (std::isalnum(static_cast<unsigned char>(text_[pos_])) ||
            text_[pos_] == '.' || text_[pos_] == '_' || text_[pos_] == '-')) {
      ++pos_;
    }
    if (start == pos_) {
      fail("expected a literal");
    }
    return text_.substr(start, pos_ - start);
  }

  [[noreturn]] void fail(const std::string& reason) const {
    THROW_PARSER_EXCEPTION("Malformed WSHORTEST pattern at offset " +
                           std::to_string(pos_) + ": " + reason + " in \"" +
                           text_ + "\"");
  }

 private:
  static bool is_name_start(char c) {
    return std::isalpha(static_cast<unsigned char>(c)) != 0 || c == '_' ||
           c == '$';
  }

  static bool is_name_char(char c) {
    return is_name_start(c) || std::isdigit(static_cast<unsigned char>(c)) != 0;
  }

  const std::string& text_;
  size_t pos_ = 0;
};

bool is_anchor(const std::string& name) { return name == "$s" || name == "$t"; }

std::string trim(const std::string& text) {
  size_t begin = text.find_first_not_of(" \t\n");
  if (begin == std::string::npos) {
    return std::string();
  }
  size_t end = text.find_last_not_of(" \t\n");
  return text.substr(begin, end - begin + 1);
}

void scan_labels(Scanner& scanner, std::vector<std::string>& labels) {
  scanner.skip_space();
  while (scanner.at(':') || scanner.at('|')) {
    scanner.eat(scanner.cur());
    labels.push_back(scanner.name());
    scanner.skip_space();
  }
}

void scan_constraints(Scanner& scanner,
                      std::vector<PatternAggConstraint>& constraints) {
  scanner.skip_space();
  if (!scanner.at('{')) {
    return;
  }
  scanner.eat('{');
  while (true) {
    PatternAggConstraint constraint;
    constraint.property = scanner.name();
    scanner.skip_space();
    if (!scanner.at(':') && !scanner.at('=')) {
      scanner.fail("expected ':' in a property constraint");
    }
    scanner.eat(scanner.cur());
    constraint.literal = scanner.literal();
    constraints.push_back(std::move(constraint));
    scanner.skip_space();
    if (!scanner.optional(',')) {
      break;
    }
  }
  scanner.eat('}');
}

struct ScannedSpec {
  std::string name;
  std::vector<std::string> labels;
  std::vector<PatternAggConstraint> constraints;
};

ScannedSpec scan_spec(Scanner& scanner, char opener, char closer) {
  scanner.eat(opener);
  ScannedSpec spec;
  scanner.skip_space();
  if (!scanner.at(':') && !scanner.at('|') && !scanner.at('{') &&
      !scanner.at(closer)) {
    spec.name = scanner.name();
  }
  scan_labels(scanner, spec.labels);
  scan_constraints(scanner, spec.constraints);
  scanner.eat(closer);
  return spec;
}

// Reads "-[...]->", "<-[...]-" or "-[...]-" and fills in the edge part of the
// hop; the caller reads the vertex that follows.
PatternHopDirection scan_step(Scanner& scanner, PatternAggHop& hop) {
  scanner.skip_space();
  bool left = scanner.optional('<');
  if (!scanner.optional('-')) {
    scanner.fail("expected '-' or '<-' before the edge specification");
  }
  ScannedSpec edge = scan_spec(scanner, '[', ']');
  hop.edge_name = edge.name;
  hop.edge_labels = std::move(edge.labels);
  hop.edge_constraints = std::move(edge.constraints);

  bool right = false;
  if (scanner.optional('-')) {
    right = scanner.optional('>');
  } else {
    scanner.fail("expected '-' after the edge specification");
  }
  if (left && right) {
    scanner.fail("an edge cannot point in both directions");
  }
  if (left) {
    return PatternHopDirection::kIn;
  }
  return right ? PatternHopDirection::kOut : PatternHopDirection::kBoth;
}

// Rewrites a chain written from the $t anchor into the canonical $s-first
// order, so that evaluators only ever walk in one direction.
void canonicalize_chain_order(PatternAggSpec& spec) {
  if (spec.start_at_source) {
    return;
  }
  size_t num_hops = spec.hops.size();
  std::vector<PatternAggHop> reordered(num_hops);
  for (size_t j = 0; j < num_hops; ++j) {
    const PatternAggHop& source = spec.hops[num_hops - 1 - j];
    PatternAggHop& hop = reordered[j];
    if (source.direction == PatternHopDirection::kOut) {
      hop.direction = PatternHopDirection::kIn;
    } else if (source.direction == PatternHopDirection::kIn) {
      hop.direction = PatternHopDirection::kOut;
    } else {
      hop.direction = PatternHopDirection::kBoth;
    }
    hop.edge_name = source.edge_name;
    hop.edge_labels = source.edge_labels;
    hop.edge_constraints = source.edge_constraints;
    // The vertex at the far end of this step was the near end of the step
    // before it; the terminal anchor carries no specification.
    if (j + 1 < num_hops) {
      const PatternAggHop& ahead = spec.hops[num_hops - 2 - j];
      hop.vertex_name = ahead.vertex_name;
      hop.vertex_labels = ahead.vertex_labels;
      hop.vertex_constraints = ahead.vertex_constraints;
    }
  }
  spec.hops = std::move(reordered);
  spec.start_at_source = true;
}

PatternAggKind parse_agg_kind(const std::string& text, std::string& var,
                              std::string& property) {
  std::string lowered = trim(text);
  std::transform(lowered.begin(), lowered.end(), lowered.begin(), [](char c) {
    return static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
  });
  size_t open = lowered.find('(');
  if (open == std::string::npos) {
    if (lowered == "count" || lowered == "count(*)") {
      return PatternAggKind::kCount;
    }
    THROW_PARSER_EXCEPTION(
        "The first pattern_agg argument must be count, or one of "
        "SUM/MIN/MAX/AVG over a named variable, but got: " +
        text);
  }
  size_t close = lowered.rfind(')');
  if (close == std::string::npos || close < open) {
    THROW_PARSER_EXCEPTION("Malformed pattern_agg aggregate argument: " + text);
  }
  std::string func = lowered.substr(0, open);
  std::string argument = trim(text.substr(open + 1, close - open - 1));
  size_t dot = argument.find('.');
  if (dot == std::string::npos) {
    THROW_PARSER_EXCEPTION(
        "Expected an aggregate argument of the form <variable>.<property>, "
        "but got: " +
        argument);
  }
  var = trim(argument.substr(0, dot));
  property = trim(argument.substr(dot + 1));
  if (func == "sum") {
    return PatternAggKind::kSum;
  }
  if (func == "min") {
    return PatternAggKind::kMin;
  }
  if (func == "max") {
    return PatternAggKind::kMax;
  }
  if (func == "avg") {
    return PatternAggKind::kAvg;
  }
  THROW_PARSER_EXCEPTION("Unsupported pattern_agg aggregate function: " + func);
}

}  // namespace

// The restricted grammar keeps the two MATCH regions explicit. It does not
// flatten the rooted branch into the endpoint chain or silently ignore text.
static std::pair<std::string, std::optional<PatternAggBranch>> split_pattern_branch(
    const std::string& text) {
  static const std::regex matches(R"(^\s*MATCH\s+([\s\S]+?)\s+MATCH\s+([\s\S]+?)\s+WHERE\s+([\s\S]+)$)",
                                  std::regex::icase);
  std::smatch parts;
  if (!std::regex_match(text, parts, matches)) return {text, std::nullopt};
  PatternAggBranch branch;
  std::string branch_text = parts[2];
  static const std::regex range(R"(\*([0-9]+)\.\.([0-9]*))");
  std::smatch bounds;
  if (!std::regex_search(branch_text, bounds, range))
    THROW_PARSER_EXCEPTION("A rooted pattern branch requires an explicit WALK range");
  const auto first_edge_open = branch_text.find('[');
  const auto first_edge_close = branch_text.find(']');
  if (first_edge_open == std::string::npos || first_edge_close == std::string::npos ||
      static_cast<size_t>(bounds.position()) < first_edge_open ||
      static_cast<size_t>(bounds.position()) > first_edge_close)
    THROW_PARSER_EXCEPTION("Only the first rooted-branch hop may be recursive");
  const auto lower = std::stoull(bounds[1]);
  const auto upper = bounds[2].length() ? std::stoull(bounds[2]) : uint64_t{UINT32_MAX};
  if (lower > upper || upper > UINT32_MAX)
    THROW_PARSER_EXCEPTION("Invalid rooted pattern WALK bounds");
  branch.hop_lower = static_cast<uint32_t>(lower);
  branch.hop_upper = static_cast<uint32_t>(upper);
  branch_text.erase(static_cast<size_t>(bounds.position()), static_cast<size_t>(bounds.length()));
  Scanner scanner(branch_text);
  auto anchor = scan_spec(scanner, '(', ')');
  if (anchor.name.empty() || is_anchor(anchor.name) || !anchor.labels.empty() ||
      !anchor.constraints.empty())
    scanner.fail("branch must start at an unconstrained named intermediate vertex");
  branch.anchor_var = anchor.name;
  branch.recursive_hop.direction = scan_step(scanner, branch.recursive_hop);
  auto root = scan_spec(scanner, '(', ')');
  if (!root.constraints.empty()) scanner.fail("root constraints are unsupported");
  branch.recursive_hop.vertex_name = root.name;
  branch.recursive_hop.vertex_labels = std::move(root.labels);
  branch.tail_hop.direction = scan_step(scanner, branch.tail_hop);
  auto tail = scan_spec(scanner, '(', ')');
  branch.tail_hop.vertex_name = tail.name;
  branch.tail_hop.vertex_labels = std::move(tail.labels);
  branch.tail_hop.vertex_constraints = std::move(tail.constraints);
  scanner.skip_space();
  if (!scanner.eof()) scanner.fail("unexpected text after rooted branch");
  static const std::regex window(
      R"(^\s*([A-Za-z_][A-Za-z_0-9]*)\.([A-Za-z_][A-Za-z_0-9]*)\s*>=\s*\$arg0\s+AND\s+([A-Za-z_][A-Za-z_0-9]*)\.([A-Za-z_][A-Za-z_0-9]*)\s*<=\s*\$arg1\s*$)",
      std::regex::icase);
  std::smatch filter;
  const std::string predicate = parts[3];
  if (!std::regex_match(predicate, filter, window) ||
      filter[1] != branch.tail_hop.vertex_name || filter[3] != filter[1] || filter[4] != filter[2])
    THROW_PARSER_EXCEPTION("Rooted branch requires an inclusive timestamp window on its terminal vertex");
  branch.window_property = filter[2];
  return {parts[1], std::move(branch)};
}

PatternAggSpec parse_pattern_agg_spec(const std::string& agg_text,
                                      const std::string& pattern_text) {
  PatternAggSpec spec;
  auto [chain_text, branch] = split_pattern_branch(pattern_text);
  spec.branch = std::move(branch);
  static const std::regex label_sum(
      R"(^\s*sum\s*\(\s*case\s+when\s+([\s\S]+?)\s+then\s+([0-9]+(?:\.[0-9]+)?)\s+else\s+([0-9]+(?:\.[0-9]+)?)\s+end\s*\)\s*$)",
      std::regex::icase);
  static const std::regex label_condition(
      R"(^\s*label\s*\(\s*([A-Za-z_][A-Za-z_0-9]*)\s*\)\s*=\s*['"]([A-Za-z_][A-Za-z_0-9]*)['"]\s*(?:OR\s+([\s\S]+))?$)",
      std::regex::icase);
  std::smatch label_fields;
  if (std::regex_match(agg_text, label_fields, label_sum)) {
    spec.kind = PatternAggKind::kSum;
    spec.label_sum = true;
    spec.label_then = std::stod(label_fields[2]);
    spec.label_else = std::stod(label_fields[3]);
    std::string conditions = label_fields[1];
    while (!conditions.empty()) {
      std::smatch condition;
      if (!std::regex_match(conditions, condition, label_condition))
        THROW_PARSER_EXCEPTION("Unsupported label-conditioned pattern sum");
      spec.label_conditions.emplace_back(condition[1], condition[2]);
      conditions = condition[3];
    }
  }
  static const std::regex difference(
      R"(^\s*min\s*\(\s*abs\s*\(\s*([A-Za-z_][A-Za-z_0-9]*)\.([A-Za-z_][A-Za-z_0-9]*)\s*-\s*([A-Za-z_][A-Za-z_0-9]*)\.([A-Za-z_][A-Za-z_0-9]*)\s*\)\s*\)\s*$)",
      std::regex::icase);
  std::smatch fields;
  if (spec.label_sum) {
    // Already parsed above.
  } else if (std::regex_match(agg_text, fields, difference)) {
    spec.kind = PatternAggKind::kMin; spec.absolute_difference = true;
    spec.agg_var = fields[1]; spec.agg_property = fields[2];
    spec.second_agg_var = fields[3]; spec.second_agg_property = fields[4];
  } else {
    spec.kind = parse_agg_kind(agg_text, spec.agg_var, spec.agg_property);
  }

  Scanner scanner(chain_text);
  ScannedSpec first = scan_spec(scanner, '(', ')');
  if (!is_anchor(first.name)) {
    scanner.fail("the chain must start at the $s or $t anchor");
  }
  if (!first.labels.empty() || !first.constraints.empty()) {
    scanner.fail("anchors cannot carry labels or property constraints");
  }
  spec.start_at_source = first.name == "$s";
  std::string end_anchor = spec.start_at_source ? "$t" : "$s";

  std::string terminal_anchor = first.name;
  while (true) {
    scanner.skip_space();
    if (scanner.eof()) {
      break;
    }
    PatternAggHop hop;
    hop.direction = scan_step(scanner, hop);
    ScannedSpec vertex = scan_spec(scanner, '(', ')');
    if (is_anchor(vertex.name)) {
      if (vertex.name != end_anchor) {
        scanner.fail("the chain must end at the other anchor");
      }
      if (!vertex.labels.empty() || !vertex.constraints.empty()) {
        scanner.fail("anchors cannot carry labels or property constraints");
      }
      // The terminal anchor is matched against the walked edge's own
      // endpoints, so this hop keeps its edge but has no vertex part.
      spec.hops.push_back(std::move(hop));
      terminal_anchor = vertex.name;
      break;
    }
    hop.vertex_name = vertex.name;
    hop.vertex_labels = std::move(vertex.labels);
    hop.vertex_constraints = std::move(vertex.constraints);
    spec.hops.push_back(std::move(hop));
  }
  if (terminal_anchor != end_anchor) {
    scanner.fail("the chain must end at the other anchor");
  }
  if (spec.hops.empty()) {
    THROW_PARSER_EXCEPTION(
        "pattern_agg requires a pattern with at least one edge");
  }
  scanner.skip_space();
  if (!scanner.eof()) scanner.fail("unexpected text after endpoint chain");
  if (spec.branch && !spec.label_sum)
    THROW_PARSER_EXCEPTION("Rooted timestamp branches require a label-conditioned SUM");
  canonicalize_chain_order(spec);
  if (spec.branch) {
    std::unordered_set<std::string> names;
    const auto declare = [&](const std::string& name) {
      if (!name.empty() && !names.insert(name).second)
        THROW_PARSER_EXCEPTION("Repeated pattern variable is unsupported: " + name);
    };
    for (const auto& hop : spec.hops) {
      declare(hop.edge_name);
      declare(hop.vertex_name);
    }
    if (!names.contains(spec.branch->anchor_var))
      THROW_PARSER_EXCEPTION("Unknown rooted branch anchor: " + spec.branch->anchor_var);
    declare(spec.branch->recursive_hop.edge_name);
    declare(spec.branch->recursive_hop.vertex_name);
    declare(spec.branch->tail_hop.edge_name);
    declare(spec.branch->tail_hop.vertex_name);
  }
  return spec;
}

}  // namespace execution
}  // namespace neug
