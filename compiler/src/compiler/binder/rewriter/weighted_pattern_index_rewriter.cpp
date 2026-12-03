#include "neug/compiler/binder/rewriter/rewrite_events.h"
#include "neug/compiler/binder/rewriter/bound_rewrite_trace.h"
#include "neug/compiler/binder/rewriter/weighted_pattern_index_rewriter.h"
#include "neug/compiler/binder/rewriter/windowed_pattern_index_rewriter.h"
#include <algorithm>
#include <functional>
#include <map>
#include <optional>
#include <set>
#include "glog/logging.h"
#include "neug/compiler/binder/binder.h"
#include "neug/compiler/binder/expression/aggregate_function_expression.h"
#include "neug/compiler/binder/expression/case_expression.h"
#include "neug/compiler/binder/expression/literal_expression.h"
#include "neug/compiler/binder/expression/property_expression.h"
#include "neug/compiler/binder/expression/scalar_function_expression.h"
#include "neug/compiler/binder/query/bound_regular_query.h"
#include "neug/compiler/binder/query/reading_clause/bound_match_clause.h"
#include "neug/compiler/catalog/catalog.h"
#include "neug/compiler/catalog/catalog_entry/fill_index_aux_info.h"
#include "neug/compiler/catalog/catalog_entry/index_catalog_entry.h"
#include "neug/compiler/catalog/catalog_entry/rel_group_catalog_entry.h"
#include "neug/compiler/main/client_context.h"
#include "neug/compiler/common/types/value/nested.h"
#include "neug/compiler/parser/parser.h"
#include "neug/compiler/function/pattern/pattern_agg_function.h"
#include "neug/execution/expression/exprs/pattern_agg_expr.h"

namespace neug::binder {
namespace {
using namespace common;
using namespace catalog;
using execution::PatternAggKind;
using execution::PatternAggSpec;
using execution::PatternHopDirection;
using Labels = std::map<table_id_t, std::string>;
using Expr = std::shared_ptr<Expression>;

std::vector<std::string> labels(const NodeOrRelExpression& value, const Labels& rels) {
  std::set<std::string> names;
  for (const auto* entry : value.getEntries()) {
    auto it = rels.find(entry->getTableID());
    names.insert(it == rels.end() ? entry->getName() : it->second);
  }
  return {names.begin(), names.end()};
}

std::string signature(const PatternAggSpec& spec) {
  std::string result;
  for (const auto& hop : spec.hops) {
    if (!hop.edge_constraints.empty() || !hop.vertex_constraints.empty()) return {};
    result += std::to_string(static_cast<int>(hop.direction)) + "[";
    auto edges = hop.edge_labels, nodes = hop.vertex_labels;
    std::sort(edges.begin(), edges.end()); std::sort(nodes.begin(), nodes.end());
    for (const auto& name : edges) result += name + ":";
    result += "](";
    for (const auto& name : nodes) result += name + ":";
    result += ")";
  }
  return result;
}

const QueryGraph* closedMatch(const NormalizedQueryPart& part) {
  if (part.hasUpdatingClause() || part.hasProjectionBodyPredicate() ||
      part.getNumReadingClause() != 1 || !part.hasProjectionBody()) return nullptr;
  auto* clause = part.getReadingClause(0);
  if (clause->getClauseType() != ClauseType::MATCH) return nullptr;
  auto& match = clause->constCast<BoundMatchClause>();
  auto* collection = match.getQueryGraphCollection();
  auto* body = part.getProjectionBody();
  if (match.hasPredicate() || match.getMatchClauseType() != MatchClauseType::MATCH ||
      collection->getNumQueryGraphs() != 1 || body->isDistinct() ||
      body->hasOrderByExpressions() || body->hasSkipOrLimit()) return nullptr;
  return collection->getQueryGraph(0);
}

// A simple chain, visited once, with both endpoints fixed by the stored edge.
// Reject branches, cycles, optional matches, recursion and row predicates.
std::optional<PatternAggSpec> chain(const QueryGraph& graph,
    const std::string& src, const std::string& dst, const Labels& rels) {
  if (src == dst || graph.getNumQueryNodes() != graph.getNumQueryRels() + 1) return {};
  PatternAggSpec spec;
  std::set<std::string> used;
  std::string current = src;
  while (current != dst) {
    std::shared_ptr<RelExpression> next;
    for (auto& edge : graph.getQueryRels()) {
      if (used.contains(edge->getUniqueName())) continue;
      if (edge->getSrcNode()->getUniqueName() != current &&
          edge->getDstNode()->getUniqueName() != current) continue;
      if (next) return {};
      next = edge;
    }
    if (!next || next->isRecursive() || next->getDirectionType() != RelDirectionType::SINGLE) return {};
    used.insert(next->getUniqueName());
    bool forward = next->getSrcNode()->getUniqueName() == current;
    auto node = forward ? next->getDstNode() : next->getSrcNode();
    execution::PatternAggHop hop;
    hop.direction = forward ? PatternHopDirection::kOut : PatternHopDirection::kIn;
    hop.edge_name = next->getUniqueName();
    hop.edge_labels = labels(*next, rels);
    current = node->getUniqueName();
    if (current != dst) {
      hop.vertex_name = current;
      hop.vertex_labels = labels(*node, {});
    }
    spec.hops.push_back(std::move(hop));
  }
  if (used.size() != graph.getNumQueryRels()) return {};
  return spec;
}

struct StoredAggregate {
  table_id_t table;
  std::string index, property, path, aggregate, witness;
  bool unconditional_count = false;
};

// The traversal evaluates its edge predicate before its weight. A positive
// count of the exact same pattern proves that the stored MIN has a source
// group. Only mandatory AND terms and strict comparisons against zero qualify.
std::optional<std::string> positiveCountPath(const Expr& predicate) {
  if (!predicate) return {};
  if (predicate->getNumChildren() != 2) return {};
  Expr count, zero;
  if (predicate->expressionType == ExpressionType::GREATER_THAN) {
    count = predicate->getChild(0); zero = predicate->getChild(1);
  } else if (predicate->expressionType == ExpressionType::LESS_THAN) {
    zero = predicate->getChild(0); count = predicate->getChild(1);
  } else return {};
  if (zero->expressionType == ExpressionType::FUNCTION &&
      zero->constCast<ScalarFunctionExpression>().getFunction().name == "CAST" &&
      zero->getDataType().getLogicalTypeID() == LogicalTypeID::DOUBLE &&
      (zero->getNumChildren() == 1 || zero->getNumChildren() == 2))
    zero = zero->getChild(0);
  if (zero->expressionType != ExpressionType::LITERAL) return {};
  const auto value = zero->constCast<LiteralExpression>().getValue();
  if (value.isNull()) return {};
  bool isZero = false;
  switch (value.getDataType().getLogicalTypeID()) {
  case LogicalTypeID::INT64: isZero = value.getValue<int64_t>() == 0; break;
  case LogicalTypeID::INT32: isZero = value.getValue<int32_t>() == 0; break;
  case LogicalTypeID::DOUBLE: isZero = value.getValue<double>() == 0.0; break;
  default: return {};
  }
  if (!isZero || count->expressionType != ExpressionType::FUNCTION ||
      count->getNumChildren() != 2 ||
      count->constCast<ScalarFunctionExpression>().getFunction().name != function::PatternAggFunction::name)
    return {};
  for (const auto& child : count->getChildren())
    if (child->expressionType != ExpressionType::LITERAL ||
        child->getDataType().getLogicalTypeID() != LogicalTypeID::STRING) return {};
  try {
    const auto spec = execution::parse_pattern_agg_spec(
        count->getChild(0)->constCast<LiteralExpression>().getValue().getValue<std::string>(),
        count->getChild(1)->constCast<LiteralExpression>().getValue().getValue<std::string>());
    if (spec.kind != PatternAggKind::kCount) return {};
    auto path = signature(spec);
    return path.empty() ? std::nullopt : std::optional<std::string>{std::move(path)};
  } catch (const std::exception&) { return {}; }
}

bool positiveCountGuard(const Expr& predicate, const std::string& path) {
  if (!predicate) return false;
  if (predicate->expressionType == ExpressionType::AND) {
    for (const auto& child : predicate->getChildren())
      if (positiveCountGuard(child, path)) return true;
    return false;
  }
  auto matched = positiveCountPath(predicate);
  return matched && *matched == path;
}

std::string differenceSignature(const PatternAggSpec& spec) {
  const auto key = [&](const std::string& var, const std::string& property) -> std::string {
    for (size_t i = 0; i < spec.hops.size(); ++i)
      if (spec.hops[i].edge_name == var) return std::to_string(i) + "." + property;
    return {};
  };
  auto left = key(spec.agg_var, spec.agg_property), right = key(spec.second_agg_var, spec.second_agg_property);
  if (left.empty() || right.empty()) return {};
  if (left > right) std::swap(left, right);
  return "min-abs-double:" + left + ":" + right;
}

std::shared_ptr<PropertyExpression> doubleIntegerProperty(Expr e) {
  if (e->getDataType().getLogicalTypeID() != LogicalTypeID::DOUBLE ||
      e->expressionType != ExpressionType::FUNCTION || e->getNumChildren() < 1) return nullptr;
  const auto& name = e->constCast<ScalarFunctionExpression>().getFunction().name;
  if (name != "CAST" && name != "CAST_TO_DOUBLE") return nullptr;
  e = e->getChild(0);
  if (e->expressionType != ExpressionType::PROPERTY) return nullptr;
  const auto type = e->getDataType().getLogicalTypeID();
  if (type != LogicalTypeID::INT8 && type != LogicalTypeID::INT16 && type != LogicalTypeID::INT32) return nullptr;
  return std::static_pointer_cast<PropertyExpression>(e);
}

std::optional<PatternAggSpec> minimumDifference(const AggregateFunctionExpression& agg,
                                              const PatternAggSpec& path) {
  if (agg.getFunction().name != "MIN" || agg.getNumChildren() != 1) return {};
  auto value = agg.getChild(0);
  const auto function = [](const Expr& e, const std::string& name, size_t children) {
    return e->expressionType == ExpressionType::FUNCTION && e->getNumChildren() == children &&
        e->constCast<ScalarFunctionExpression>().getFunction().name == name;
  };
  Expr left, right;
  if (function(value, "ABS", 1)) {
    value = value->getChild(0);
    if (!function(value, "-", 2) || value->getDataType().getLogicalTypeID() != LogicalTypeID::DOUBLE) return {};
    left = value->getChild(0); right = value->getChild(1);
  } else if (value->expressionType == ExpressionType::CASE_ELSE) {
    const auto& c = value->constCast<CaseExpression>();
    if (c.getNumCaseAlternatives() != 1) return {};
    auto* a = c.getCaseAlternative(0);
    auto condition = a->whenExpression;
    if (condition->expressionType != ExpressionType::GREATER_THAN_EQUALS || condition->getNumChildren() != 2 ||
        !function(a->thenExpression, "-", 2) || !function(c.getElseExpression(), "-", 2)) return {};
    left = condition->getChild(0); right = condition->getChild(1);
    const auto same = [](const Expr& x, const Expr& y) {
      auto a = doubleIntegerProperty(x), b = doubleIntegerProperty(y);
      return a && b && a->getUniqueName() == b->getUniqueName();
    };
    if (!same(a->thenExpression->getChild(0), left) || !same(a->thenExpression->getChild(1), right) ||
        !same(c.getElseExpression()->getChild(0), right) || !same(c.getElseExpression()->getChild(1), left)) return {};
  } else return {};
  auto a = doubleIntegerProperty(left), b = doubleIntegerProperty(right);
  if (!a || !b) return {};
  auto result = path;
  result.kind = PatternAggKind::kMin; result.absolute_difference = true;
  result.agg_var = a->getVariableName(); result.agg_property = a->getPropertyName();
  result.second_agg_var = b->getVariableName(); result.second_agg_property = b->getPropertyName();
  if (differenceSignature(result).empty()) return {};
  return result;
}

bool endpointKey(const Expr& expr, const std::string& name) {
  if (!expr || expr->expressionType != ExpressionType::PROPERTY) return false;
  auto& p = expr->constCast<PropertyExpression>();
  return p.isPrimaryKey() && p.getVariableName() == name;
}

std::optional<PatternAggSpec> conditionalCount(const AggregateFunctionExpression& agg,
                                             const PatternAggSpec& path,
                                             const QueryGraph& graph) {
  if (agg.getFunction().name != "SUM" || agg.getNumChildren() != 1) return {};
  auto expression = agg.getChild(0);
  if (expression->expressionType != ExpressionType::CASE_ELSE) return {};
  const auto& value = expression->constCast<CaseExpression>();
  if (value.getNumCaseAlternatives() != 1) return {};
  const auto integer = [](const Expr& e, int64_t expected) {
    return e && e->expressionType == ExpressionType::LITERAL &&
        e->getDataType().getLogicalTypeID() == LogicalTypeID::INT64 &&
        e->constCast<LiteralExpression>().getValue().getValue<int64_t>() == expected;
  };
  auto* alternative = value.getCaseAlternative(0);
  if (!integer(alternative->thenExpression, 1) || !integer(value.getElseExpression(), 0)) return {};
  auto predicate = alternative->whenExpression;
  if (predicate->expressionType == ExpressionType::EQUALS && predicate->getNumChildren() == 2) {
    auto right = predicate->getChild(1);
    if (right->expressionType == ExpressionType::LITERAL && right->getDataType().getLogicalTypeID() == LogicalTypeID::BOOL &&
        right->constCast<LiteralExpression>().getValue().getValue<bool>()) predicate = predicate->getChild(0);
  }
  if (predicate->expressionType != ExpressionType::EQUALS || predicate->getNumChildren() != 2) return {};
  auto label = predicate->getChild(0), literal = predicate->getChild(1);
  if (label->expressionType == ExpressionType::LITERAL) std::swap(label, literal);
  if (literal->expressionType != ExpressionType::LITERAL || literal->getDataType().getLogicalTypeID() != LogicalTypeID::STRING ||
      label->expressionType != ExpressionType::FUNCTION || label->getNumChildren() != 2 ||
      label->constCast<ScalarFunctionExpression>().getFunction().name != "LABEL") return {};
  auto id = label->getChild(0), mapping = label->getChild(1);
  if (id->expressionType != ExpressionType::PROPERTY ||
      id->constCast<PropertyExpression>().getPropertyName() != InternalKeyword::ID ||
      mapping->expressionType != ExpressionType::LITERAL || mapping->getDataType().getLogicalTypeID() != LogicalTypeID::LIST) return {};
  const auto variable = id->constCast<PropertyExpression>().getVariableName();
  auto values = mapping->constCast<LiteralExpression>().getValue();
  bool verified = false;
  for (auto& node : graph.getQueryNodes()) {
    if (node->getUniqueName() != variable) continue;
    verified = true;
    for (auto* entry : node->getEntries()) {
      if (entry->getTableID() >= values.getChildrenSize()) return {};
      const auto* value = NestedVal::getChildVal(&values, entry->getTableID());
      if (value->isNull() || value->getDataType().getLogicalTypeID() != LogicalTypeID::STRING ||
          value->getValue<std::string>() != entry->getName()) return {};
    }
  }
  if (!verified) return {};
  const auto name = literal->constCast<LiteralExpression>().getValue().getValue<std::string>();
  auto result = path;
  for (auto& hop : result.hops) {
    if (hop.vertex_name != variable) continue;
    if (std::find(hop.vertex_labels.begin(), hop.vertex_labels.end(), name) == hop.vertex_labels.end()) return {};
    hop.vertex_labels = {name};
    return result;
  }
  return {};
}

std::vector<StoredAggregate> storedCounts(main::ClientContext& context,
    const std::vector<IndexCatalogEntry*>& entries, const Labels& rels) {
  std::vector<StoredAggregate> result;
  for (auto* entry : entries) {
    auto& info = entry->getAuxInfoUnsafe().cast<FillIndexAuxInfo>();
    // Source recomputation certifies that existing carrier endpoint pairs are
    // unique before publishing rewrite readiness. A parallel carrier scan can
    // multiply a public COUNT even though its per-pair pattern count is fixed.
    // Legacy/native readiness alone does not establish this certificate.
    if (!info.requiresSourceRecompute() || !info.isRewriteReady() ||
        info.getFillType() != FillEntryType::REL ||
        info.usesWorkloadCompatibility() || info.getSourceQuery().empty() ||
        context.getCatalog()->isExtendedIndexBuilding(entry->getName())) continue;
    auto* table = resolveFillTargetTable(info, context);
    if (!table) continue;
    const auto witness = info.getRowCountColumn();
    if (!witness.starts_with(InternalKeyword::FILL_ROW_COUNT_STATE_PREFIX) ||
        !table->containsProperty(witness) ||
        table->getProperty(witness).getType().getLogicalTypeID() != LogicalTypeID::INT64) continue;
    try {
      auto parsed = parser::Parser::parseQuery(info.getSourceQuery());
      if (parsed.size() != 1 || parsed[0]->getStatementType() != StatementType::QUERY) continue;
      Binder sourceBinder(&context); sourceBinder.setAllowIndexRewrite(false);
      auto bound = sourceBinder.bind(*parsed[0]);
      auto& query = bound->constCast<BoundRegularQuery>();
      if (query.getNumSingleQueries() != 1) continue;
      const auto* single = query.getSingleQuery(0);
      if (single->getNumQueryParts() != 2) continue;
      const auto* first = single->getQueryPart(0);
      const auto* last = single->getQueryPart(1);
      const auto* anchorGraph = closedMatch(*first);
      const auto* pathGraph = closedMatch(*last);
      if (!anchorGraph || !pathGraph || anchorGraph->getNumQueryRels() != 1 ||
          anchorGraph->getNumQueryNodes() != 2 ||
          first->getProjectionBody()->hasAggregateExpressions()) continue;
      auto anchor = anchorGraph->getQueryRels()[0];
      if (anchor->isRecursive() || anchor->getDirectionType() != RelDirectionType::SINGLE ||
          anchor->getTableIDs() != table_id_vector_t{table->getTableID()}) continue;
      auto src = anchor->getSrcNode()->getUniqueName(), dst = anchor->getDstNode()->getUniqueName();
      const auto visible = first->getProjectionBody()->getProjectionExpressions();
      if (visible.size() != 2 || visible[0]->getUniqueName() != src || visible[1]->getUniqueName() != dst) continue;
      auto spec = chain(*pathGraph, src, dst, rels);
      if (!spec) continue;
      const auto* body = last->getProjectionBody();
      const auto projected = body->getProjectionExpressions();
      const auto grouped = body->getGroupByExpressions();
      if (projected.size() < 3 || grouped.size() != 2 ||
          !endpointKey(projected[0], src) || !endpointKey(projected[1], dst) ||
          !endpointKey(grouped[0], src) || !endpointKey(grouped[1], dst)) continue;
      for (size_t i = 2; i < projected.size() && i - 2 < info.getTargetColumns().size(); ++i) {
        auto e = projected[i];
        if (e->expressionType != ExpressionType::AGGREGATE_FUNCTION) continue;
        auto& agg = e->constCast<AggregateFunctionExpression>();
        if (agg.isDistinct()) continue;
        auto name = agg.getFunction().name;
        auto aggregatePath = *spec;
        std::string aggregate = "count";
        if (name != "COUNT" && name != "COUNT_STAR") {
          auto narrowed = conditionalCount(agg, *spec, *pathGraph);
          if (narrowed) aggregatePath = *narrowed;
          else {
            auto difference = minimumDifference(agg, *spec);
            if (!difference) continue;
            aggregatePath = *difference;
            aggregate = differenceSignature(aggregatePath);
          }
        }
        if (name == "COUNT") {
          if (agg.getNumChildren() != 1) continue;
          auto child = agg.getChild(0);
          // Counts of mandatory pattern bindings are non-null. Properties are
          // not admitted: missing property values have different semantics.
          if (child->expressionType != ExpressionType::PATTERN) continue;
          bool found = false;
          for (auto& node : pathGraph->getQueryNodes()) found |= node->getUniqueName() == child->getUniqueName();
          for (auto& edge : pathGraph->getQueryRels()) found |= edge->getUniqueName() == child->getUniqueName();
          if (!found) continue;
        }
        auto property = info.getTargetColumns()[i - 2];
        if (!table->containsProperty(property) ||
            table->getProperty(property).getType().getLogicalTypeID() !=
                (aggregate == "count" ? LogicalTypeID::INT64 : LogicalTypeID::DOUBLE)) continue;
        result.push_back({table->getTableID(), entry->getName(), property, signature(aggregatePath), aggregate, witness,
                          name == "COUNT" || name == "COUNT_STAR"});
      }
    } catch (const std::exception&) {
      // A definition outside the supported proof domain is not a candidate.
    }
  }
  return result;
}

void transform(Expr& expr, const std::function<std::optional<Expr>(const Expr&)>& fn) {
  if (!expr) return;
  if (auto replacement = fn(expr)) { expr = *replacement; return; }
  if (expr->expressionType == ExpressionType::CASE_ELSE) {
    auto& value = expr->cast<CaseExpression>();
    for (size_t i = 0; i < value.getNumCaseAlternatives(); ++i) {
      auto* alternative = value.getCaseAlternative(i);
      transform(alternative->whenExpression, fn); transform(alternative->thenExpression, fn);
    }
    auto other = value.getElseExpression(); transform(other, fn); value.setElseExpression(other);
  }
  for (size_t i = 0; i < expr->getNumChildren(); ++i) {
    auto child = expr->getChild(i); transform(child, fn); expr->setChild(i, child);
  }
}
}

size_t rewriteWeightedPatternAggregates(NormalizedSingleQuery& query, Binder& binder,
    main::ClientContext& context, const std::vector<catalog::IndexCatalogEntry*>& entries) {
  std::vector<std::shared_ptr<RelExpression>> weighted;
  for (size_t pi = 0; pi < query.getNumQueryParts(); ++pi) {
    auto* part = query.getQueryPartUnsafe(pi);
    for (size_t ci = 0; ci < part->getNumReadingClause(); ++ci) {
      auto* clause = part->getReadingClause(ci);
      if (clause->getClauseType() != common::ClauseType::MATCH) continue;
      for (auto& rel : clause->cast<BoundMatchClause>().getQueryGraphCollection()->getQueryRels()) {
        auto* info = rel->getRecursiveInfo();
        if (info && info->bindData && info->bindData->weightPropertyExpr &&
            info->bindData->weightPropertyExpr->expressionType != common::ExpressionType::PROPERTY)
          weighted.push_back(rel);
      }
    }
  }
  if (weighted.empty()) return 0;
  std::optional<std::vector<StoredAggregate>> candidates;
  const auto& getCandidates = [&]() -> const std::vector<StoredAggregate>& {
    if (!candidates) {
      Labels rels;
      for (auto* group : context.getCatalog()->getRelGroupEntries(context.getTransaction()))
        for (auto id : group->getRelTableIDs()) rels.emplace(id, group->getName());
      candidates = storedCounts(context, entries, rels);
    }
    return *candidates;
  };
  size_t replaced = 0;
  for (auto& rel : weighted) {
    auto* recursive = rel->getRecursiveInfoUnsafe();
    const auto rewrite = [&](const Expr& expression) -> std::optional<Expr> {
      if (auto window = rewriteWindowedPatternAggregate(expression, *recursive->rel, binder, context, entries)) {
        ++replaced;
        return window;
      }
      if (auto path = positiveCountPath(expression);
          path && recursive->rel->getTableIDs().size() == 1) {
        for (const auto& candidate : getCandidates()) {
          if (!candidate.unconditional_count || candidate.path != *path ||
              candidate.table != recursive->rel->getTableIDs()[0]) continue;
          table_id_map_t<SingleLabelPropertyInfo> witnessInfo;
          witnessInfo.emplace(candidate.table, SingleLabelPropertyInfo(true, false));
          auto witness = std::make_shared<PropertyExpression>(common::LogicalType::INT64(),
              candidate.witness, recursive->rel->getUniqueName(), recursive->rel->getVariableName(),
              std::move(witnessInfo));
          // This state proves existence, not numeric path multiplicity.
          // Keep numeric COUNT substitutions on the public aggregate value.
          auto presence = std::make_shared<CaseExpression>(common::LogicalType::INT64(), witness,
              "__online_count_presence_" + witness->getUniqueName());
          presence->addCaseAlternative(binder.getExpressionBinder()->bindNullOperatorExpression(
              ExpressionType::IS_NULL, expression_vector{witness}),
              binder.getExpressionBinder()->createLiteralExpression(common::Value(int64_t{0})));
          ++replaced;
          recordBoundRewriteOnlineRead(candidate.index);
          ++::neug::binder::committedIndexRewrites, LOG(INFO) << "Successfully applied online weight aggregate index: " << candidate.index
                    << " property=" << candidate.witness;
          return binder.getExpressionBinder()->bindComparisonExpression(ExpressionType::GREATER_THAN,
              expression_vector{presence, binder.getExpressionBinder()->createLiteralExpression(common::Value(int64_t{0}))});
        }
      }
      if (expression->expressionType != common::ExpressionType::FUNCTION || expression->getNumChildren() != 2 ||
          expression->constCast<ScalarFunctionExpression>().getFunction().name != function::PatternAggFunction::name) return {};
      for (auto& child : expression->getChildren())
        if (child->expressionType != common::ExpressionType::LITERAL ||
            child->getDataType().getLogicalTypeID() != common::LogicalTypeID::STRING) return {};
      try {
        auto spec = execution::parse_pattern_agg_spec(
            expression->getChild(0)->constCast<LiteralExpression>().getValue().getValue<std::string>(),
            expression->getChild(1)->constCast<LiteralExpression>().getValue().getValue<std::string>());
        const auto aggregate = spec.kind == PatternAggKind::kCount ? "count" :
            (spec.kind == PatternAggKind::kMin && spec.absolute_difference ? differenceSignature(spec) : "");
        if (aggregate.empty()) return {};
        const auto path = signature(spec);
        if (path.empty() || recursive->rel->getTableIDs().size() != 1) return {};
        for (const auto& candidate : getCandidates()) {
          if (candidate.table != recursive->rel->getTableIDs()[0] || candidate.path != path || candidate.aggregate != aggregate) continue;
          auto value = binder.getExpressionBinder()->bindNodeOrRelPropertyExpression(*recursive->rel, candidate.property);
          value = binder.getExpressionBinder()->implicitCastIfNecessary(value, common::LogicalType::DOUBLE());
          // A partial FILL has no source group for a zero-witness pair. Use
          // its maintained presence state, not a user property's default.
          table_id_map_t<SingleLabelPropertyInfo> witnessInfo;
          witnessInfo.emplace(candidate.table, SingleLabelPropertyInfo(true, false));
          auto witness = std::make_shared<PropertyExpression>(common::LogicalType::INT64(),
              candidate.witness, recursive->rel->getUniqueName(), recursive->rel->getVariableName(),
              std::move(witnessInfo));
          if (aggregate != "count" && positiveCountGuard(recursive->relPredicate, candidate.path)) {
            ++replaced;
            recordBoundRewriteOnlineRead(candidate.index);
            ++::neug::binder::committedIndexRewrites, LOG(INFO) << "Successfully applied online weight aggregate index: " << candidate.index
                      << " property=" << candidate.property;
            VLOG(2) << "Positive pattern count proves stored minimum presence: " << candidate.index;
            return value;
          }
          auto present = binder.getExpressionBinder()->bindComparisonExpression(ExpressionType::GREATER_THAN,
              expression_vector{witness, binder.getExpressionBinder()->createLiteralExpression(common::Value(int64_t{0}))});
          auto guarded = std::make_shared<CaseExpression>(common::LogicalType::DOUBLE(),
              binder.getExpressionBinder()->createLiteralExpression(common::Value(0.0)),
              "__online_weight_" + value->getUniqueName());
          guarded->addCaseAlternative(present, value);
          ++replaced;
          recordBoundRewriteOnlineRead(candidate.index);
          ++::neug::binder::committedIndexRewrites, LOG(INFO) << "Successfully applied online weight aggregate index: " << candidate.index
                    << " property=" << candidate.property;
          return guarded;
        }
      } catch (const std::exception&) {}
      return {};
    };
    transform(recursive->bindData->weightPropertyExpr, rewrite);
    transform(recursive->relPredicate, rewrite);
  }
  return replaced;
}
}
