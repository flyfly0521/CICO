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

// CICO: the parser-only part of NeuG's pattern_agg_expr.h (IncGQ upstream
// develop 5eabcacf). The compiler's WSHORTEST index rewriters read the parsed
// PatternAggSpec; PatternAggExpr itself is execution code, which CICO does
// not include.

#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace neug {
namespace execution {

enum class PatternAggKind { kCount, kSum, kMin, kMax, kAvg };

// Direction of one step, expressed relative to the walk from the $s anchor to
// the $t anchor.
enum class PatternHopDirection { kOut, kIn, kBoth };

struct PatternAggConstraint {
  std::string property;
  std::string literal;
};

struct PatternAggHop {
  PatternHopDirection direction = PatternHopDirection::kOut;
  std::string edge_name;
  std::vector<std::string> edge_labels;
  std::vector<PatternAggConstraint> edge_constraints;
  std::string vertex_name;
  std::vector<std::string> vertex_labels;
  std::vector<PatternAggConstraint> vertex_constraints;
};

// A separate MATCH rooted at an intermediate vertex of the endpoint chain.
// The recursive hop uses WALK semantics; the tail carries an inclusive window.
struct PatternAggBranch {
  std::string anchor_var;
  PatternAggHop recursive_hop;
  uint32_t hop_lower = 0;
  uint32_t hop_upper = UINT32_MAX; // Inclusive user bound, as in Cypher.
  PatternAggHop tail_hop;
  std::string window_property;
};

struct PatternAggSpec {
  PatternAggKind kind = PatternAggKind::kCount;
  std::string agg_var;
  std::string agg_property;
  // MIN(ABS(a.x-b.y)) evaluates the two numeric operands as DOUBLE, just
  // like MIN(ABS(CAST(a.x,'DOUBLE')-CAST(b.y,'DOUBLE'))) in a FILL source.
  bool absolute_difference = false;
  std::string second_agg_var;
  std::string second_agg_property;
  bool label_sum = false;
  std::vector<std::pair<std::string, std::string>> label_conditions;
  double label_then = 0.0;
  double label_else = 0.0;
  std::optional<PatternAggBranch> branch;
  bool start_at_source = true;
  std::vector<PatternAggHop> hops;
};

// Parses "count", "SUM(r.weight)" or "MIN(ABS(a.year-b.year))" with a chain such as
// "($s)<-[:HASCREATOR]-(:COMMENT)-[:REPLYOF]->(:COMMENT)-[:HASCREATOR]->($t)".
// A chain written from the $t anchor is reversed here so that evaluators only
// ever walk in one direction.
PatternAggSpec parse_pattern_agg_spec(const std::string& agg_text,
                                      const std::string& pattern_text);

}  // namespace execution
}  // namespace neug
