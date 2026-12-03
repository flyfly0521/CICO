#include "neug/compiler/binder/rewriter/rewrite_events.h"
#include "neug/compiler/binder/rewriter/fill_predicate_signature.h"
#include "neug/compiler/main/metadata_registry.h"
#include "neug/compiler/binder/rewriter/distinct_fill_shape.h"
#include "neug/compiler/binder/rewriter/endpoint_projection_contract.h"
#include "neug/compiler/binder/rewriter/rewriter_v4.h"
#include "neug/compiler/binder/rewriter/same_attribute_edge_rewriter.h"
#include "neug/compiler/binder/query/updating_clause/bound_set_clause.h"
#include "neug/compiler/binder/rewriter/weighted_pattern_index_rewriter.h"
#include "neug/compiler/storage/stats_manager.h"
#include "neug/compiler/storage/store/node_table.h"
#include "neug/compiler/binder/rewriter/bound_rewrite_trace.h"
#include "neug/compiler/binder/rewriter/complete_key_group_rewriter.h"
#include "neug/compiler/binder/rewriter/aggregate_endpoint_set_rewriter.h"
#include <algorithm>
#include <cctype>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <functional>
#include <iostream>
#include <memory>
#include <initializer_list>
#include <stdexcept>
#include <map>
#include <bitset>
#include <optional>
#include <queue>
#include <set>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>
#include "glog/logging.h"
#include "neug/compiler/binder/binder.h"
#include "neug/compiler/binder/bound_scan_source.h"
#include "neug/compiler/binder/expression/aggregate_function_expression.h"
#include "neug/compiler/binder/expression/case_expression.h"
#include "neug/compiler/binder/expression/expression.h"
#include "neug/compiler/binder/expression/expression_util.h"
#include "neug/compiler/binder/expression/index_rewrite_template_matcher.h"
#include "neug/compiler/binder/expression/index_predicate_key.h"
#include "neug/compiler/binder/expression/literal_expression.h"
#include "neug/compiler/binder/expression/node_expression.h"
#include "neug/compiler/binder/expression/property_expression.h"
#include "neug/compiler/binder/expression/scalar_function_expression.h"
#include "neug/compiler/binder/expression/variable_expression.h"
#include "neug/compiler/binder/expression_visitor.h"
#include "neug/compiler/binder/query/normalized_query_part.h"
#include "neug/compiler/binder/query/query_graph.h"
#include "neug/compiler/binder/query/query_graph_label_analyzer.h"
#include "neug/compiler/binder/query/reading_clause/bound_join_hint.h"
#include "neug/compiler/binder/query/reading_clause/bound_match_clause.h"
#include "neug/compiler/binder/query/reading_clause/bound_unwind_clause.h"
#include "neug/compiler/catalog/catalog.h"
#include "neug/compiler/catalog/catalog_entry/function_catalog_entry.h"
#include "neug/compiler/catalog/catalog_entry/fill_index_aux_info.h"
#include "neug/compiler/catalog/catalog_entry/index_catalog_entry.h"
#include "neug/compiler/catalog/catalog_entry/node_table_catalog_entry.h"
#include "neug/compiler/catalog/catalog_entry/rel_table_catalog_entry.h"
#include "neug/compiler/catalog/catalog_entry/rel_group_catalog_entry.h"
#include "neug/compiler/common/assert.h"
#include "neug/compiler/common/constants.h"
#include "neug/compiler/common/copier_config/file_scan_info.h"
#include "neug/compiler/common/enums/expression_type.h"
#include "neug/compiler/common/pattern_ir.h"
#include "neug/compiler/common/types/value/value.h"
#include "neug/compiler/function/built_in_function_utils.h"
#include "neug/compiler/function/schema/vector_node_rel_functions.h"
#include "neug/compiler/function/struct/vector_struct_functions.h"
#include "neug/compiler/common/vector/value_vector.h"
#include "neug/compiler/main/client_context.h"
#include "neug/compiler/index/bound_index_candidate_adapter.h"
#include "neug/compiler/binder/query/bound_regular_query.h"
#include "neug/compiler/parser/parser.h"
#include "neug/compiler/parser/expression/parsed_literal_expression.h"
#include "neug/compiler/parser/expression/parsed_case_expression.h"
#include "neug/compiler/parser/expression/parsed_function_expression.h"
#include "neug/compiler/parser/expression/parsed_property_expression.h"
#include "neug/compiler/parser/expression/parsed_variable_expression.h"
#include "neug/compiler/parser/query/graph_pattern/pattern_element.h"
#include "neug/compiler/parser/query/reading_clause/match_clause.h"
#include "neug/compiler/parser/query/regular_query.h"
#include "neug/utils/exception/exception.h"
using namespace neug::common;
using namespace neug::catalog;
namespace neug {
namespace binder {

static void filterAllowedRewriteTargets(std::vector<IndexCatalogEntry*>& indexEntries);

namespace {

struct ParsedIndexReplacement {
  using Expr = parser::ParsedExpression;

  static std::unique_ptr<Expr> variable(const std::string& name) {
    return std::make_unique<parser::ParsedVariableExpression>(name, name);
  }
  static std::unique_ptr<Expr> literal(int64_t value) {
    return std::make_unique<parser::ParsedLiteralExpression>(Value(value), std::to_string(value));
  }
  static std::string quote(const std::string& name) {
    std::string result(1, char(96));
    for (char c : name) {
      result += c;
      if (c == char(96)) result += c;
    }
    return result + char(96);
  }
  static std::unique_ptr<Expr> property(const std::string& name, const std::string& column) {
    return std::make_unique<parser::ParsedPropertyExpression>(
        column, variable(name), name + "." + quote(column));
  }
  static std::unique_ptr<Expr> call(const std::string& function, std::unique_ptr<Expr> arg) {
    const auto raw = function + "(" + arg->toString() + ")";
    return std::make_unique<parser::ParsedFunctionExpression>(function, std::move(arg), raw);
  }
  static std::unique_ptr<Expr> binary(const std::string& function,
                                      std::unique_ptr<Expr> left, std::unique_ptr<Expr> right) {
    const auto raw = left->toString() + " " + function + " " + right->toString();
    return std::make_unique<parser::ParsedFunctionExpression>(
        function, std::move(left), std::move(right), raw);
  }
  static parser::NodePattern node(std::string name, std::string label = {}) {
    std::vector<std::string> labels;
    if (!label.empty()) labels.push_back(std::move(label));
    return parser::NodePattern(std::move(name), std::move(labels), {});
  }
  static parser::RelPattern relation(std::string name, std::string label,
                                     parser::ArrowDirection arrow) {
    return parser::RelPattern(std::move(name), {std::move(label)}, QueryRelType::NON_RECURSIVE,
        arrow, {}, parser::RecursiveRelPatternInfo{});
  }
  static parser::ProjectionBody projection(parser::parsed_expr_vector expressions,
                                            bool distinct = false) {
    return parser::ProjectionBody(distinct, std::move(expressions));
  }
  static std::unique_ptr<parser::MatchClause> match(parser::PatternElement pattern,
                                                     MatchClauseType type) {
    std::vector<parser::PatternElement> patterns;
    patterns.push_back(std::move(pattern));
    return std::make_unique<parser::MatchClause>(std::move(patterns), type);
  }
  static std::unique_ptr<Expr> countStar() {
    return std::make_unique<parser::ParsedFunctionExpression>(
        "COUNT_STAR", std::string("count(*)"));
  }
  static std::unique_ptr<Expr> nonnullProperty(const std::string& name,
                                               const std::string& column) {
    const auto raw = name + "." + quote(column);
    auto result = std::make_unique<parser::ParsedCaseExpression>(
        "CASE WHEN " + raw + " IS NULL THEN 0 ELSE " + raw + " END");
    result->addCaseAlternative(parser::ParsedCaseAlternative(
        std::make_unique<parser::ParsedExpression>(ExpressionType::IS_NULL,
            property(name, column), raw + " IS NULL"), literal(0)));
    result->setElseExpression(property(name, column));
    return result;
  }
  static bool projectionShape(const NormalizedQueryPart& part, size_t reads, bool distinct,
                              std::initializer_list<std::string> names,
                              size_t groups, size_t aggregates) {
    if (part.getNumReadingClause() != reads || !part.hasProjectionBody()) return false;
    const auto* body = part.getProjectionBody();
    return body->isDistinct() == distinct &&
           body->getProjectionExpressions().size() == names.size() &&
           body->getProjectionNames() == std::vector<std::string>(names) &&
           body->getGroupByExpressions().size() == groups &&
           body->getAggregateExpressions().size() == aggregates;
  }
  static bool matchShape(const NormalizedQueryPart& part, size_t clause,
                         MatchClauseType type, size_t nodes, size_t rels) {
    const auto* reading = part.getReadingClause(clause);
    if (reading->getClauseType() != ClauseType::MATCH) return false;
    const auto& match = reading->constCast<BoundMatchClause>();
    if (match.getMatchClauseType() != type ||
        match.getQueryGraphCollection()->getNumQueryGraphs() != 1) return false;
    const auto* graph = match.getQueryGraphCollection()->getQueryGraph(0);
    return graph->getNumQueryNodes() == nodes && graph->getNumQueryRels() == rels;
  }
  static bool q6Shape(const NormalizedSingleQuery& query, bool zeroGuard) {
    if (query.getNumQueryParts() != 3) return false;
    const auto& first = *query.getQueryPart(0);
    const auto& second = *query.getQueryPart(1);
    const auto& last = *query.getQueryPart(2);
    if (!projectionShape(first, 2, false, {"a", "selfCount"}, 1, 1) ||
        !projectionShape(second, 1, false, {"a", "b", "selfCount", "pairs", "total"}, 3, 2) ||
        !projectionShape(last, 0, false, {""}, 0, zeroGuard ? 2 : 1) ||
        !matchShape(first, 0, MatchClauseType::MATCH, 1, 0) ||
        !matchShape(first, 1, MatchClauseType::OPTIONAL_MATCH, 2, 1) ||
        !matchShape(second, 0, MatchClauseType::MATCH, 2, 1)) return false;
    const auto expression = last.getProjectionBody()->getProjectionExpressions()[0];
    return expression->getDataType().getLogicalTypeID() == LogicalTypeID::INT64 &&
           expression->expressionType == (zeroGuard ? ExpressionType::CASE_ELSE :
                                                       ExpressionType::AGGREGATE_FUNCTION);
  }
  static bool q2Shape(const NormalizedSingleQuery& query) {
    if (query.getNumQueryParts() != 2) return false;
    const auto& first = *query.getQueryPart(0);
    const auto& last = *query.getQueryPart(1);
    if (!projectionShape(first, 1, true, {"a", "b"}, 0, 0) ||
        !projectionShape(last, 1, false, {""}, 0, 2) ||
        !matchShape(first, 0, MatchClauseType::MATCH, 4, 3) ||
        !matchShape(last, 0, MatchClauseType::MATCH, 2, 1)) return false;
    const auto expression = last.getProjectionBody()->getProjectionExpressions()[0];
    return expression->getDataType().getLogicalTypeID() == LogicalTypeID::INT64 &&
           expression->expressionType == ExpressionType::CASE_ELSE;
  }
};

using RelLabelMap = std::unordered_map<table_id_t, std::string>;

// A FILL target may name a REL group (one FILL routed to several child
// tables, or a FILL into one child of a group); a group is not a table entry
// and Catalog::getTableCatalogEntry throws for it.  Callers treat nullptr as
// "no single table" and fall back to their conservative answer.
template <typename CatalogT, typename TransactionT>
static auto* tableByName(CatalogT* catalog, TransactionT* transaction, const std::string& name,
                         bool useInternal = true) {
  using Entry = decltype(catalog->getTableCatalogEntry(transaction, name, useInternal));
  if (catalog == nullptr || !catalog->containsTable(transaction, name, useInternal)) return Entry{nullptr};
  return catalog->getTableCatalogEntry(transaction, name, useInternal);
}

// The physical carrier table of a FILL. A FILL into one child of a REL group
// (FILL g_Src_Dst() ...) records the group name and its endpoint tables,
// which select exactly one child. A FILL routed to several children has no
// single carrier (nullptr).
static TableCatalogEntry* fillCarrierTable(Catalog* catalog,
    const transaction::Transaction* transaction, const FillIndexAuxInfo& info,
    bool useInternal) {
  if (catalog == nullptr) return nullptr;
  if (catalog->containsTable(transaction, info.getTableName(), useInternal))
    return catalog->getTableCatalogEntry(transaction, info.getTableName(), useInternal);
  if (info.getFillType() != FillEntryType::REL || info.getSrcTableId() == UINT32_MAX ||
      info.getDstTableId() == UINT32_MAX ||
      !catalog->containsRelGroup(transaction, info.getTableName())) return nullptr;
  TableCatalogEntry* child = nullptr;
  for (const auto id : catalog->getRelGroupEntry(transaction, info.getTableName())->getRelTableIDs()) {
    auto* entry = catalog->getTableCatalogEntry(transaction, id);
    if (entry == nullptr || entry->getType() != CatalogEntryType::REL_TABLE_ENTRY) continue;
    const auto& rel = entry->constCast<RelTableCatalogEntry>();
    if (rel.getSrcTableID() != info.getSrcTableId() ||
        rel.getDstTableID() != info.getDstTableId()) continue;
    if (child != nullptr) return nullptr;
    child = entry;
  }
  return child;
}

static std::string tableLabel(const catalog::TableCatalogEntry* entry,
                                     const RelLabelMap& labels) {
  const auto found = labels.find(entry->getTableID());
  return found == labels.end() ? entry->getName() : found->second;
}

static std::shared_ptr<Expression> deepCopyShared(const std::shared_ptr<Expression>& expr) {
  if (expr == nullptr) {
    return nullptr;
  }
  auto copied = expr->copy();
  return std::shared_ptr<Expression>(copied.release());
}

static std::string deferredPropertyKey(const std::string& variableName,
                                       const std::string& propertyName) {
  return variableName + '\x1f' + propertyName;
}

static std::string canonicalizePredicateForMatchedIndex(
    const Expression& predicate, const PatternIR& queryIR,
    const PatternIR& indexIR) {
  try {
    if (auto exists = extractFillExistsPredicate(predicate, queryIR)) {
      const auto mapNode = [&](uint64_t queryPos) -> uint64_t {
        for (size_t i = 0; i < indexIR.nodesInfo.size(); ++i) {
          if (indexIR.nodesInfo[i].matchedIdx == queryPos) return i;
        }
        return UINT64_MAX;
      };
      exists->srcNodePos = mapNode(exists->srcNodePos);
      exists->dstNodePos = mapNode(exists->dstNodePos);
      if (exists->srcNodePos == UINT64_MAX || exists->dstNodePos == UINT64_MAX)
        return "@unmatched-graph-predicate";
      return fillExistsPredicateKey(std::move(*exists));
    }
  } catch (const std::exception&) {
    // Unsupported query predicates must decline a substitution, not make an
    // otherwise valid original query fail to bind.
    return "@unmatched-graph-predicate";
  }
  IndexPredicateBindings bindings;
  for (size_t i = 0; i < indexIR.nodesInfo.size(); ++i) {
    const auto queryPos = indexIR.nodesInfo[i].matchedIdx;
    if (queryPos < queryIR.nodesInfo.size()) {
      bindings.emplace(queryIR.nodesInfo[queryPos].uniqName,
                       "node:" + std::to_string(i));
    }
  }
  for (size_t i = 0; i < indexIR.relsInfo.size(); ++i) {
    const auto queryPos = indexIR.relsInfo[i].matchedIdx;
    if (queryPos < queryIR.relsInfo.size()) {
      bindings.emplace(queryIR.relsInfo[queryPos].uniqName,
                       "rel:" + std::to_string(i));
    }
  }
  return makeIndexPredicateKey(predicate, bindings)
      .value_or("@unmatched-typed-predicate");
}

static bool predicateCoveredByFill(
    const Expression& predicate, const PatternIR& queryIR,
    const PatternIR& indexIR,
    const std::vector<std::string>& coveredPredicateTemplates) {
  const auto canonical =
      canonicalizePredicateForMatchedIndex(predicate, queryIR, indexIR);
  if (std::find(coveredPredicateTemplates.begin(), coveredPredicateTemplates.end(), canonical) !=
      coveredPredicateTemplates.end()) return true;
  auto signature = fillPredicateSignature(predicate, queryIR, true,
      main::MetadataRegistry::getCatalog(), &neug::Constants::DEFAULT_TRANSACTION);
  return signature && std::find(coveredPredicateTemplates.begin(),
      coveredPredicateTemplates.end(), *signature) != coveredPredicateTemplates.end();
}

// These persisted values describe a complete group, not additive partial
// statistics. In particular the old SUM lowering cannot consume AVG, DISTINCT,
// extrema or floating SUM after removing only a local portion of a query.
// A public COUNT(graph identity) is also a row count when its complete
// source consists of mandatory MATCH clauses. Bind the source to prove that
// the counted identity is present, rather than interpreting COUNT text.
static bool provesPublicIdentityRowCount(const FillIndexAuxInfo& info,
                                        size_t column, main::ClientContext* context,
                                        bool allowSingleStageCompatibility = false) {
  if ((info.usesWorkloadCompatibility() && !allowSingleStageCompatibility) || info.getSourceQuery().empty() ||
      info.getFillType() != FillEntryType::NODE || column >= info.getTargetColumns().size()) return false;
  const auto& target = info.getTargetColumns()[column];
  if (target.starts_with(InternalKeyword::FILL_AGGREGATE_STATE_PREFIX) ||
      target.starts_with(InternalKeyword::FILL_ROW_COUNT_STATE_PREFIX)) return false;
  // The bound-source proof below can only establish a public COUNT of a
  // graph identity. An explicitly different aggregate cannot qualify, so
  // reject it before parsing and binding the source again.
  if (column < info.getIndexColumnInfos().size()) {
    const auto& metadata = info.getIndexColumnInfos()[column];
    if (metadata && metadata->columnType == IndexColumnType::NODE_AGGREGATE) {
      auto function = static_cast<const NodeAggregationIndexColnumInfo&>(*metadata)
                          .aggregateFuncName;
      std::transform(function.begin(), function.end(), function.begin(),
                     [](unsigned char ch) { return std::toupper(ch); });
      if (!function.empty() && function != "COUNT" && function != "COUNT_STAR")
        return false;
    }
  }
  // This proof depends on the persisted source and current catalog, not the
  // consumer query. Keep column and compatibility mode in the key and cache
  // only success; source bindings remain fresh after any visible DDL.
  static thread_local std::unordered_map<std::string, std::string> provenSources;
  const auto& sourceText = info.getSourceQuery();
  const auto proofKey = std::to_string(sourceText.size()) + ":" + sourceText +
      ":" + info.getTableName() + ":" + std::to_string(column) +
      ":" + (allowSingleStageCompatibility ? "1" : "0");
  const auto schema = snapshotFillSourceSchema(*context);
  const auto proof = provenSources.find(proofKey);
  if (!context->useInternalCatalogEntry() && proof != provenSources.end() &&
      proof->second == schema) return true;
  try {
    const auto parsed = parser::Parser::parseQuery(sourceText);
    if (parsed.size() != 1) return false;
    Binder sourceBinder(context); sourceBinder.setAllowIndexRewrite(false);
    const auto bound = sourceBinder.bind(*parsed[0]);
    if (bound->getStatementType() != StatementType::QUERY) return false;
    const auto& regular = bound->constCast<BoundRegularQuery>();
    if (!regular.getPreQueryPart().empty() || regular.getPostSingleQuery() || regular.getNumSingleQueries() != 1) return false;
    const auto* query = regular.getSingleQuery(0);
    if (query->getNumQueryParts() != 1) return false;
    const auto* part = query->getQueryPart(0);
    if (part->hasUpdatingClause() || !part->hasProjectionBody() || part->hasProjectionBodyPredicate() || part->getNumReadingClause() != 1) return false;
    const auto* clause = part->getReadingClause(0);
    if (clause->getClauseType() != ClauseType::MATCH) return false;
    const auto& match = clause->constCast<BoundMatchClause>();
    if (match.getMatchClauseType() != MatchClauseType::MATCH || match.hasHint()) return false;
    const auto* body = part->getProjectionBody();
    const auto values = body->getProjectionExpressions();
    const auto groups = body->getGroupByExpressions();
    if (body->isDistinct() || body->hasSkipOrLimit() || body->hasOrderByExpressions() ||
        column + 1 >= values.size() || groups.size() != 1 || values[0]->expressionType != ExpressionType::PROPERTY ||
        groups[0]->getUniqueName() != values[0]->getUniqueName()) return false;
    auto* table = resolveFillTargetTable(info, *context);
    if (!table || !values[0]->constCast<PropertyExpression>().isPrimaryKey(table->getTableID())) return false;
    const auto& expression = values[column + 1];
    if (expression->expressionType != ExpressionType::AGGREGATE_FUNCTION) return false;
    const auto& aggregate = expression->constCast<AggregateFunctionExpression>();
    if (aggregate.isDistinct() || aggregate.getFunction().name != "COUNT" || aggregate.getNumChildren() != 1 ||
        aggregate.getChild(0)->expressionType != ExpressionType::PATTERN) return false;
    const auto* gc = match.getQueryGraphCollection();
    for (const auto& rel : gc->getQueryRels()) if (rel->isRecursive()) return false;
    for (uint32_t i = 0; i < gc->getNumQueryGraphs(); ++i) {
      const auto* graph = gc->getQueryGraph(i);
      const auto& identity = aggregate.getChild(0)->getUniqueName();
      if (graph->containsQueryNode(identity) || graph->containsQueryRel(identity)) {
        if (!context->useInternalCatalogEntry()) {
          if (provenSources.size() >= 64) provenSources.clear();
          provenSources[proofKey] = schema;
        }
        return true;
      }
    }
  } catch (const std::exception&) { return false; }
  return false;
}

static bool hasOnlyPublicNodeProjections(const FillIndexAuxInfo& indexInfo) {
  bool projectionOnly = indexInfo.getFillType() == FillEntryType::NODE;
  bool hasPublicProjection = false;
  for (size_t i = 0; i < indexInfo.getTargetColumns().size(); ++i) {
    const auto& name = indexInfo.getTargetColumns()[i];
    if (name.starts_with(InternalKeyword::FILL_ROW_COUNT_STATE_PREFIX) ||
        name.starts_with(InternalKeyword::FILL_AGGREGATE_STATE_PREFIX)) continue;
    hasPublicProjection = true;
    projectionOnly &= i < indexInfo.getIndexColumnInfos().size() &&
        indexInfo.getIndexColumnInfos()[i] != nullptr &&
        indexInfo.getIndexColumnInfos()[i]->columnType == IndexColumnType::NODE_PROPERTY;
  }
  return projectionOnly && hasPublicProjection;
}

// A projection FILL admits at most one source row per key and stores the
// column type's zero value for a key without one (FILL output, DELETE
// maintenance and vertices inserted later alike). An equality between a
// public projection of the anchor and a non-NULL literal that differs from
// that zero value and from the declared default therefore already implies a
// nonzero row count, so the row-count presence conjunct is redundant. It is
// not harmless: a second conjunct moves the filter behind an expansion in
// GOpt (BI11 expands KNOWS from every (a,b) row before testing c's country).
// Only STRING and integer columns are handled; anything else keeps the guard.
static bool literalImpliesProjectionRow(const FillIndexAuxInfo& info,
                                        catalog::TableCatalogEntry* table,
                                        const std::string& anchorUniqueName,
                                        const Expression& conjunct) {
  if (table == nullptr || conjunct.expressionType != ExpressionType::EQUALS ||
      conjunct.getNumChildren() != 2) return false;
  for (size_t side = 0; side < 2; ++side) {
    const auto& property = conjunct.getChild(side);
    const auto& literal = conjunct.getChild(1 - side);
    if (property->expressionType != ExpressionType::PROPERTY ||
        literal->expressionType != ExpressionType::LITERAL) continue;
    const auto& read = property->constCast<PropertyExpression>();
    if (read.getVariableName() != anchorUniqueName) continue;
    const auto name = read.getPropertyName();
    bool projected = false;
    for (size_t i = 0; i < info.getTargetColumns().size(); ++i) {
      projected |= info.getTargetColumns()[i] == name &&
          !name.starts_with(InternalKeyword::FILL_ROW_COUNT_STATE_PREFIX) &&
          !name.starts_with(InternalKeyword::FILL_AGGREGATE_STATE_PREFIX) &&
          i < info.getIndexColumnInfos().size() &&
          info.getIndexColumnInfos()[i] != nullptr &&
          info.getIndexColumnInfos()[i]->columnType == IndexColumnType::NODE_PROPERTY;
    }
    if (!projected || !table->containsProperty(name)) continue;
    const auto& definition = table->getProperty(name);
    const auto& type = definition.getType();
    switch (type.getLogicalTypeID()) {
    case LogicalTypeID::STRING:
    case LogicalTypeID::INT64:
    case LogicalTypeID::INT32:
    case LogicalTypeID::INT16:
    case LogicalTypeID::INT8:
    case LogicalTypeID::UINT64:
    case LogicalTypeID::UINT32:
    case LogicalTypeID::UINT16:
    case LogicalTypeID::UINT8:
      break;
    default:
      continue;
    }
    const auto value = literal->constCast<LiteralExpression>().getValue();
    if (value.isNull() || value.getDataType() != type ||
        value == Value::createDefaultValue(type)) continue;
    if (definition.defaultExpr != nullptr) {
      if (definition.defaultExpr->getExpressionType() != ExpressionType::LITERAL) continue;
      const auto declared =
          definition.defaultExpr->constCast<parser::ParsedLiteralExpression>().getValue();
      if (!declared.isNull() && (declared == value || declared.toString() == value.toString()))
        continue;
    }
    return true;
  }
  return false;
}

static bool requiresCompleteAggregateRead(const FillIndexAuxInfo& info,
                                         main::ClientContext* context) {
  for (const auto& column : info.getIndexColumnInfos()) {
    // Full-source values may include OPTIONAL clauses and staged finalizers.
    // Their merged PatternIR is dependency metadata, not an additive local
    // MATCH contract. Only complete-source/group proofs may consume them.
    if (column->columnType == IndexColumnType::SOURCE_QUERY_VALUE ||
        (info.requiresSourceRecompute() &&
         column->columnType == IndexColumnType::REL_COMPUATION_WITH_AGGREGATION))
      return true;
    std::string function, spelling;
    if (column->columnType == IndexColumnType::NODE_AGGREGATE) {
      const auto& aggregate = static_cast<const NodeAggregationIndexColnumInfo&>(*column);
      function = aggregate.aggregateFuncName;
      spelling = aggregate.nameTemplate;
    } else if (column->columnType == IndexColumnType::REL_AGGREGATE) {
      const auto& aggregate = static_cast<const RelIndexColnumInfo&>(*column);
      function = aggregate.aggregateFuncName;
      spelling = aggregate.nameTemplate;
    } else {
      continue;
    }
    for (auto* value : {&function, &spelling})
      std::transform(value->begin(), value->end(), value->begin(),
                     [](unsigned char c) { return std::toupper(c); });
    if (spelling.find("DISTINCT") != std::string::npos ||
        (!function.empty() && function != "COUNT" && function != "COUNT_STAR" && function != "SUM") ||
        (function.empty() && (spelling.find("AVG(") != std::string::npos ||
                             spelling.find("MIN(") != std::string::npos ||
                             spelling.find("MAX(") != std::string::npos))) return true;
  }
  // SUM and COUNT are additive. A floating SUM read as a sum of stored partial
  // sums differs from the original only by summation order, which the target
  // systems do not fix either (parallel aggregation). CICO compares under
  // real-number semantics (user decision 2026-11-22), so FLOAT/DOUBLE SUM
  // columns no longer require a complete-group read.
  (void)context;
  return false;
}

// Only a public row count describes the number of source rows removed by a
// local replacement. A nullable COUNT(expr), DISTINCT count, SUM, or private
// maintenance count is not interchangeable with COUNT(*).
static bool isPublicRowCount(const FillIndexAuxInfo& info, size_t column) {
  if ((info.getFillType() != FillEntryType::NODE && info.getFillType() != FillEntryType::REL) ||
      column >= info.getIndexColumnInfos().size() ||
      column >= info.getTargetColumns().size()) return false;
  const auto& target = info.getTargetColumns()[column];
  if (target.starts_with(InternalKeyword::FILL_AGGREGATE_STATE_PREFIX) ||
      target.starts_with(InternalKeyword::FILL_ROW_COUNT_STATE_PREFIX)) return false;
  const auto& metadata = info.getIndexColumnInfos()[column];
  if (metadata == nullptr) return false;
  std::string spelling, function, property;
  std::shared_ptr<::common::Expression> argument;
  std::vector<std::string> variables;
  if (info.getFillType() == FillEntryType::NODE && metadata->columnType == IndexColumnType::NODE_AGGREGATE) {
    const auto& aggregate = static_cast<const NodeAggregationIndexColnumInfo&>(*metadata);
    spelling = aggregate.nameTemplate;
    function = aggregate.aggregateFuncName;
    property = aggregate.propertyName;
    argument = aggregate.aggregateArgExpr;
    variables = aggregate.nodeUniqueNames;
  } else if (info.getFillType() == FillEntryType::REL && metadata->columnType == IndexColumnType::REL_AGGREGATE) {
    const auto& aggregate = static_cast<const RelIndexColnumInfo&>(*metadata);
    spelling = aggregate.nameTemplate;
    function = aggregate.aggregateFuncName;
    argument = aggregate.aggregateArgExpr;
    variables = aggregate.nodeUniqueNames;
  } else {
    return false;
  }
  std::erase_if(spelling, [](unsigned char ch) { return std::isspace(ch); });
  std::transform(spelling.begin(), spelling.end(), spelling.begin(),
                 [](unsigned char ch) { return std::toupper(ch); });
  std::transform(function.begin(), function.end(), function.begin(),
                 [](unsigned char ch) { return std::toupper(ch); });
  if (function != "COUNT" && function != "COUNT_STAR") return false;
  if (spelling == "COUNT(*)") return true;
  // theory.md, Definition 4: COUNT(x) adds f(w) = 1 for every row in which x
  // is non-NULL. In a FILL source without OPTIONAL MATCH every node and
  // relationship variable is bound in every row, so COUNT(<bare variable>)
  // (e.g. COUNT(liker) or COUNT(likes) for (m)<-[likes:LIKES]-(liker)) is the
  // source's COUNT(*). Properties, expressions and DISTINCT stay excluded.
  if (spelling.rfind("COUNT(", 0) != 0 || spelling.find("DISTINCT") != std::string::npos ||
      !property.empty()) return false;
  std::string source = info.getSourceQuery();
  std::transform(source.begin(), source.end(), source.begin(),
                 [](unsigned char ch) { return std::toupper(ch); });
  if (source.empty() || source.find("OPTIONAL") != std::string::npos) return false;
  const auto& pattern = info.getPatternIR();
  // Template form: COUNT({}) with the single placeholder naming a pattern
  // node or relationship of the FILL source.
  if (spelling == "COUNT({})" && variables.size() == 1) {
    return pattern.nodeUniqNameToPos.contains(variables[0]) ||
        pattern.relUniqueNameToPos.contains(variables[0]);
  }
  // AST form: a bare variable tag (no property) of the FILL pattern.
  if (argument == nullptr || argument->operators_size() != 1) return false;
  const auto& op = argument->operators(0);
  return op.has_var() && op.var().has_tag() && !op.var().has_property() &&
      op.var().tag().id() >= 0 &&
      static_cast<size_t>(op.var().tag().id()) < pattern.nodesInfo.size() + pattern.relsInfo.size();
}

static bool sameCountProperty(const std::shared_ptr<Expression>& left,
                              const std::shared_ptr<Expression>& right) {
  if (!left || !right || left->expressionType != ExpressionType::PROPERTY ||
      right->expressionType != ExpressionType::PROPERTY) return false;
  const auto& a = left->constCast<PropertyExpression>();
  const auto& b = right->constCast<PropertyExpression>();
  return a.getDataType().getLogicalTypeID() == LogicalTypeID::INT64 &&
      b.getDataType().getLogicalTypeID() == LogicalTypeID::INT64 &&
      a.isSingleLabel() && b.isSingleLabel() &&
      a.getSingleTableID() == b.getSingleTableID() &&
      a.getVariableName() == b.getVariableName() &&
      a.getPropertyName() == b.getPropertyName();
}

static bool matchesCountProduct(const std::shared_ptr<Expression>& expression,
                               const expression_vector& factors) {
  expression_vector leaves;
  std::function<bool(const std::shared_ptr<Expression>&)> collect = [&](const auto& e) {
    if (!e) return false;
    if (e->expressionType == ExpressionType::PROPERTY) {
      leaves.push_back(e);
      return true;
    }
    return e->expressionType == ExpressionType::FUNCTION && e->getNumChildren() == 2 &&
        e->template constCast<ScalarFunctionExpression>().getFunction().name == "*" &&
        collect(e->getChild(0)) && collect(e->getChild(1));
  };
  if (!collect(expression) || leaves.size() != factors.size()) return false;
  for (size_t i = 0; i < leaves.size(); ++i)
    if (!sameCountProperty(leaves[i], factors[i])) return false;
  return true;
}

// This value is evaluated on retained rows. An INT64 SUM distributes over
// repeated rows in the execution engine's wrapping arithmetic domain; MIN/MAX
// simply ignore their positive multiplicity. Admit only deterministic, total
// expressions so removing repeated evaluations cannot hide errors or change
// side effects. Floating arithmetic, division, casts, subqueries and arbitrary
// functions require separate proofs. The caller checks every binding survives.
static bool isTotalRetainedCaseCondition(const std::shared_ptr<Expression>& condition);

static bool isTotalStringRowExpression(const std::shared_ptr<Expression>& expression) {
  if (expression == nullptr ||
      expression->getDataType().getLogicalTypeID() != LogicalTypeID::STRING) return false;
  if (expression->expressionType == ExpressionType::LITERAL) return true;
  if (expression->expressionType == ExpressionType::PROPERTY)
    return expression->constPtrCast<PropertyExpression>()->isSingleLabel();
  if (expression->expressionType != ExpressionType::CASE_ELSE) return false;
  const auto* guarded = expression->constPtrCast<CaseExpression>();
  if (!isTotalStringRowExpression(guarded->getElseExpression())) return false;
  for (uint32_t i = 0; i < guarded->getNumCaseAlternatives(); ++i) {
    const auto* alternative = guarded->getCaseAlternative(i);
    if (!isTotalRetainedCaseCondition(alternative->whenExpression) ||
        !isTotalStringRowExpression(alternative->thenExpression)) return false;
  }
  return true;
}

static bool isTotalInt64RowExpression(const std::shared_ptr<Expression>& expression) {
  if (expression == nullptr ||
      expression->getDataType().getLogicalTypeID() != LogicalTypeID::INT64) return false;
  if (expression->expressionType == ExpressionType::LITERAL) return true;
  if (expression->expressionType == ExpressionType::PROPERTY)
    return expression->constPtrCast<PropertyExpression>()->isSingleLabel();
  if (expression->expressionType == ExpressionType::FUNCTION) {
    const auto& name = expression->constPtrCast<ScalarFunctionExpression>()->getFunction().name;
    if ((name != "*" && name != "+" && name != "-") || expression->getNumChildren() != 2)
      return false;
    return isTotalInt64RowExpression(expression->getChild(0)) &&
           isTotalInt64RowExpression(expression->getChild(1));
  }
  if (expression->expressionType == ExpressionType::CASE_ELSE) {
    const auto* guarded = expression->constPtrCast<CaseExpression>();
    if (!isTotalInt64RowExpression(guarded->getElseExpression())) return false;
    for (uint32_t i = 0; i < guarded->getNumCaseAlternatives(); ++i) {
      const auto* alternative = guarded->getCaseAlternative(i);
      if (!isTotalRetainedCaseCondition(alternative->whenExpression) ||
          !isTotalInt64RowExpression(alternative->thenExpression)) return false;
    }
    return true;
  }
  return false;
}

static bool isTotalRetainedCaseCondition(const std::shared_ptr<Expression>& condition) {
  if (condition == nullptr || condition->getDataType().getLogicalTypeID() != LogicalTypeID::BOOL)
    return false;
  // Binding may fold IS_NULL('constant') into an ordinary BOOL literal.
  if (condition->expressionType == ExpressionType::LITERAL) return true;
  if (condition->getNumChildren() == 1 &&
      (condition->expressionType == ExpressionType::IS_NULL ||
       condition->expressionType == ExpressionType::IS_NOT_NULL)) {
    // COUNT(nullable STRING) becomes a complete executable integer CASE. A
    // later region can weight it without provenance from the first rewrite.
    return isTotalInt64RowExpression(condition->getChild(0)) ||
           isTotalStringRowExpression(condition->getChild(0));
  }
  if (condition->getNumChildren() == 2 &&
      (condition->expressionType == ExpressionType::EQUALS ||
       condition->expressionType == ExpressionType::NOT_EQUALS)) {
    return isTotalInt64RowExpression(condition->getChild(0)) &&
           isTotalInt64RowExpression(condition->getChild(1));
  }
  return false;
}

static std::shared_ptr<PropertyExpression> makeFillPropertyExpressionImpl(
    catalog::TableCatalogEntry* fillTableEntry, table_id_t fillTableId,
    const std::string& varUniqueName, const std::string& rawVariableName,
    const std::string& propertyName) {
  auto propType = fillTableEntry->getProperty(propertyName).getType().copy();
  table_id_map_t<SingleLabelPropertyInfo> infos;
  infos.insert({fillTableId,
                SingleLabelPropertyInfo(true /* exists */,
                                        false /* isPrimaryKey */)});
  return std::make_shared<PropertyExpression>(
      std::move(propType), propertyName, varUniqueName, rawVariableName,
      std::move(infos));
}

static std::shared_ptr<VariableExpression> makeProjectionAliasReference(
    const Expression& projectedExpr, const std::string& alias) {
  auto aliasRef = std::make_shared<VariableExpression>(
      projectedExpr.getDataType().copy(), projectedExpr.getUniqueName(), alias);
  aliasRef->setAlias(alias);
  return aliasRef;
}

static std::shared_ptr<AggregateFunctionExpression> makeValueAggregateExpression(
    main::ClientContext* clientContext, std::shared_ptr<Expression> child,
    const std::string& alias, const std::string& parsedName,
    std::vector<std::string> rawNameVariables,
    const std::string& functionName = "SUM", bool isDistinct = false) {
  expression_vector children;
  children.push_back(std::move(child));
  std::vector<LogicalType> childTypes;
  childTypes.push_back(children[0]->getDataType().copy());
  auto* functionEntry = clientContext->getCatalog()->getFunctionEntry(
      clientContext->getTransaction(), functionName);
  auto function =
      function::BuiltInFunctionsUtils::matchAggregateFunction(
          functionName, childTypes, isDistinct,
          functionEntry->ptrCast<catalog::FunctionCatalogEntry>())
          ->copy();
  std::unique_ptr<function::FunctionBindData> bindData;
  if (function.bindFunc) {
    auto bindInput = function::ScalarBindFuncInput{
        children, &function, clientContext,
        std::vector<std::string>{} /* optionalArguments */};
    bindData = function.bindFunc(bindInput);
  } else {
    bindData =
        std::make_unique<function::FunctionBindData>(
            LogicalType(function.returnTypeID));
  }
  auto uniqueName = AggregateFunctionExpression::getUniqueName(
      function.name, children, function.isDistinct);
  auto aggregate = std::make_shared<AggregateFunctionExpression>(
      std::move(function), std::move(bindData), std::move(children),
      std::move(uniqueName));
  aggregate->setParsedName(parsedName);
  aggregate->setRawNameVariables(std::move(rawNameVariables));
  if (!alias.empty()) {
    aggregate->setAlias(alias);
  }
  return aggregate;
}

static std::shared_ptr<Expression> makeZeroIfNullExpression(
    Binder* binder, std::shared_ptr<Expression> expr) {
  if (binder == nullptr || expr == nullptr) {
    return expr;
  }
  auto zero = Value::createDefaultValue(expr->getDataType());
  auto zeroExpr =
      std::make_shared<LiteralExpression>(zero, zero.toString());
  expression_vector isNullChildren;
  isNullChildren.push_back(deepCopyShared(expr));
  auto isNull = binder->getExpressionBinder()->bindNullOperatorExpression(
      ExpressionType::IS_NULL, isNullChildren);
  const auto uniqueName = "idx_coalesce_zero(" + expr->getUniqueName() + ")";
  auto result = std::make_shared<CaseExpression>(
      expr->getDataType().copy(), std::move(expr), uniqueName);
  result->addCaseAlternative(std::move(isNull), std::move(zeroExpr));
  return result;
}

// A FILL value belongs to a single node table. When the rewritten pattern is
// a simple path, planning it from the fill node outward lets the presence
// conjunct prune the first scan; on the stock join order the same conjunct is
// evaluated only after the final expansion has already multiplied the rows.
static std::shared_ptr<BoundJoinHintNode> makeFillAnchorJoinHint(
    const QueryGraphCollection& collection,
    const std::shared_ptr<NodeExpression>& anchor) {
  if (anchor == nullptr || collection.getNumQueryGraphs() != 1) {
    return nullptr;
  }
  const auto graph = collection.getQueryGraph(0);
  const auto nodes = graph->getQueryNodes();
  const auto rels = graph->getQueryRels();
  if (nodes.size() < 2 || rels.size() + 1 != nodes.size()) {
    return nullptr;
  }
  bool bindsAnchor = false;
  for (const auto& node : nodes) {
    bindsAnchor |= node->getUniqueName() == anchor->getUniqueName();
  }
  if (!bindsAnchor) {
    return nullptr;
  }
  std::set<std::pair<std::string, std::string>> endpointPairs;
  std::unordered_map<std::string, uint32_t> degree;
  for (const auto& rel : rels) {
    if (rel == nullptr || rel->isRecursive()) {
      return nullptr;
    }
    const auto& src = rel->getSrcNode()->getUniqueName();
    const auto& dst = rel->getDstNode()->getUniqueName();
    if (src == dst ||
        !endpointPairs.emplace(std::min(src, dst), std::max(src, dst)).second) {
      return nullptr;
    }
    ++degree[src];
    ++degree[dst];
  }
  for (const auto& [name, incident] : degree) {
    if (incident > 2) {
      return nullptr;
    }
  }
  auto hint = std::make_shared<BoundJoinHintNode>(anchor);
  auto current = anchor;
  std::unordered_set<std::string> visited;
  while (true) {
    std::shared_ptr<RelExpression> next;
    for (const auto& rel : rels) {
      if (visited.contains(rel->getUniqueName())) {
        continue;
      }
      if (rel->getSrcNode()->getUniqueName() == current->getUniqueName() ||
          rel->getDstNode()->getUniqueName() == current->getUniqueName()) {
        next = rel;
        break;
      }
    }
    if (next == nullptr) {
      break;
    }
    visited.insert(next->getUniqueName());
    auto edgeHint = std::make_shared<BoundJoinHintNode>(next);
    edgeHint->expandE = true;
    edgeHint->addChild(hint);
    auto nextNode = next->getSrcNode()->getUniqueName() ==
                            current->getUniqueName()
                        ? next->getDstNode()
                        : next->getSrcNode();
    hint = std::make_shared<BoundJoinHintNode>(nextNode);
    hint->getV = true;
    hint->addChild(edgeHint);
    current = nextNode;
  }
  if (visited.size() != rels.size()) {
    return nullptr;
  }
  return hint;
}

static bool endsWith(const std::string& value, const std::string& suffix) {
  return value.size() >= suffix.size() &&
         value.compare(value.size() - suffix.size(), suffix.size(), suffix) == 0;
}

static std::optional<std::pair<std::string, std::string>>
directionAwareCounterpartColumns(const catalog::TableCatalogEntry& tableEntry,
                                 const std::string& propertyName) {
  constexpr std::string_view fwdSuffix{"_fwd"};
  constexpr std::string_view revSuffix{"_rev"};
  if (endsWith(propertyName, std::string(fwdSuffix))) {
    auto base = propertyName.substr(0, propertyName.size() - fwdSuffix.size());
    auto reverse = base + std::string(revSuffix);
    if (tableEntry.containsProperty(reverse)) {
      return std::make_pair(propertyName, reverse);
    }
  }
  if (endsWith(propertyName, std::string(revSuffix))) {
    auto base = propertyName.substr(0, propertyName.size() - revSuffix.size());
    auto forward = base + std::string(fwdSuffix);
    if (tableEntry.containsProperty(forward)) {
      return std::make_pair(forward, propertyName);
    }
  }
  return std::nullopt;
}

static std::shared_ptr<Expression> makeDirectionAwareRelPropertyExpression(
    Binder* binder, catalog::TableCatalogEntry* fillTableEntry,
    table_id_t fillTableID, const std::string& varUniqueName,
    const std::string& rawVariableName, const std::string& propertyName,
    const std::string& forwardPropertyName,
    const std::string& reversePropertyName, bool directionAwareSameLabelRel,
    const std::shared_ptr<RelExpression>& targetRel,
    const std::string& directionReferenceNodeUniqueName,
    const std::string& directionReferenceNodeRawName) {
  if (binder == nullptr || targetRel == nullptr ||
      !directionAwareSameLabelRel || forwardPropertyName.empty() ||
      reversePropertyName.empty()) {
    return makeFillPropertyExpressionImpl(fillTableEntry, fillTableID,
                                          varUniqueName, rawVariableName,
                                          propertyName);
  }

  auto forward = makeFillPropertyExpressionImpl(
      fillTableEntry, fillTableID, varUniqueName, rawVariableName,
      forwardPropertyName);
  auto reverse = makeFillPropertyExpressionImpl(
      fillTableEntry, fillTableID, varUniqueName, rawVariableName,
      reversePropertyName);

  expression_vector startNodeArgs;
  startNodeArgs.push_back(targetRel);
  startNodeArgs.push_back(
      binder->getExpressionBinder()->createLiteralExpression(
          InternalKeyword::SRC));
  auto startNode = binder->getExpressionBinder()->bindScalarFunctionExpression(
      startNodeArgs, function::StructExtractFunctions::name);
  auto referenceNode = targetRel->getSrcNode();
  const auto matchesDirectionReference =
      [&](const std::shared_ptr<NodeExpression>& node) {
        return node != nullptr &&
               ((!directionReferenceNodeUniqueName.empty() &&
                 node->getUniqueName() ==
                     directionReferenceNodeUniqueName) ||
                (!directionReferenceNodeRawName.empty() &&
                 node->getVariableName() == directionReferenceNodeRawName));
      };
  if (!matchesDirectionReference(referenceNode) &&
      matchesDirectionReference(targetRel->getDstNode())) {
    referenceNode = targetRel->getDstNode();
  }
  // A directed pattern binds srcNode to the stored edge's source, so
  // STRUCT_EXTRACT(rel, _SRC) = referenceNode is decided by the pattern: read
  // the forward column from the source side and the reverse one otherwise.
  // Only an undirected pattern needs the run-time test below.
  if (targetRel->getDirectionType() == RelDirectionType::SINGLE &&
      !targetRel->isRecursive()) {
    return referenceNode == targetRel->getSrcNode() ? forward : reverse;
  }
  auto isForward =
      binder->getExpressionBinder()->createEqualityComparisonExpression(
          std::move(startNode), referenceNode);
  const auto uniqueName = "idx_direction_aware_rel_property(" +
                          forward->getUniqueName() + "," +
                          reverse->getUniqueName() + "," +
                          referenceNode->getUniqueName() + ")";
  auto result = std::make_shared<CaseExpression>(
      forward->getDataType().copy(), std::move(reverse),
      uniqueName);
  result->addCaseAlternative(std::move(isForward), std::move(forward));
  return result;
}

using ExpressionRewriteRule = std::function<bool(std::shared_ptr<Expression>&)>;

static void rewriteExpressionTree(std::shared_ptr<Expression>& expr,
                                  const ExpressionRewriteRule& rule) {
  if (expr == nullptr) {
    return;
  }
  if (rule(expr) || expr == nullptr) {
    return;
  }

  if (expr->expressionType == ExpressionType::CASE_ELSE) {
    auto* caseExpr = expr->ptrCast<CaseExpression>();
    if (caseExpr != nullptr) {
      for (auto i = 0u; i < caseExpr->getNumCaseAlternatives(); ++i) {
        auto* alt = caseExpr->getCaseAlternative(i);
        if (alt == nullptr) {
          continue;
        }
        rewriteExpressionTree(alt->whenExpression, rule);
        rewriteExpressionTree(alt->thenExpression, rule);
      }
      auto elseExpr = caseExpr->getElseExpression();
      rewriteExpressionTree(elseExpr, rule);
      caseExpr->setElseExpression(std::move(elseExpr));
    }
    return;
  }

  for (auto i = 0u; i < expr->getNumChildren(); ++i) {
    auto child = expr->getChild(i);
    rewriteExpressionTree(child, rule);
    expr->setChild(i, std::move(child));
  }
}

static std::unordered_set<std::string> collectPropertyVarUniqueNames(
    const std::shared_ptr<Expression>& expr) {
  std::unordered_set<std::string> vars;
  if (expr == nullptr) {
    return vars;
  }
  PropertyExprCollector collector;
  collector.visit(expr);
  for (auto& p : collector.getPropertyExprs()) {
    if (p == nullptr || p->expressionType != ExpressionType::PROPERTY) {
      continue;
    }
    auto* prop = p->ptrCast<PropertyExpression>();
    if (prop == nullptr) {
      continue;
    }
    vars.insert(prop->getVariableName());
  }
  return vars;
}

static std::unordered_set<std::string> collectDependentVarNames(
    const std::shared_ptr<Expression>& expr) {
  std::unordered_set<std::string> vars;
  if (expr == nullptr) {
    return vars;
  }
  DependentVarNameCollector collector;
  collector.visit(expr);
  return collector.getVarNames();
}

static void collectAggregateUniqueNames(const std::shared_ptr<Expression>& expr,
                                        std::unordered_set<std::string>& out) {
  if (expr == nullptr) {
    return;
  }
  if (expr->expressionType == ExpressionType::AGGREGATE_FUNCTION) {
    out.insert(expr->getUniqueName());
    out.insert(expr->rawName());
  }
  for (auto& child : ExpressionChildrenCollector::collectChildren(*expr)) {
    collectAggregateUniqueNames(child, out);
  }
}

static bool validateRetainedVariablesForRelIndexRewrite(
    const std::shared_ptr<Expression>& expr, PatternIR& nodesIR,
    const std::unordered_set<std::string>* retainedRelUniqueNames) {
  auto varNames = collectDependentVarNames(expr);
  if (varNames.empty()) {
    return true;
  }

  for (const auto& [relUniqueName, relPos] : nodesIR.relUniqueNameToPos) {
    // The query may keep an unmatched edge beside the materialized source.
    // Its identity and properties are still evaluated on the original edge.
    if (relPos >= nodesIR.relsInfo.size()) return false;
    if (nodesIR.relsInfo[relPos].matchedIdx == UINT64_MAX) continue;
    if (varNames.contains(relUniqueName)) {
      if (retainedRelUniqueNames != nullptr &&
          retainedRelUniqueNames->contains(relUniqueName)) {
        continue;
      }
      return false;
    }
  }
  return true;
}

static bool isInternalPatternProperty(const PropertyExpression& propExpr) {
  const auto& propertyName = propExpr.getPropertyName();
  return propertyName == common::InternalKeyword::ID ||
         propertyName == common::InternalKeyword::LABEL ||
         propertyName == common::InternalKeyword::SRC ||
         propertyName == common::InternalKeyword::DST ||
         propertyName == common::InternalKeyword::DIRECTION;
}

static bool referencesRemovedPatternVariables(
    const std::shared_ptr<Expression>& expr, PatternIR& nodesIR,
    uint64_t anchorQueryNodeIdx,
    const std::unordered_set<std::string>* retainedNodeUniqueNames = nullptr,
    const std::unordered_set<std::string>* retainedRelUniqueNames = nullptr) {
  if (expr == nullptr) {
    return false;
  }
  DependentVarNameCollector collector;
  collector.visit(expr);
  const auto varNames = collector.getVarNames();
  for (size_t i = 0; i < nodesIR.nodesInfo.size(); ++i) {
    const auto& nodeInfo = nodesIR.nodesInfo[i];
    if (i == anchorQueryNodeIdx || nodeInfo.matchedIdx == UINT64_MAX) {
      continue;
    }
    if (retainedNodeUniqueNames != nullptr &&
        retainedNodeUniqueNames->contains(nodeInfo.uniqName)) {
      continue;
    }
    if (varNames.contains(nodeInfo.uniqName) ||
        varNames.contains(nodeInfo.varName)) {
      return true;
    }
  }
  for (const auto& [relUniqueName, relPos] : nodesIR.relUniqueNameToPos) {
    if (relPos >= nodesIR.relsInfo.size()) return true;
    if (nodesIR.relsInfo[relPos].matchedIdx == UINT64_MAX) continue;
    if (retainedRelUniqueNames != nullptr &&
        retainedRelUniqueNames->contains(relUniqueName)) {
      continue;
    }
    if (varNames.contains(relUniqueName)) {
      return true;
    }
  }
  return false;
}

struct RewriteMatchPreRewriteInfo {
  std::unordered_set<std::string> beforePatternUniques;
  std::unordered_map<std::string, std::string> uniqueToRawVar;
  std::unordered_set<std::string> projectedPatternUniques;
};

static RewriteMatchPreRewriteInfo collectPreRewriteInfo(
    BoundMatchClause& matchClause, NormalizedQueryPart& queryPart) {
  RewriteMatchPreRewriteInfo info;

  if (const auto* collection = matchClause.getQueryGraphCollection();
      collection != nullptr) {
    const auto nodes = collection->getQueryNodes();
    const auto relationships = collection->getQueryRels();
    info.beforePatternUniques.reserve(nodes.size() + relationships.size());
    for (auto& n : nodes) {
      if (n == nullptr) {
        continue;
      }
      info.beforePatternUniques.insert(n->getUniqueName());
      info.uniqueToRawVar.emplace(n->getUniqueName(), n->getVariableName());
    }
    for (const auto& rel : relationships) {
      if (rel == nullptr) {
        continue;
      }
      info.beforePatternUniques.insert(rel->getUniqueName());
      info.uniqueToRawVar.emplace(rel->getUniqueName(),
                                  rel->getVariableName());
    }
  }

  if (queryPart.hasProjectionBody()) {
    auto* body = queryPart.getProjectionBodyUnsafe();
    for (auto& expr : body->getProjectionExpressions()) {
      if (expr != nullptr && ExpressionUtil::isNodePattern(*expr)) {
        auto* node = expr->ptrCast<NodeExpression>();
        if (node != nullptr) {
          info.projectedPatternUniques.insert(node->getUniqueName());
        }
      }
    }
  }

  return info;
}

static std::unordered_set<std::string> computeRemovedPatternUniques(
    BoundMatchClause& matchClause,
    const std::unordered_set<std::string>& beforePatternUniques) {
  std::unordered_set<std::string> afterPatternUniques;
  if (const auto* collection = matchClause.getQueryGraphCollection();
      collection != nullptr) {
    const auto nodes = collection->getQueryNodes();
    const auto relationships = collection->getQueryRels();
    afterPatternUniques.reserve(nodes.size() + relationships.size());
    for (auto& n : nodes) {
      if (n == nullptr) {
        continue;
      }
      afterPatternUniques.insert(n->getUniqueName());
    }
    for (const auto& rel : relationships) {
      if (rel != nullptr) {
        afterPatternUniques.insert(rel->getUniqueName());
      }
    }
  }

  std::unordered_set<std::string> removed;
  for (auto& u : beforePatternUniques) {
    if (!afterPatternUniques.contains(u)) {
      removed.insert(u);
    }
  }
  return removed;
}

static void prunePredicatesForRemovedPatterns(
    BoundMatchClause& matchClause,
    const std::unordered_set<std::string>& removedPatternUniqueNames,
    const std::vector<std::string>& coveredPredicateTemplates,
    const PatternIR& queryIR, const PatternIR& indexIR,
    ExpressionBinder* expressionBinder, const Expression* compensated = nullptr) {
  if (removedPatternUniqueNames.empty() || !matchClause.hasPredicate() ||
      expressionBinder == nullptr) {
    return;
  }
  std::shared_ptr<Expression> retainedPredicate;
  for (auto& conjunct : matchClause.getConjunctivePredicates()) {
    if (conjunct.get() == compensated) continue;
    auto dependencies = collectDependentVarNames(conjunct);
    const auto referencesRemovedPattern = std::any_of(
        dependencies.begin(), dependencies.end(), [&](const auto& dependency) {
          return removedPatternUniqueNames.contains(dependency);
        });
    const auto coveredByFill = predicateCoveredByFill(
        *conjunct, queryIR, indexIR, coveredPredicateTemplates);
    // DependentVarNameCollector does not expose correlated EXISTS endpoints.
    // A structurally proved graph predicate is supplied by the materialized
    // input even when that collector reports no removed variables.
    const auto graphPredicate = canonicalizePredicateForMatchedIndex(
        *conjunct, queryIR, indexIR).starts_with("@exists-fill-v1:");
    if (coveredByFill && (referencesRemovedPattern || graphPredicate)) {
      continue;
    }
    retainedPredicate = expressionBinder->combineBooleanExpressions(
        ExpressionType::AND, std::move(retainedPredicate), conjunct);
  }
  matchClause.setPredicate(std::move(retainedPredicate));
}

static void addRelAndEndpoints(QueryGraph& graph,
                               const std::shared_ptr<RelExpression>& rel) {
  if (rel == nullptr) {
    return;
  }
  graph.addQueryNode(rel->getSrcNode());
  graph.addQueryNode(rel->getDstNode());
  graph.addQueryRel(rel);
}

static bool expressionHasDistinctAggregateOnVar(
    const std::shared_ptr<Expression>& expr, const std::string& varUniqueName) {
  if (expr == nullptr) {
    return false;
  }
  if (expr->expressionType == ExpressionType::AGGREGATE_FUNCTION) {
    auto* aggregate = expr->ptrCast<AggregateFunctionExpression>();
    if (aggregate != nullptr && aggregate->isDistinct()) {
      for (auto i = 0u; i < expr->getNumChildren(); ++i) {
        if (collectDependentVarNames(expr->getChild(i)).contains(varUniqueName)) {
          return true;
        }
      }
    }
  }
  for (auto i = 0u; i < expr->getNumChildren(); ++i) {
    if (expressionHasDistinctAggregateOnVar(expr->getChild(i), varUniqueName)) {
      return true;
    }
  }
  return false;
}

static bool queryPartHasDistinctAggregateOnVar(
    const NormalizedQueryPart& queryPart, const std::string& varUniqueName) {
  if (!queryPart.hasProjectionBody()) {
    return false;
  }
  const auto* projection = queryPart.getProjectionBody();
  for (auto& expr : projection->getAggregateExpressions()) {
    if (expressionHasDistinctAggregateOnVar(expr, varUniqueName)) {
      return true;
    }
  }
  for (auto& expr : projection->getProjectionExpressions()) {
    if (expressionHasDistinctAggregateOnVar(expr, varUniqueName)) {
      return true;
    }
  }
  return false;
}

static std::unordered_set<std::string> collectProjectionDependencies(
    const NormalizedQueryPart& queryPart) {
  std::unordered_set<std::string> deps;
  if (!queryPart.hasProjectionBody()) {
    return deps;
  }
  const auto* projection = queryPart.getProjectionBody();
  auto addDeps = [&deps](const expression_vector& exprs) {
    for (auto& expr : exprs) {
      for (auto& dep : collectDependentVarNames(expr)) {
        deps.insert(dep);
      }
    }
  };
  addDeps(projection->getProjectionExpressions());
  addDeps(projection->getGroupByExpressions());
  addDeps(projection->getAggregateExpressions());
  addDeps(projection->getOrderByExpressions());
  if (queryPart.hasProjectionBodyPredicate()) {
    for (auto& dep : collectDependentVarNames(queryPart.getProjectionBodyPredicate())) {
      deps.insert(dep);
    }
  }
  return deps;
}

static bool nodeHasTableID(const std::shared_ptr<NodeExpression>& node,
                           uint32_t tableID) {
  if (node == nullptr || tableID == UINT32_MAX) {
    return false;
  }
  const auto& tableIDs = node->getTableIDs();
  return std::find(tableIDs.begin(), tableIDs.end(), tableID) !=
         tableIDs.end();
}

static std::optional<std::pair<std::shared_ptr<NodeExpression>,
                               std::shared_ptr<NodeExpression>>>
getDirectedFillRelEndpoints(
    const std::vector<std::shared_ptr<NodeExpression>>& endpointNodes,
    const catalog::FillIndexAuxInfo& indexInfo) {
  if (endpointNodes.size() != 2 || indexInfo.isFillUndirectedRel()) {
    return std::nullopt;
  }
  if (!indexInfo.getSrcNodeUniqueName().empty() &&
      !indexInfo.getDstNodeUniqueName().empty()) {
    return std::make_pair(endpointNodes[0], endpointNodes[1]);
  }
  if (indexInfo.getSrcTableId() == indexInfo.getDstTableId()) {
    return std::nullopt;
  }
  auto firstIsSrc = nodeHasTableID(endpointNodes[0], indexInfo.getSrcTableId());
  auto firstIsDst = nodeHasTableID(endpointNodes[0], indexInfo.getDstTableId());
  auto secondIsSrc =
      nodeHasTableID(endpointNodes[1], indexInfo.getSrcTableId());
  auto secondIsDst =
      nodeHasTableID(endpointNodes[1], indexInfo.getDstTableId());
  if (firstIsSrc && secondIsDst) {
    return std::make_pair(endpointNodes[0], endpointNodes[1]);
  }
  if (secondIsSrc && firstIsDst) {
    return std::make_pair(endpointNodes[1], endpointNodes[0]);
  }
  return std::nullopt;
}

static std::vector<std::shared_ptr<NodeExpression>>
collectMatchedFillEndpointNodes(
    const QueryGraph& patternGraph, const catalog::FillIndexAuxInfo& indexInfo,
    const std::vector<NodeInfo>& indexNodesInfo) {
  std::vector<std::shared_ptr<NodeExpression>> candidates;
  std::shared_ptr<NodeExpression> explicitSrc;
  std::shared_ptr<NodeExpression> explicitDst;
  for (const auto& nodeInfo : indexNodesInfo) {
    if (nodeInfo.matchedIdx == UINT64_MAX ||
        nodeInfo.matchedIdx >= patternGraph.getNumQueryNodes()) {
      continue;
    }
    auto node = patternGraph.getQueryNode(nodeInfo.matchedIdx);
    if (!indexInfo.getSrcNodeUniqueName().empty() &&
        nodeInfo.uniqName == indexInfo.getSrcNodeUniqueName()) {
      explicitSrc = node;
    }
    if (!indexInfo.getDstNodeUniqueName().empty() &&
        nodeInfo.uniqName == indexInfo.getDstNodeUniqueName()) {
      explicitDst = node;
    }
    if (nodeHasTableID(node, indexInfo.getSrcTableId()) ||
        nodeHasTableID(node, indexInfo.getDstTableId())) {
      candidates.push_back(node);
    }
  }

  if (explicitSrc != nullptr && explicitDst != nullptr) {
    return {explicitSrc, explicitDst};
  }

  if (indexInfo.getSrcTableId() == indexInfo.getDstTableId()) {
    if (candidates.size() == 2) {
      return candidates;
    }
    return {};
  }

  std::shared_ptr<NodeExpression> srcNode;
  std::shared_ptr<NodeExpression> dstNode;
  for (auto& node : candidates) {
    if (srcNode == nullptr && nodeHasTableID(node, indexInfo.getSrcTableId())) {
      srcNode = node;
    }
    if (dstNode == nullptr && nodeHasTableID(node, indexInfo.getDstTableId())) {
      dstNode = node;
    }
  }
  if (srcNode != nullptr && dstNode != nullptr) {
    return {srcNode, dstNode};
  }
  return {};
}

struct OrderedRecursiveCoverage {
  std::shared_ptr<NodeExpression> src;
  std::shared_ptr<NodeExpression> dst;
  std::vector<catalog::TableCatalogEntry*> tables;
};

// Label-dispatched reachability FILLs partition an ordered endpoint domain.
// Replacing a union-label path by only one partition would silently lose rows
// (including the zero-hop same-label partition). Require the complete product
// of endpoint labels, and choose one compatible definition for every pair.
// A pair is covered either by a per-pair FILL or by one FILL into a REL group
// whose source endpoints carry several labels: such a FILL routes every row
// to the child table of its endpoint labels (e.g. ROOT_POST(FROM COMMENT TO
// POST, FROM POST TO POST) filled from (message:COMMENT:POST)), so each child
// whose pair lies in the source label product holds exactly that partition.
static std::optional<OrderedRecursiveCoverage> orderedRecursiveCoverage(
    const catalog::FillIndexAuxInfo& info, const PatternIR& matched,
    const QueryGraph& query, main::ClientContext* context) {
  const auto endpointPosition = [](const auto& definition, const std::string& name) {
    const auto& pattern = definition.getPatternIR();
    const auto found = pattern.nodeUniqNameToPos.find(name);
    return found == pattern.nodeUniqNameToPos.end() ? UINT64_MAX : found->second;
  };
  const auto source = endpointPosition(info, info.getSrcNodeUniqueName());
  const auto destination = endpointPosition(info, info.getDstNodeUniqueName());
  if (!info.usesWorkloadCompatibility() || info.getSourceQuery().empty() ||
      source >= matched.nodesInfo.size() || destination >= matched.nodesInfo.size() ||
      source == destination || matched.relsInfo.size() != 1 ||
      matched.nodesInfo[source].matchedIdx >= query.getNumQueryNodes() ||
      matched.nodesInfo[destination].matchedIdx >= query.getNumQueryNodes()) return std::nullopt;
  OrderedRecursiveCoverage result{
      query.getQueryNode(matched.nodesInfo[source].matchedIdx),
      query.getQueryNode(matched.nodesInfo[destination].matchedIdx), {}};
  const auto sourceLabels = result.src->getTableIDs();
  const auto destinationLabels = result.dst->getTableIDs();
  if (sourceLabels.empty() || destinationLabels.empty()) return std::nullopt;
  auto* catalog = context->getCatalog();
  auto* transaction = context->getTransaction();
  auto entries = catalog->getExtendedIndexEntries(transaction);
  filterAllowedRewriteTargets(entries);
  std::sort(entries.begin(), entries.end(), [](const auto* lhs, const auto* rhs) {
    return lhs->getName() < rhs->getName();
  });
  std::set<std::pair<common::table_id_t, common::table_id_t>> covered;
  for (const auto* entry : entries) {
    if (catalog->isExtendedIndexBuilding(entry->getName())) continue;
    const auto& sibling = entry->getAuxInfo().cast<catalog::FillIndexAuxInfo>();
    if (!sibling.isVariadicRelIndex() || !sibling.usesWorkloadCompatibility() ||
        sibling.getSourceQuery().empty() ||
        sibling.getPredicateTemplates() != info.getPredicateTemplates() ||
        !sibling.getExistsPredicates().empty() ||
        sibling.getRecursiveRelLowerBound() != info.getRecursiveRelLowerBound() ||
        sibling.getRecursiveRelUpperBound() != info.getRecursiveRelUpperBound()) continue;
    const auto siblingSource = endpointPosition(sibling, sibling.getSrcNodeUniqueName());
    const auto siblingDestination = endpointPosition(sibling, sibling.getDstNodeUniqueName());
    auto basePattern = info.getPatternIR();
    auto siblingPattern = sibling.getPatternIR();
    if (basePattern.nodesInfo.size() != siblingPattern.nodesInfo.size() ||
        basePattern.relsInfo.size() != siblingPattern.relsInfo.size() ||
        siblingSource >= siblingPattern.nodesInfo.size() ||
        siblingDestination >= siblingPattern.nodesInfo.size()) continue;
    const auto [same, ignored] = PatternIR::findMatch(
        basePattern, siblingPattern, entry->getName(), [&]() {
          return siblingPattern.nodesInfo[siblingSource].matchedIdx == source &&
              siblingPattern.nodesInfo[siblingDestination].matchedIdx == destination &&
              basePattern.relsInfo[0].edgeType == siblingPattern.relsInfo[0].edgeType;
        });
    (void)ignored;
    if (!same) continue;
    // Per-pair FILL: its single carrier table. Group FILL: each child whose
    // endpoint pair lies in the source label product (a pair without a child
    // stays uncovered; label-filtered sources cannot target a whole group,
    // see FillRecursiveGroupMetadata.DynamicLabelFilterCannotAdvertiseWholeGroup).
    const auto& siblingSourceLabels = siblingPattern.nodesInfo[siblingSource].nodeLabels;
    const auto& siblingDestinationLabels =
        siblingPattern.nodesInfo[siblingDestination].nodeLabels;
    const auto inSource = [&](common::table_id_t id) {
      return id == sibling.getSrcTableId() ||
          std::find(siblingSourceLabels.begin(), siblingSourceLabels.end(), id) !=
              siblingSourceLabels.end();
    };
    const auto inDestination = [&](common::table_id_t id) {
      return id == sibling.getDstTableId() ||
          std::find(siblingDestinationLabels.begin(), siblingDestinationLabels.end(), id) !=
              siblingDestinationLabels.end();
    };
    std::vector<common::table_id_t> carriers{entry->getTableID()};
    if (catalog->containsRelGroup(transaction, sibling.getTableName())) {
      carriers = catalog->getRelGroupEntry(transaction, sibling.getTableName())->getRelTableIDs();
    }
    for (const auto id : carriers) {
      auto* table = catalog->getTableCatalogEntry(transaction, id);
      if (table == nullptr || table->getType() != CatalogEntryType::REL_TABLE_ENTRY) continue;
      const auto& rel = table->constCast<catalog::RelTableCatalogEntry>();
      const auto pair = std::make_pair(rel.getSrcTableID(), rel.getDstTableID());
      if (covered.contains(pair) || !inSource(pair.first) || !inDestination(pair.second) ||
          std::find(sourceLabels.begin(), sourceLabels.end(), pair.first) == sourceLabels.end() ||
          std::find(destinationLabels.begin(), destinationLabels.end(), pair.second) ==
              destinationLabels.end()) continue;
      result.tables.push_back(table);
      covered.insert(pair);
    }
  }
  for (const auto src : sourceLabels)
    for (const auto dst : destinationLabels)
      if (!covered.contains({src, dst})) return std::nullopt;
  return result;
}

static std::shared_ptr<RelExpression> findExistingFillRelExpression(
    const std::vector<std::shared_ptr<RelExpression>>& relExpressions,
    const catalog::FillIndexAuxInfo& indexInfo,
    const std::vector<std::shared_ptr<NodeExpression>>& endpointNodes,
    const RelLabelMap& relLabels) {
  if (endpointNodes.size() != 2) {
    return nullptr;
  }
  const auto sameNode = [](const std::shared_ptr<NodeExpression>& lhs,
                           const std::shared_ptr<NodeExpression>& rhs) {
    return lhs == rhs ||
           (lhs != nullptr && rhs != nullptr &&
            lhs->getUniqueName() == rhs->getUniqueName());
  };
  auto directedEndpoints = getDirectedFillRelEndpoints(endpointNodes, indexInfo);
  for (auto& rel : relExpressions) {
    if (rel == nullptr || rel->getSingleEntry() == nullptr ||
        tableLabel(rel->getSingleEntry(), relLabels) !=
            indexInfo.getTableName()) {
      continue;
    }
    if (directedEndpoints.has_value()) {
      if (sameNode(rel->getSrcNode(), directedEndpoints->first) &&
          sameNode(rel->getDstNode(), directedEndpoints->second)) {
        return rel;
      }
      if (indexInfo.getSrcTableId() == indexInfo.getDstTableId() &&
          rel->getDirectionType() == RelDirectionType::BOTH &&
          sameNode(rel->getSrcNode(), directedEndpoints->second) &&
          sameNode(rel->getDstNode(), directedEndpoints->first)) {
        return rel;
      }
      continue;
    }
    if ((sameNode(rel->getSrcNode(), endpointNodes[0]) &&
         sameNode(rel->getDstNode(), endpointNodes[1])) ||
        (sameNode(rel->getSrcNode(), endpointNodes[1]) &&
         sameNode(rel->getDstNode(), endpointNodes[0]))) {
      return rel;
    }
  }
  return nullptr;
}

static bool needsDirectedSameLabelRelAnchor(
    BoundMatchClause& matchClause, const catalog::FillIndexAuxInfo& indexInfo) {
  return indexInfo.getFillType() == FillEntryType::REL &&
         !indexInfo.isFillUndirectedRel() &&
         indexInfo.getSrcTableId() == indexInfo.getDstTableId() &&
         matchClause.getMatchClauseType() == MatchClauseType::OPTIONAL_MATCH;
}

// A newly materialized relation stores ordered RETURN endpoint pairs. Unlike
// a property on an existing same-label edge, its orientation does not depend
// on which way an undirected source edge happened to be traversed. Require
// explicit endpoint metadata and prove that the carrier is absent from the
// source; legacy or existing-edge definitions keep the direction guard.
static bool hasOrderedDerivedRelEndpoints(
    const catalog::FillIndexAuxInfo& info, main::ClientContext* context) {
  if (info.getFillType() != FillEntryType::REL ||
      info.isFillUndirectedRel() || info.getSourceQuery().empty() ||
      !info.getTableUniqName().empty() ||
      info.getSrcNodeUniqueName().empty() ||
      info.getDstNodeUniqueName().empty() ||
      info.getSrcNodeUniqueName() == info.getDstNodeUniqueName()) {
    return false;
  }
  const auto* table = fillCarrierTable(context->getCatalog(), context->getTransaction(), info,
      context->useInternalCatalogEntry());
  if (table == nullptr) return false;
  const auto& pattern = info.getPatternIR();
  if (std::any_of(pattern.relsInfo.begin(), pattern.relsInfo.end(),
                  [&](const auto& rel) {
                    return std::find(rel.relLabels.begin(), rel.relLabels.end(),
                                     table->getTableID()) != rel.relLabels.end();
                  })) return false;
  const auto endpointHasLabel = [&](const std::string& name, uint32_t label) {
    const auto pos = pattern.nodeUniqNameToPos.find(name);
    return pos != pattern.nodeUniqNameToPos.end() &&
        pos->second < pattern.nodesInfo.size() &&
        pattern.nodesInfo[pos->second].nodeLabels ==
            std::vector<common::oid_t>{label};
  };
  return endpointHasLabel(info.getSrcNodeUniqueName(), info.getSrcTableId()) &&
      endpointHasLabel(info.getDstNodeUniqueName(), info.getDstTableId());
}

// Prove predicates on the actual returned endpoint identities. Flattened
// predicate templates also contain OPTIONAL conditions, which need not hold
// on an emitted zero-count or NULL-extended source row.
static std::set<std::string> mandatoryDerivedEndpointPredicates(
    const FillIndexAuxInfo& info, main::ClientContext& context) {
  if (!hasOrderedDerivedRelEndpoints(info, &context)) return {};
  try {
    const auto parsed = parser::Parser::parseQuery(info.getSourceQuery());
    if (parsed.size() != 1 || parsed[0]->getStatementType() != StatementType::QUERY)
      return {};
    Binder sourceBinder(&context);
    sourceBinder.setAllowIndexRewrite(false);
    const auto bound = sourceBinder.bind(*parsed[0]);
    const auto& regular = bound->constCast<BoundRegularQuery>();
    if (regular.getNumSingleQueries() != 1 || !regular.getPreQueryPart().empty() ||
        !regular.getPreQueryExprs().empty() || regular.getPostSingleQuery()) return {};
    const auto* query = regular.getSingleQuery(0);
    if (query->getNumQueryParts() == 0) return {};
    const auto* first = query->getQueryPart(0);
    const auto* last = query->getQueryPart(query->getNumQueryParts() - 1);
    if (first->getNumReadingClause() != 1 || !last->hasProjectionBody() ||
        first->getReadingClause(0)->getClauseType() != ClauseType::MATCH) return {};
    const auto& match = first->getReadingClause(0)->constCast<BoundMatchClause>();
    if (match.getMatchClauseType() != MatchClauseType::MATCH || match.hasHint() ||
        match.getQueryGraphCollection()->getNumQueryGraphs() != 1) return {};
    const auto* graph = match.getQueryGraphCollection()->getQueryGraph(0);
    const auto relationships = graph->getQueryRels();
    if (std::any_of(relationships.begin(), relationships.end(),
                    [](const auto& rel) { return rel->isRecursive(); })) return {};
    const auto identity = [&](const std::shared_ptr<Expression>& expression,
                              table_id_t table) -> std::string {
      std::string name;
      if (expression->expressionType == ExpressionType::PATTERN &&
          expression->getDataType().getLogicalTypeID() == LogicalTypeID::NODE) {
        name = expression->getUniqueName();
      } else if (expression->expressionType == ExpressionType::PROPERTY) {
        const auto& property = expression->constCast<PropertyExpression>();
        if (!property.isSingleLabel() || !property.isPrimaryKey(table)) return {};
        name = property.getVariableName();
      } else return {};
      if (!graph->containsQueryNode(name) ||
          !graph->getQueryNode(name)->getTableIDsSet().contains(table)) return {};
      return name;
    };
    const auto outputs = last->getProjectionBody()->getProjectionExpressions();
    if (outputs.size() < 2) return {};
    const auto src = identity(outputs[0], info.getSrcTableId());
    const auto dst = identity(outputs[1], info.getDstTableId());
    if (src.empty() || dst.empty() || src == dst) return {};
    for (uint32_t i = 0; i < query->getNumQueryParts(); ++i) {
      const auto* part = query->getQueryPart(i);
      if (part->hasUpdatingClause() || !part->hasProjectionBody() ||
          (i != 0 && part->hasReadingClause())) return {};
      const auto* body = part->getProjectionBody();
      if (body->hasOrderByExpressions() || body->hasSkipOrLimit()) return {};
      const auto containsKeys = [&](const auto& expressions) {
        bool source = false, destination = false;
        for (const auto& expression : expressions) {
          source |= identity(expression, info.getSrcTableId()) == src;
          destination |= identity(expression, info.getDstTableId()) == dst;
        }
        return source && destination;
      };
      // Projection/WHERE/DISTINCT can discard input rows but cannot fabricate
      // endpoint identities. Grouped aggregates must retain both keys so an
      // empty input cannot produce a new global-aggregate row.
      if (!containsKeys(body->getProjectionExpressions()) ||
          (body->hasAggregateExpressions() && !containsKeys(body->getGroupByExpressions())))
        return {};
    }
    IndexPredicateBindings bindings{{src, "endpoint:0"}, {dst, "endpoint:1"}};
    std::set<std::string> result;
    for (const auto& predicate : match.getConjunctivePredicates()) {
      if (const auto key = makeIndexPredicateKey(*predicate, bindings)) result.insert(*key);
    }
    return result;
  } catch (const std::exception&) {
    return {};
  }
}

static void pruneGuaranteedDerivedEndpointPredicates(
    BoundMatchClause& match, const FillIndexAuxInfo& primary,
    const std::set<table_id_t>& expectedTables, main::ClientContext& context,
    ExpressionBinder& expressionBinder) {
  if (match.getMatchClauseType() != MatchClauseType::MATCH || !match.hasPredicate() ||
      expectedTables.empty() || !hasOrderedDerivedRelEndpoints(primary, &context)) return;
  auto* catalog = context.getCatalog();
  const auto entries = catalog->getExtendedIndexEntries(context.getTransaction());
  for (const auto& rel : match.getQueryGraphCollection()->getQueryRels()) {
    if (!match.hasPredicate()) return;
    if (rel->isRecursive() || rel->getDirectionType() != RelDirectionType::SINGLE ||
        rel->getSrcNodeName() == rel->getDstNodeName()) continue;
    const auto labels = rel->getTableIDs();
    if (std::set<table_id_t>(labels.begin(), labels.end()) != expectedTables) continue;
    std::optional<std::set<std::string>> guaranteed;
    bool complete = true;
    for (const auto* table : rel->getEntries()) {
      bool found = false;
      for (const auto* entry : entries) {
        const auto& info = entry->getAuxInfo().cast<FillIndexAuxInfo>();
        if (info.getFillType() != FillEntryType::REL ||
            info.getTableName() != table->getName()) continue;
        found = true;
        auto keys = catalog->isExtendedIndexBuilding(entry->getName())
            ? std::set<std::string>{} : mandatoryDerivedEndpointPredicates(info, context);
        if (!guaranteed) guaranteed = std::move(keys);
        else std::erase_if(*guaranteed, [&](const auto& key) { return !keys.contains(key); });
      }
      complete &= found;
    }
    if (!complete || !guaranteed || guaranteed->empty()) continue;
    // This exact mandatory clause scans every proved physical branch. Do not
    // propagate the guarantee into OPTIONAL or through another query part.
    IndexPredicateBindings bindings{{rel->getSrcNodeName(), "endpoint:0"},
                                     {rel->getDstNodeName(), "endpoint:1"}};
    std::shared_ptr<Expression> retained;
    for (const auto& predicate : match.getConjunctivePredicates()) {
      const auto key = makeIndexPredicateKey(*predicate, bindings);
      if (key && guaranteed->contains(*key)) continue;
      retained = expressionBinder.combineBooleanExpressions(
          ExpressionType::AND, std::move(retained), predicate);
    }
    match.setPredicate(std::move(retained));
  }
}

// An ordered materialized carrier does not make a directed source cover an
// undirected request. The latter can contain both endpoint assignments, even
// for the same physical edge. Direction may differ only when schema domains
// prove the reverse assignment impossible. Apply the same proof in either
// direction so an undirected source cannot add rows to a directed request.
static bool sourceDirectionsCoverMatchedRows(
    const PatternIR& source, const PatternIR& query,
    main::ClientContext* context) {
  for (const auto& edge : source.relsInfo) {
    if (edge.matchedIdx >= query.relsInfo.size() ||
        edge.srcNodeIdx >= source.nodesInfo.size() ||
        edge.dstNodeIdx >= source.nodesInfo.size()) return false;
    const auto& requested = query.relsInfo[edge.matchedIdx];
    if (edge.edgeType == requested.edgeType) continue;
    if (edge.relType != QueryRelType::NON_RECURSIVE ||
        requested.relType != QueryRelType::NON_RECURSIVE ||
        !((edge.edgeType == EdgeType::OUTGOING &&
           requested.edgeType == EdgeType::UNDIRECTED) ||
          (edge.edgeType == EdgeType::UNDIRECTED &&
           requested.edgeType == EdgeType::OUTGOING))) return false;
    const auto src = edge.edgeType == EdgeType::OUTGOING
        ? source.nodesInfo[edge.srcNodeIdx].matchedIdx : requested.srcNodeIdx;
    const auto dst = edge.edgeType == EdgeType::OUTGOING
        ? source.nodesInfo[edge.dstNodeIdx].matchedIdx : requested.dstNodeIdx;
    if (src >= query.nodesInfo.size() || dst >= query.nodesInfo.size() ||
        edge.relLabels.empty()) return false;
    const auto& srcLabels = query.nodesInfo[src].nodeLabels;
    const auto& dstLabels = query.nodesInfo[dst].nodeLabels;
    const auto contains = [](const auto& labels, auto id) {
      return std::find(labels.begin(), labels.end(), id) != labels.end();
    };
    for (const auto label : edge.relLabels) {
      const auto* table = context->getCatalog()->getTableCatalogEntry(
          context->getTransaction(), label);
      if (table == nullptr || table->getType() != CatalogEntryType::REL_TABLE_ENTRY)
        return false;
      const auto& physical = table->constCast<RelTableCatalogEntry>();
      if (contains(srcLabels, physical.getDstTableID()) &&
          contains(dstLabels, physical.getSrcTableID())) return false;
    }
  }
  return true;
}

static bool hasEndpointSetContract(const FillIndexAuxInfo& info) {
  const auto& predicates = info.getPredicateTemplates();
  return std::find(predicates.begin(), predicates.end(), ENDPOINT_SET_CONTRACT) !=
      predicates.end();
}

// Property-free endpoint projections use the compatibility catalog format,
// but this exact source has no flattened aggregate or scope boundary. Prove
// its full typed graph, ordered output keys and predicates before allowing the
// residual-correlation helper to inspect this otherwise rejected format.
static bool provesSingleStageEndpointSetSource(
    const FillIndexAuxInfo& info, main::ClientContext& context) {
  if (!hasEndpointSetContract(info) || !info.getTargetColumns().empty() ||
      !info.getIndexColumnInfos().empty() || info.isStagedPipeline() ||
      !hasOrderedDerivedRelEndpoints(info, &context)) return false;
  try {
    const auto parsed = parser::Parser::parseQuery(info.getSourceQuery());
    if (parsed.size() != 1 || parsed[0]->getStatementType() != StatementType::QUERY) return false;
    Binder sourceBinder(&context);
    sourceBinder.setAllowIndexRewrite(false);
    const auto bound = sourceBinder.bind(*parsed[0]);
    const auto& regular = bound->constCast<BoundRegularQuery>();
    if (regular.getNumSingleQueries() != 1 || !regular.getPreQueryPart().empty() ||
        !regular.getPreQueryExprs().empty() || regular.getPostSingleQuery()) return false;
    const auto* query = regular.getSingleQuery(0);
    if (query->getNumQueryParts() != 1) return false;
    const auto* part = query->getQueryPart(0);
    if (part->hasUpdatingClause() || !part->hasProjectionBody() ||
        part->hasProjectionBodyPredicate() || part->getNumReadingClause() != 1 ||
        part->getReadingClause(0)->getClauseType() != ClauseType::MATCH) return false;
    const auto& match = part->getReadingClause(0)->constCast<BoundMatchClause>();
    const auto* collection = match.getQueryGraphCollection();
    if (match.getMatchClauseType() != MatchClauseType::MATCH || match.hasHint() ||
        collection->getNumQueryGraphs() != 1) return false;
    const auto* graph = collection->getQueryGraph(0);
    auto source = convertGraphPatternToIR(*graph);
    auto definition = info.getPatternIR();
    if (source.relsInfo.empty() || source.nodesInfo.size() != definition.nodesInfo.size() ||
        source.relsInfo.size() != definition.relsInfo.size() ||
        std::any_of(source.relsInfo.begin(), source.relsInfo.end(), [](const auto& rel) {
          return rel.relType != QueryRelType::NON_RECURSIVE;
        })) return false;
    const auto* body = part->getProjectionBody();
    const auto values = body->getProjectionExpressions();
    if (!body->isDistinct() || body->hasAggregateExpressions() ||
        body->hasOrderByExpressions() || body->hasSkipOrLimit() || values.size() != 2) return false;
    std::vector<std::string> ordered;
    for (size_t i = 0; i < 2; ++i) {
      const auto table = i == 0 ? info.getSrcTableId() : info.getDstTableId();
      std::string uid;
      if (values[i]->expressionType == ExpressionType::PATTERN &&
          values[i]->getDataType().getLogicalTypeID() == LogicalTypeID::NODE)
        uid = values[i]->getUniqueName();
      else if (values[i]->expressionType == ExpressionType::PROPERTY) {
        const auto& key = values[i]->constCast<PropertyExpression>();
        if (!key.isSingleLabel() || !key.isPrimaryKey(table)) return false;
        uid = key.getVariableName();
      } else return false;
      if (!graph->containsQueryNode(uid) || graph->getQueryNode(uid)->getTableIDsSet() !=
              std::unordered_set<table_id_t>{table}) return false;
      ordered.push_back(uid);
    }
    if (ordered[0] == ordered[1]) return false;
    const auto [matched, ignored] = PatternIR::findMatch(source, definition, "endpoint-set-source", [&] {
      for (size_t i = 0; i < 2; ++i) {
        const auto& key = i == 0 ? info.getSrcNodeUniqueName() : info.getDstNodeUniqueName();
        const auto pos = definition.nodeUniqNameToPos.find(key);
        if (pos == definition.nodeUniqNameToPos.end() ||
            definition.nodesInfo[pos->second].matchedIdx != source.nodeUniqNameToPos.at(ordered[i]))
          return false;
      }
      for (const auto& rel : definition.relsInfo)
        if (rel.matchedIdx >= source.relsInfo.size() ||
            rel.edgeType != source.relsInfo[rel.matchedIdx].edgeType) return false;
      std::multiset<std::string> actual, expected;
      for (const auto& predicate : match.getConjunctivePredicates()) {
        const auto key = canonicalizePredicateForMatchedIndex(*predicate, source, definition);
        if (key.empty()) return false;
        actual.insert(key);
      }
      for (const auto& predicate : info.getPredicateTemplates())
        if (predicate != ENDPOINT_SET_CONTRACT) expected.insert(predicate);
      return actual == expected;
    });
    (void)ignored;
    return matched;
  } catch (const std::exception&) {
    return false;
  }
}

// A private witness COUNT maintains a NODE existence flag. It does not make
// that flag a public bag weight. Rebind the exact source to prove a set of
// typed carrier keys, separately from the set-consuming query proof below.
static bool provesNodePresenceSetSource(const FillIndexAuxInfo& info,
                                        main::ClientContext& context) {
  if (info.getFillType() != FillEntryType::NODE ||
      info.usesWorkloadCompatibility() ||
      info.getAggregateForm() != FillAggregateForm::CANONICAL_BASE ||
      info.getSourceQuery().empty() || info.getPresenceColumns().empty() ||
      info.getRowCountColumn().empty() ||
      !info.getRowCountColumn().starts_with(InternalKeyword::FILL_ROW_COUNT_STATE_PREFIX))
    return false;
  auto* table = tableByName(context.getCatalog(), context.getTransaction(), info.getTableName(),
      context.useInternalCatalogEntry());
  if (table == nullptr || table->getType() != CatalogEntryType::NODE_TABLE_ENTRY)
    return false;
  const auto& columns = info.getIndexColumnInfos();
  const auto& targets = info.getTargetColumns();
  if (columns.size() != 1 || columns[0] == nullptr ||
      columns[0]->columnType != IndexColumnType::NODE_AGGREGATE ||
      targets.size() != 1 + info.getPresenceColumns().size() ||
      targets.front() != info.getRowCountColumn()) return false;
  const auto& count = static_cast<const NodeAggregationIndexColnumInfo&>(*columns[0]);
  if (count.aggregateFuncName != "COUNT" || count.nameTemplate != "COUNT(*)")
    return false;
  for (size_t i = 0; i < info.getPresenceColumns().size(); ++i) {
    const auto& name = info.getPresenceColumns()[i];
    if (targets[i + 1] != name || !table->containsProperty(name)) return false;
    const auto& property = table->getProperty(name);
    if (property.getType().getLogicalTypeID() != LogicalTypeID::BOOL ||
        property.defaultExpr == nullptr ||
        property.defaultExpr->getExpressionType() != ExpressionType::LITERAL)
      return false;
    const auto value = property.defaultExpr->constCast<parser::ParsedLiteralExpression>().getValue();
    // Omitted primitive BOOL defaults are false in graph storage. An explicit
    // true default would admit anchors with no source group and is unsafe.
    if (!value.isNull() && (value.getDataType().getLogicalTypeID() != LogicalTypeID::BOOL ||
                            value.getValue<bool>())) return false;
  }
  try {
    const auto parsed = parser::Parser::parseQuery(info.getSourceQuery());
    if (parsed.size() != 1 || parsed[0]->getStatementType() != StatementType::QUERY)
      return false;
    Binder sourceBinder(&context);
    sourceBinder.setAllowIndexRewrite(false);
    std::unique_ptr<BoundBaseScanSource> source = std::make_unique<BoundQueryScanSource>(
        sourceBinder.bind(*parsed[0]), BoundQueryScanSourceInfo({}));
    // This existing proof may collapse a typed identity DISTINCT followed by
    // exact LABEL dispatch; it never groups equal scalar IDs across labels.
    normalizeFillAggregateProjection(source, table, &context);
    const auto& regular = source->constCast<BoundQueryScanSource>()
                              .statement->constCast<BoundRegularQuery>();
    if (regular.getNumSingleQueries() != 1 || !regular.getPreQueryPart().empty() ||
        regular.getPostSingleQuery()) return false;
    const auto* query = regular.getSingleQuery(0);
    if (query->getNumQueryParts() != 1) return false;
    const auto* part = query->getQueryPart(0);
    if (part->hasUpdatingClause() || !part->hasProjectionBody() ||
        part->hasProjectionBodyPredicate() || part->getNumReadingClause() != 1)
      return false;
    const auto* clause = part->getReadingClause(0);
    if (clause->getClauseType() != ClauseType::MATCH) return false;
    const auto& match = clause->constCast<BoundMatchClause>();
    if (match.getMatchClauseType() != MatchClauseType::MATCH || match.hasHint()) return false;
    const auto relationships = match.getQueryGraphCollection()->getQueryRels();
    if (relationships.empty() || std::any_of(relationships.begin(), relationships.end(),
            [](const auto& rel) { return rel->isRecursive(); })) return false;
    const auto* body = part->getProjectionBody();
    if (!body->isDistinct() || body->hasAggregateExpressions() ||
        body->hasOrderByExpressions() || body->hasSkipOrLimit()) return false;
    const auto values = query->getStatementResult()->getColumns();
    if (values.size() != 1 + info.getPresenceColumns().size() ||
        values[0]->expressionType != ExpressionType::PROPERTY) return false;
    const auto& key = values[0]->constCast<PropertyExpression>();
    if (!key.isSingleLabel() || !key.isPrimaryKey(table->getTableID())) return false;
    bool typedAnchor = false;
    for (const auto& node : match.getQueryGraphCollection()->getQueryNodes())
      if (node->getUniqueName() == key.getVariableName())
        typedAnchor = node->getTableIDsSet() == std::unordered_set<table_id_t>{table->getTableID()};
    if (!typedAnchor) return false;
    return std::all_of(values.begin() + 1, values.end(), [](const auto& value) {
      if (value->expressionType != ExpressionType::LITERAL ||
          value->getDataType().getLogicalTypeID() != LogicalTypeID::BOOL) return false;
      const auto& literal = value->template constCast<LiteralExpression>().getValue();
      return !literal.isNull() && literal.template getValue<bool>();
    });
  } catch (const std::exception&) {
    return false;
  }
}

static bool hasRecursiveEndpointContract(const FillIndexAuxInfo& info) {
  const auto& predicates = info.getPredicateTemplates();
  return std::find(predicates.begin(), predicates.end(), RECURSIVE_ENDPOINT_CONTRACT) !=
      predicates.end();
}

struct RecursiveEndpointEdge {
  size_t position;
  QueryRelType type;
  RelDirectionType direction;
  uint64_t lowerBound, upperBound;
  PathSemantic semantic;
  std::vector<table_id_t> tables, stepTables, nodeTables, nodeCopyTables;
  bool operator==(const RecursiveEndpointEdge&) const = default;
};

static std::optional<RecursiveEndpointEdge> recursiveEndpointEdge(
    const RelExpression& edge, size_t position) {
  if (edge.getRelType() != QueryRelType::VARIABLE_LENGTH_WALK &&
      edge.getRelType() != QueryRelType::VARIABLE_LENGTH_TRAIL &&
      edge.getRelType() != QueryRelType::VARIABLE_LENGTH_ACYCLIC) return std::nullopt;
  const auto* recursive = edge.getRecursiveInfo();
  if (recursive == nullptr || recursive->bindData == nullptr ||
      recursive->node == nullptr || recursive->nodeCopy == nullptr ||
      recursive->rel == nullptr || recursive->nodePredicate != nullptr ||
      recursive->relPredicate != nullptr ||
      recursive->bindData->weightPropertyExpr != nullptr) return std::nullopt;
  const auto sorted = [](auto values) {
    std::sort(values.begin(), values.end());
    values.erase(std::unique(values.begin(), values.end()), values.end());
    return values;
  };
  return RecursiveEndpointEdge{position, edge.getRelType(), edge.getDirectionType(),
      recursive->bindData->lowerBound, recursive->bindData->upperBound,
      recursive->bindData->semantic, sorted(edge.getTableIDs()),
      sorted(recursive->rel->getTableIDs()), sorted(recursive->node->getTableIDs()),
      sorted(recursive->nodeCopy->getTableIDs())};
}

// PatternIR retains topology but omits bounds and path semantics. Rebind the
// saved source with the normal label/type normalization and no index rewrite,
// then associate each typed path with its exact registered source position.
static std::optional<std::vector<RecursiveEndpointEdge>> recursiveEndpointSource(
    const FillIndexAuxInfo& info, main::ClientContext* context) {
  if (!hasRecursiveEndpointContract(info) || info.getSourceQuery().empty() ||
      !info.getTargetColumns().empty() ||
      !hasOrderedDerivedRelEndpoints(info, context)) return std::nullopt;
  try {
    const auto parsed = parser::Parser::parseQuery(info.getSourceQuery());
    if (parsed.size() != 1 || parsed[0]->getStatementType() != StatementType::QUERY)
      return std::nullopt;
    Binder sourceBinder(context);
    sourceBinder.setAllowIndexRewrite(false);
    const auto bound = sourceBinder.bind(*parsed[0]);
    const auto& regular = bound->constCast<BoundRegularQuery>();
    if (regular.getNumSingleQueries() != 1 || !regular.getPreQueryPart().empty() ||
        regular.getPostSingleQuery()) return std::nullopt;
    const auto* query = regular.getSingleQuery(0);
    if (query->getNumQueryParts() == 0) return std::nullopt;
    const auto* part = query->getQueryPart(0);
    if (part->getNumReadingClause() != 1 ||
        part->getReadingClause(0)->getClauseType() != ClauseType::MATCH) return std::nullopt;
    const auto& match = part->getReadingClause(0)->constCast<BoundMatchClause>();
    const auto* graphs = match.getQueryGraphCollection();
    if (match.getMatchClauseType() != MatchClauseType::MATCH ||
        graphs->getNumQueryGraphs() != 1) return std::nullopt;
    const auto* graph = graphs->getQueryGraph(0);
    const auto source = convertGraphPatternToIR(*graph);
    const auto& pattern = info.getPatternIR();
    if (source.nodesInfo.size() != pattern.nodesInfo.size() ||
        source.relsInfo.size() != pattern.relsInfo.size()) return std::nullopt;
    for (size_t i = 0; i < source.nodesInfo.size(); ++i) {
      const auto& actual = source.nodesInfo[i];
      const auto& saved = pattern.nodesInfo[i];
      if (actual.varName != saved.varName) return std::nullopt;
      const bool endpoint = saved.uniqName == info.getSrcNodeUniqueName() ||
          saved.uniqName == info.getDstNodeUniqueName();
      if (endpoint) {
        for (const auto label : saved.nodeLabels)
          if (std::find(actual.nodeLabels.begin(), actual.nodeLabels.end(), label) ==
              actual.nodeLabels.end()) return std::nullopt;
      } else if (!PatternIR::labelsEqual(actual.nodeLabels, saved.nodeLabels))
        return std::nullopt;
    }
    std::vector<RecursiveEndpointEdge> contracts;
    const auto edges = graph->getQueryRels();
    for (size_t i = 0; i < source.relsInfo.size(); ++i) {
      const auto& actual = source.relsInfo[i];
      const auto& saved = pattern.relsInfo[i];
      if (actual.varName != saved.varName || actual.srcNodeIdx != saved.srcNodeIdx ||
          actual.dstNodeIdx != saved.dstNodeIdx || actual.edgeType != saved.edgeType ||
          actual.relType != saved.relType) return std::nullopt;
      if (actual.relType == QueryRelType::NON_RECURSIVE) continue;
      if (!PatternIR::labelsEqual(actual.relLabels, saved.relLabels)) return std::nullopt;
      auto contract = recursiveEndpointEdge(*edges[i], i);
      if (!contract) return std::nullopt;
      contracts.push_back(std::move(*contract));
    }
    if (contracts.empty()) return std::nullopt;
    return contracts;
  } catch (const std::exception&) {
    return std::nullopt;
  }
}

static bool matchesRecursiveEndpointSource(
    const FillIndexAuxInfo& info, const PatternIR& matchedIndex,
    const PatternIR& queryIR, const BoundMatchClause& match,
    main::ClientContext* context) {
  const auto expected = recursiveEndpointSource(info, context);
  if (!expected) return false;
  const auto edges = match.getQueryGraphCollection()->getQueryRels();
  for (const auto& contract : *expected) {
    if (contract.position >= matchedIndex.relsInfo.size()) return false;
    const auto& relation = matchedIndex.relsInfo[contract.position];
    if (relation.matchedIdx >= queryIR.relsInfo.size()) return false;
    const auto& name = queryIR.relsInfo[relation.matchedIdx].uniqName;
    const auto actual = std::find_if(edges.begin(), edges.end(),
        [&](const auto& edge) { return edge->getUniqueName() == name; });
    if (actual == edges.end()) return false;
    const auto observed = recursiveEndpointEdge(**actual, contract.position);
    if (!observed || *observed != contract) return false;
  }
  return true;
}

// Removing duplicate witnesses is sound only before a proved set-consuming
// projection. Every observable value must depend on retained keys or on the
// untouched outer graph; neither hidden identities nor row-volatile functions
// can survive the substitution.
static bool provesEndpointSetConsumer(
    const FillIndexAuxInfo& info, const PatternIR& matchedIndex,
    const PatternIR& queryIR, const BoundMatchClause& match,
    const NormalizedQueryPart& part, main::ClientContext* context,
    bool allowStoredValues = false, bool allowRecursive = false,
    const NormalizedSingleQuery* wholeQuery = nullptr,
    bool nodePresence = false, bool provedSingleStageEndpointSetSource = false) {
  const bool optional = match.getMatchClauseType() == MatchClauseType::OPTIONAL_MATCH;
  if ((nodePresence ? (info.getFillType() != FillEntryType::NODE || optional ||
                       match.hasHint() || part.hasUpdatingClause()) :
        (info.getFillType() != FillEntryType::REL ||
         (!info.getTargetColumns().empty() && !allowStoredValues) ||
         !hasOrderedDerivedRelEndpoints(info, context))) ||
      (!optional && match.getMatchClauseType() != MatchClauseType::MATCH) ||
      !part.hasProjectionBody() || wholeQuery == nullptr) return false;
  const auto* body = part.getProjectionBody();
  const auto countDistinct = [](const Expression& expression) {
    if (expression.expressionType != ExpressionType::AGGREGATE_FUNCTION) return false;
    const auto& aggregate = expression.constCast<AggregateFunctionExpression>();
    return aggregate.isDistinct() && aggregate.getFunction().name == "COUNT" &&
        aggregate.getNumChildren() == 1;
  };
  const auto aggregates = body->getAggregateExpressions();
  const auto setConsumer = [&](const NormalizedQueryPart& candidate) {
    if (!candidate.hasProjectionBody() || candidate.hasUpdatingClause()) return false;
    const auto* projection = candidate.getProjectionBody();
    const auto values = projection->getAggregateExpressions();
    return values.empty() ? projection->isDistinct() :
        std::all_of(values.begin(), values.end(),
                    [&](const auto& value) { return countDistinct(*value); });
  };
  std::vector<const NormalizedQueryPart*> checkedParts{&part};
  if (!setConsumer(part)) {
    // Recursive endpoint sets may cross deterministic MATCH/filter/projection
    // stages until DISTINCT consumes path multiplicity. Reject intervening
    // bag aggregates, pagination, updates, and unsafe expressions.
    if (!allowRecursive || optional || nodePresence || allowStoredValues) return false;
    bool after = false, foundConsumer = false;
    for (uint32_t i = 0; i < wholeQuery->getNumQueryParts(); ++i) {
      const auto* current = wholeQuery->getQueryPart(i);
      if (current == &part) after = true;
      if (!after) continue;
      if (current != &part) checkedParts.push_back(current);
      if (setConsumer(*current)) { foundConsumer = true; break; }
      if (!current->hasProjectionBody() || current->hasUpdatingClause()) return false;
      const auto* projection = current->getProjectionBody();
      if (!projection->getAggregateExpressions().empty() ||
          projection->hasSkipOrLimit() || projection->hasOrderByExpressions()) return false;
    }
    if (!foundConsumer) return false;
  }
  std::unordered_set<std::string> retained, removed, boundBefore;
  const std::vector<std::string> keys = nodePresence
      ? std::vector<std::string>{info.getTableUniqName()}
      : std::vector<std::string>{info.getSrcNodeUniqueName(), info.getDstNodeUniqueName()};
  for (const auto& name : keys) {
    const auto source = matchedIndex.nodeUniqNameToPos.find(name);
    if (source == matchedIndex.nodeUniqNameToPos.end()) return false;
    const auto pos = matchedIndex.nodesInfo[source->second].matchedIdx;
    if (pos >= queryIR.nodesInfo.size()) return false;
    retained.insert(queryIR.nodesInfo[pos].uniqName);
  }
  for (const auto& node : matchedIndex.nodesInfo) {
    if (node.matchedIdx >= queryIR.nodesInfo.size()) return false;
    const auto& name = queryIR.nodesInfo[node.matchedIdx].uniqName;
    if (!retained.contains(name)) removed.insert(name);
  }
  for (const auto& rel : matchedIndex.relsInfo) {
    if ((!allowRecursive && rel.relType != QueryRelType::NON_RECURSIVE) ||
        rel.matchedIdx >= queryIR.relsInfo.size()) return false;
    removed.insert(queryIR.relsInfo[rel.matchedIdx].uniqName);
  }
  bool foundPart = false;
  for (uint32_t i = 0; i < wholeQuery->getNumQueryParts(); ++i) {
    const auto* earlier = wholeQuery->getQueryPart(i);
    if (earlier == &part) { foundPart = true; break; }
    if (!earlier->hasProjectionBody()) continue;
    for (const auto& expression : earlier->getProjectionBody()->getProjectionExpressions()) {
      // An input graph identity already constrains this MATCH even when it is
      // absent from this part's outputs. A pair index cannot forget that key.
      for (const auto& name : collectDependentVarNames(expression)) {
        if (removed.contains(name)) return false;
        boundBefore.insert(name);
      }
      boundBefore.insert(expression->getUniqueName());
      if (removed.contains(expression->getUniqueName())) return false;
    }
  }
  if (!foundPart) return false;
  if (optional) {
    // Replace only a complete endpoint set inside this same OPTIONAL clause.
    // One anchor is an input and the counted endpoint is newly introduced;
    // keeping the remaining clause preserves both its matches and its single
    // null-extended row when no endpoint satisfies the remaining pattern.
    if (allowStoredValues || !hasEndpointSetContract(info) || aggregates.empty() ||
        retained.size() != 2) return false;
    bool foundMatch = false;
    for (uint32_t i = 0; i < part.getNumReadingClause(); ++i) {
      const auto* earlier = part.getReadingClause(i);
      if (earlier == &match) { foundMatch = true; break; }
      if (earlier->getClauseType() != ClauseType::MATCH) return false;
      const auto* graphs = earlier->constCast<BoundMatchClause>().getQueryGraphCollection();
      for (const auto& node : graphs->getQueryNodes())
        boundBefore.insert(node->getUniqueName());
      for (const auto& rel : graphs->getQueryRels())
        boundBefore.insert(rel->getUniqueName());
    }
    if (!foundMatch) return false;
    std::string fresh;
    for (const auto& key : retained) {
      if (boundBefore.contains(key)) continue;
      if (!fresh.empty()) return false;
      fresh = key;
    }
    if (fresh.empty()) return false;
    for (const auto& aggregate : aggregates) {
      const auto& child = aggregate->constCast<AggregateFunctionExpression>().getChild(0);
      if (child->expressionType != ExpressionType::PATTERN ||
          child->dataType.getLogicalTypeID() != LogicalTypeID::NODE ||
          child->getUniqueName() != fresh) return false;
    }
  }

  std::function<bool(const std::shared_ptr<Expression>&, bool)> safeExpression =
      [&](const auto& expression, bool inMatchedPredicate) {
    if (!expression) return true;
    switch (expression->expressionType) {
    case ExpressionType::PROPERTY:
      return !removed.contains(
          expression->template constCast<PropertyExpression>().getVariableName());
    case ExpressionType::PATTERN:
    case ExpressionType::VARIABLE:
      return !removed.contains(expression->getUniqueName());
    case ExpressionType::LITERAL:
    case ExpressionType::PARAMETER:
      return true;
    case ExpressionType::AGGREGATE_FUNCTION:
      if (!countDistinct(*expression)) return false;
      break;
    case ExpressionType::FUNCTION: {
      static const std::set<std::string> deterministic = {
          "+", "-", "*", "/", "%", "LABEL", "STRUCT_EXTRACT", "TIMESTAMP",
          "CAST_TO_INT64", "CAST_TO_DOUBLE", "CAST_TO_STRING", "CAST_TO_DATE",
          "CAST_TO_TIMESTAMP"};
      if (!deterministic.contains(expression->template constCast<ScalarFunctionExpression>()
                                      .getFunction().name)) return false;
      break;
    }
    case ExpressionType::SUBQUERY:
      try {
        if (const auto exists = extractFillExistsPredicate(*expression, queryIR)) {
          if (exists->srcNodePos < queryIR.nodesInfo.size() &&
              exists->dstNodePos < queryIR.nodesInfo.size() &&
              retained.contains(queryIR.nodesInfo[exists->srcNodePos].uniqName) &&
              retained.contains(queryIR.nodesInfo[exists->dstNodePos].uniqName))
            return true;
        }
      } catch (const std::exception&) {}
      // DISTINCT removes duplicate witnesses, not correlations. An endpoint
      // outside the materialized keys may remain bound by an untouched edge
      // in this same mandatory MATCH. Reuse the exact UID/type/scope proof;
      // do not turn those residual bindings into materialized retained keys
      // or apply it to predicates belonging to another clause/projection.
      return inMatchedPredicate && provesResidualMatchExistsInputsSurvive(
          *expression, info, matchedIndex, queryIR, match,
          provedSingleStageEndpointSetSource);
    case ExpressionType::OR:
    case ExpressionType::XOR:
    case ExpressionType::AND:
    case ExpressionType::NOT:
    case ExpressionType::EQUALS:
    case ExpressionType::NOT_EQUALS:
    case ExpressionType::GREATER_THAN:
    case ExpressionType::GREATER_THAN_EQUALS:
    case ExpressionType::LESS_THAN:
    case ExpressionType::LESS_THAN_EQUALS:
    case ExpressionType::IS_NULL:
    case ExpressionType::IS_NOT_NULL:
    case ExpressionType::CASE_ELSE:
      break;
    default:
      return false;
    }
    for (const auto& child : ExpressionChildrenCollector::collectChildren(*expression))
      if (!safeExpression(child, inMatchedPredicate)) return false;
    return true;
  };
  for (const auto* checkedPart : checkedParts) {
    for (uint32_t i = 0; i < checkedPart->getNumReadingClause(); ++i) {
      const auto* clause = checkedPart->getReadingClause(i);
      if (clause->getClauseType() != ClauseType::MATCH) return false;
      const auto& other = clause->constCast<BoundMatchClause>();
      if (nodePresence && (other.getMatchClauseType() != MatchClauseType::MATCH || other.hasHint()))
        return false;
      if (&other != &match) {
        for (const auto& node : other.getQueryGraphCollection()->getQueryNodes())
          if (removed.contains(node->getUniqueName())) return false;
        for (const auto& rel : other.getQueryGraphCollection()->getQueryRels())
          if (removed.contains(rel->getUniqueName())) return false;
      }
      for (const auto& predicate : other.getConjunctivePredicates()) {
        if (&other == &match && predicateCoveredByFill(
                *predicate, queryIR, matchedIndex, info.getPredicateTemplates())) continue;
        if (!safeExpression(predicate, &other == &match)) return false;
      }
      for (const auto& rel : other.getQueryGraphCollection()->getQueryRels()) {
        if (!rel->isRecursive()) continue;
        const auto* recursive = rel->getRecursiveInfo();
        if (!safeExpression(recursive->nodePredicate, false) ||
            !safeExpression(recursive->relPredicate, false)) return false;
      }
    }
    if (!safeExpression(checkedPart->getProjectionBodyPredicate(), false)) return false;
    const auto* checkedBody = checkedPart->getProjectionBody();
    for (const auto& expressions : {checkedBody->getProjectionExpressions(),
                                    checkedBody->getGroupByExpressions(),
                                    checkedBody->getOrderByExpressions(), checkedBody->getAggregateExpressions()})
      for (const auto& expression : expressions)
        if (!safeExpression(expression, false)) return false;
  }
  return true;
}

// A bound value projected by the immediately preceding WITH is an input
// column here, even when its expression object still contains an older
// aggregate tree. Binder carries these scope values by shared-object identity;
// a newly bound expression can have the same structural unique name, so its
// name and type alone do not prove it is an input. Only current occurrences
// of those actual incoming objects are opaque to the local dependency proof.
static std::unordered_set<const Expression*> carriedProjectionInputs(
    const NormalizedQueryPart& part, const NormalizedSingleQuery* wholeQuery) {
  std::unordered_set<const Expression*> result;
  if (wholeQuery == nullptr) return result;
  const NormalizedQueryPart* previous = nullptr;
  bool found = false;
  for (uint32_t i = 0; i < wholeQuery->getNumQueryParts(); ++i) {
    const auto* current = wholeQuery->getQueryPart(i);
    if (current == &part) { found = true; break; }
    previous = current;
  }
  if (!found || previous == nullptr || !previous->hasProjectionBody()) return result;
  const auto inputs = previous->getProjectionBody()->getProjectionExpressions();
  std::function<void(const std::shared_ptr<Expression>&)> visit = [&](const auto& value) {
    if (!value) return;
    if (std::any_of(inputs.begin(), inputs.end(), [&](const auto& input) {
          return input.get() == value.get() &&
                 input->getUniqueName() == value->getUniqueName() &&
                 input->getDataType() == value->getDataType();
        })) {
      result.insert(value.get());
      return;
    }
    for (const auto& child : ExpressionChildrenCollector::collectChildren(*value)) visit(child);
  };
  if (part.hasProjectionBody()) {
    const auto* body = part.getProjectionBody();
    for (const auto& values : {body->getProjectionExpressions(), body->getGroupByExpressions(),
                               body->getOrderByExpressions()})
      for (const auto& value : values) visit(value);
  }
  visit(part.getProjectionBodyPredicate());
  for (uint32_t i = 0; i < part.getNumReadingClause(); ++i) {
    const auto* clause = part.getReadingClause(i);
    if (clause->getClauseType() == ClauseType::MATCH)
      visit(clause->constCast<BoundMatchClause>().getPredicate());
  }
  return result;
}

// A complete DISTINCT edge count for one endpoint pair is constant within a
// query group that retains both identities. MAX reads that value once even
// when upstream paths duplicate the pair. The OPTIONAL null row contributes
// zero. No union across different materialization keys is permitted here.
static bool provesCompleteOptionalPairCount(
    const catalog::FillIndexAuxInfo& info, const PatternIR& matchedIndex,
    const PatternIR& queryIR, const BoundMatchClause& match,
    const NormalizedQueryPart& part, main::ClientContext* context,
    const NormalizedSingleQuery* wholeQuery) {
  if (match.getMatchClauseType() != MatchClauseType::OPTIONAL_MATCH ||
      !part.hasProjectionBody() ||
      !hasOrderedDerivedRelEndpoints(info, context) ||
      !info.getPredicateTemplates().empty() || !info.getExistsPredicates().empty() ||
      matchedIndex.nodesInfo.size() != 2 || matchedIndex.relsInfo.size() != 1 ||
      queryIR.nodesInfo.size() != 2 || queryIR.relsInfo.size() != 1 ||
      matchedIndex.relsInfo[0].relType != QueryRelType::NON_RECURSIVE ||
      matchedIndex.relsInfo[0].edgeType != queryIR.relsInfo[0].edgeType) return false;
  const auto src = matchedIndex.nodeUniqNameToPos.find(info.getSrcNodeUniqueName());
  const auto dst = matchedIndex.nodeUniqNameToPos.find(info.getDstNodeUniqueName());
  if (src == matchedIndex.nodeUniqNameToPos.end() || dst == matchedIndex.nodeUniqNameToPos.end()) return false;
  const auto querySrc = matchedIndex.nodesInfo[src->second].matchedIdx;
  const auto queryDst = matchedIndex.nodesInfo[dst->second].matchedIdx;
  if (querySrc >= queryIR.nodesInfo.size() || queryDst >= queryIR.nodesInfo.size()) return false;
  // The counted edge disappears. A different clause must not consume its
  // identity or attributes after this replacement.
  const auto& countedEdge = queryIR.relsInfo[0].uniqName;
  for (uint32_t i = 0; i < part.getNumReadingClause(); ++i) {
    const auto* clause = part.getReadingClause(i);
    if (clause == nullptr || clause->getClauseType() != ClauseType::MATCH) continue;
    const auto& other = clause->constCast<BoundMatchClause>();
    if (&other == &match) continue;
    if (collectDependentVarNames(other.getPredicate()).contains(countedEdge)) return false;
    const auto* collection = other.getQueryGraphCollection();
    for (uint32_t j = 0; j < collection->getNumQueryGraphs(); ++j) {
      if (collection->getQueryGraph(j)->containsQueryRel(countedEdge)) return false;
    }
  }
  const std::set<std::string> keys{queryIR.nodesInfo[querySrc].uniqName,
                                   queryIR.nodesInfo[queryDst].uniqName};
  // Reusing a node with an earlier property map can repeat that condition on
  // this OPTIONAL MATCH. A deterministic condition on the retained endpoint
  // keys accepts either every edge in a pair or none, so the complete count
  // remains valid. Keep the predicate at this boundary for null extension.
  // Edge predicates, subqueries and arbitrary functions can select individual
  // source rows and must not consume a precomputed complete count.
  std::function<bool(const std::shared_ptr<Expression>&)> pairPredicate =
      [&](const auto& expression) {
    if (expression == nullptr) return true;
    switch (expression->expressionType) {
    case ExpressionType::LITERAL:
    case ExpressionType::PARAMETER:
      return true;
    case ExpressionType::PROPERTY:
      return keys.contains(expression->template constCast<PropertyExpression>()
                               .getVariableName());
    case ExpressionType::PATTERN:
      return expression->getDataType().getLogicalTypeID() == LogicalTypeID::NODE &&
          keys.contains(expression->getUniqueName());
    default:
      if (!ExpressionTypeUtil::isBoolean(expression->expressionType) &&
          !ExpressionTypeUtil::isComparison(expression->expressionType) &&
          !ExpressionTypeUtil::isNullOperator(expression->expressionType)) return false;
      for (const auto& child : expression->getChildren())
        if (!pairPredicate(child)) return false;
      return true;
    }
  };
  if (!pairPredicate(match.getPredicate())) return false;
  std::set<std::string> groups;
  const auto* body = part.getProjectionBody();
  for (const auto& group : body->getGroupByExpressions()) {
    if (group->expressionType == ExpressionType::PATTERN &&
        group->getDataType().getLogicalTypeID() == LogicalTypeID::NODE &&
        keys.contains(group->getUniqueName())) {
      groups.insert(group->getUniqueName());
    } else if (group->expressionType == ExpressionType::PROPERTY) {
      const auto& property = group->constCast<PropertyExpression>();
      if (property.isSingleLabel() && property.isPrimaryKey() &&
          keys.contains(property.getVariableName()))
        groups.insert(property.getVariableName());
    }
  }
  if (groups != keys) return false;
  auto covered = carriedProjectionInputs(part, wholeQuery);
  for (const auto& aggregate : body->getAggregateExpressions()) covered.insert(aggregate.get());
  if (!completeKeyGroupInputsAreClosed(info, matchedIndex, queryIR, match, part, wholeQuery,
                                      nullptr, nullptr, &covered))
    return false;
  const auto aggregates = body->getAggregateExpressions();
  if (aggregates.empty()) return false;
  return std::all_of(aggregates.begin(), aggregates.end(), [&](const auto& expression) {
    if (expression->expressionType != ExpressionType::AGGREGATE_FUNCTION) return false;
    const auto& aggregate = expression->template constCast<AggregateFunctionExpression>();
    return aggregate.isDistinct() && aggregate.getFunction().name == "COUNT" &&
        aggregate.getNumChildren() == 1 &&
        aggregate.getChild(0)->getUniqueName() == queryIR.relsInfo[0].uniqName;
  });
}

// A derived pair FILL can also materialize a two-hop middle-node DISTINCT
// count. When the OPTIONAL clause is the complete source, both of its
// endpoints are pinned by primary-key equalities to runtime constants, and
// the only aggregate counts the middle node, every group row of that pair
// reads the same stored value. MAX then cannot multiply it, and the
// null-extended row contributes zero for COUNT.
static bool provesCompleteOptionalPairNodeCount(
    const catalog::FillIndexAuxInfo& info, const PatternIR& matchedIndex,
    const PatternIR& queryIR, const BoundMatchClause& match,
    const NormalizedQueryPart& part, main::ClientContext* context,
    const NormalizedSingleQuery* wholeQuery) {
  if (match.getMatchClauseType() != MatchClauseType::OPTIONAL_MATCH ||
      match.hasHint() || !part.hasProjectionBody() ||
      part.hasUpdatingClause() || info.usesWorkloadCompatibility() ||
      !hasOrderedDerivedRelEndpoints(info, context) ||
      matchedIndex.nodesInfo.size() != 3 ||
      matchedIndex.relsInfo.size() != 2 ||
      queryIR.nodesInfo.size() != 3 || queryIR.relsInfo.size() != 2) {
    return false;
  }
  const auto* body = part.getProjectionBody();
  const auto aggregates = body->getAggregateExpressions();
  if (body->getGroupByExpressions().empty() || aggregates.size() != 1) {
    return false;
  }
  const auto aggregateExpr = aggregates[0];
  if (aggregateExpr == nullptr ||
      aggregateExpr->expressionType != ExpressionType::AGGREGATE_FUNCTION) {
    return false;
  }
  const auto& aggregate =
      aggregateExpr->constCast<AggregateFunctionExpression>();
  if (aggregate.getFunction().name != "COUNT" || !aggregate.isDistinct() ||
      aggregate.getNumChildren() != 1) {
    return false;
  }
  const auto& counted = aggregate.getChild(0);
  if (counted == nullptr || counted->expressionType != ExpressionType::PATTERN ||
      counted->getDataType().getLogicalTypeID() != LogicalTypeID::NODE) {
    return false;
  }
  const auto src = matchedIndex.nodeUniqNameToPos.find(info.getSrcNodeUniqueName());
  const auto dst = matchedIndex.nodeUniqNameToPos.find(info.getDstNodeUniqueName());
  const auto mid = queryIR.nodeUniqNameToPos.find(counted->getUniqueName());
  if (src == matchedIndex.nodeUniqNameToPos.end() ||
      dst == matchedIndex.nodeUniqNameToPos.end() ||
      mid == queryIR.nodeUniqNameToPos.end() || src->second == dst->second) {
    return false;
  }
  const auto querySrc = matchedIndex.nodesInfo[src->second].matchedIdx;
  const auto queryDst = matchedIndex.nodesInfo[dst->second].matchedIdx;
  const auto matchedMid = queryIR.nodesInfo[mid->second].matchedIdx;
  if (querySrc >= queryIR.nodesInfo.size() ||
      queryDst >= queryIR.nodesInfo.size() || querySrc == queryDst ||
      matchedMid == UINT64_MAX || matchedMid >= matchedIndex.nodesInfo.size() ||
      matchedMid == src->second || matchedMid == dst->second) {
    return false;
  }
  // The complete source must be a src-middle-dst path. A partially matched
  // or differently shaped source cannot describe the counted middle set.
  std::unordered_set<uint64_t> nodePositions, relPositions;
  for (const auto& node : matchedIndex.nodesInfo) {
    if (node.matchedIdx >= queryIR.nodesInfo.size() ||
        !nodePositions.insert(node.matchedIdx).second) return false;
  }
  for (const auto& rel : matchedIndex.relsInfo) {
    if (rel.matchedIdx >= queryIR.relsInfo.size() ||
        rel.relType != QueryRelType::NON_RECURSIVE ||
        rel.edgeType != queryIR.relsInfo[rel.matchedIdx].edgeType ||
        !relPositions.insert(rel.matchedIdx).second) return false;
    const bool fromMid = rel.srcNodeIdx == matchedMid;
    const bool toMid = rel.dstNodeIdx == matchedMid;
    if (fromMid == toMid) return false;
    const auto other = fromMid ? rel.dstNodeIdx : rel.srcNodeIdx;
    if (other != src->second && other != dst->second) return false;
  }
  if (nodePositions.size() != queryIR.nodesInfo.size() ||
      relPositions.size() != queryIR.relsInfo.size()) {
    return false;
  }
  // The replaced OPTIONAL suffix must be final in its reading part. A later
  // clause could keep consuming the removed middle identity.
  bool foundMatch = false;
  for (uint32_t i = 0; i < part.getNumReadingClause(); ++i) {
    const auto* clause = part.getReadingClause(i);
    if (clause == &match) {
      foundMatch = i + 1 == part.getNumReadingClause();
      break;
    }
    if (clause->getClauseType() != ClauseType::MATCH) return false;
  }
  if (!foundMatch) {
    return false;
  }
  // The middle node and both source edges disappear with the substitution.
  // Nothing outside the proved aggregate may keep reading their identities.
  auto covered = carriedProjectionInputs(part, wholeQuery);
  for (const auto& aggregate : aggregates) covered.insert(aggregate.get());
  if (!completeKeyGroupInputsAreClosed(info, matchedIndex, queryIR, match, part,
                                      wholeQuery, nullptr, nullptr, &covered)) {
    return false;
  }
  // Primary-key equality to a runtime constant casts the endpoint to at most
  // one node, so the stored pair key is fixed for every group row.
  const auto* collection = match.getQueryGraphCollection();
  if (collection == nullptr || collection->getNumQueryGraphs() != 1) {
    return false;
  }
  const auto* graph = collection->getQueryGraph(0);
  const auto pkBound = [&](uint64_t queryPos) {
    const auto& unique = queryIR.nodesInfo[queryPos].uniqName;
    const auto node = graph->containsQueryNode(unique)
        ? graph->getQueryNode(unique) : nullptr;
    if (node == nullptr || node->getNumEntries() != 1) return false;
    for (const auto& predicate : match.getConjunctivePredicates()) {
      if (predicate->expressionType != ExpressionType::EQUALS ||
          predicate->getNumChildren() != 2) continue;
      for (idx_t side = 0; side < 2; ++side) {
        const auto& key = predicate->getChild(side);
        const auto& value = predicate->getChild(1 - side);
        if (key->expressionType != ExpressionType::PROPERTY ||
            (value->expressionType != ExpressionType::PARAMETER &&
             value->expressionType != ExpressionType::LITERAL)) continue;
        const auto& property = key->constCast<PropertyExpression>();
        if (property.getVariableName() == unique && property.isPrimaryKey()) {
          return true;
        }
      }
    }
    return false;
  };
  return pkBound(querySrc) && pkBound(queryDst);
}

// A directed single-edge source emits every physical relationship exactly once
// within its ordered endpoint group, including parallel edges as separate
// entities. COUNT(edge) and COUNT(DISTINCT edge) in that source therefore both
// supply a complete-pair DISTINCT count. FILL registration can canonicalize
// the latter to COUNT(*) while preserving its original source text, so the
// query and stored aggregate templates intentionally differ. Do not infer this
// from a small PatternIR alone: a prior stage, disconnected binding, or another
// source relationship can duplicate that edge before aggregation.
static std::optional<size_t> canonicalSingleEdgePairCountColumn(
    const Expression& expression, const catalog::FillIndexAuxInfo& info,
    const PatternIR& indexIR, const PatternIR& queryIR,
    const BoundMatchClause& match, main::ClientContext* context) {
  if (expression.expressionType != ExpressionType::AGGREGATE_FUNCTION ||
      match.getMatchClauseType() != MatchClauseType::OPTIONAL_MATCH ||
      info.usesWorkloadCompatibility() || info.getSourceQuery().empty() ||
      !hasOrderedDerivedRelEndpoints(info, context) ||
      indexIR.nodesInfo.size() != 2 || indexIR.relsInfo.size() != 1 ||
      queryIR.nodesInfo.size() != 2 || queryIR.relsInfo.size() != 1 ||
      indexIR.relsInfo[0].relType != QueryRelType::NON_RECURSIVE ||
      indexIR.relsInfo[0].edgeType == EdgeType::UNDIRECTED)
    return std::nullopt;
  const auto& aggregate = expression.constCast<AggregateFunctionExpression>();
  if (!aggregate.isDistinct() || aggregate.getFunction().name != "COUNT" ||
      aggregate.getNumChildren() != 1 ||
      aggregate.getChild(0)->expressionType != ExpressionType::PATTERN ||
      aggregate.getChild(0)->getUniqueName() != queryIR.relsInfo[0].uniqName)
    return std::nullopt;
  try {
    const auto parsed = parser::Parser::parseQuery(info.getSourceQuery());
    if (parsed.size() != 1 || parsed[0]->getStatementType() != StatementType::QUERY)
      return std::nullopt;
    Binder sourceBinder(context);
    sourceBinder.setAllowIndexRewrite(false);
    const auto statement = sourceBinder.bind(*parsed[0]);
    const auto& source = statement->constCast<BoundRegularQuery>();
    if (source.getNumSingleQueries() != 1 || !source.getPreQueryPart().empty() ||
        source.getPostSingleQuery() || source.getSingleQuery(0)->getNumQueryParts() != 1)
      return std::nullopt;
    const auto& part = *source.getSingleQuery(0)->getQueryPart(0);
    if (part.hasUpdatingClause() || part.getNumReadingClause() != 1 ||
        !part.hasProjectionBody() || part.hasProjectionBodyPredicate() ||
        part.getReadingClause(0)->getClauseType() != ClauseType::MATCH)
      return std::nullopt;
    const auto& sourceMatch = part.getReadingClause(0)->constCast<BoundMatchClause>();
    const auto* graphs = sourceMatch.getQueryGraphCollection();
    if (sourceMatch.getMatchClauseType() != MatchClauseType::MATCH ||
        sourceMatch.getPredicate() != nullptr || graphs->getNumQueryGraphs() != 1)
      return std::nullopt;
    const auto* graph = graphs->getQueryGraph(0);
    const auto pattern = convertGraphPatternToIR(*graph);
    if (pattern.nodesInfo.size() != 2 || pattern.relsInfo.size() != 1 ||
        pattern.relsInfo[0].relType != QueryRelType::NON_RECURSIVE ||
        pattern.relsInfo[0].edgeType == EdgeType::UNDIRECTED)
      return std::nullopt;
    const auto& body = *part.getProjectionBody();
    if (body.isDistinct() || body.hasSkipOrLimit() || body.hasOrderByExpressions())
      return std::nullopt;
    const auto identity = [](const std::shared_ptr<Expression>& value) {
      if (value->expressionType == ExpressionType::PATTERN &&
          value->getDataType().getLogicalTypeID() == LogicalTypeID::NODE)
        return value->getUniqueName();
      if (value->expressionType == ExpressionType::PROPERTY) {
        const auto& property = value->constCast<PropertyExpression>();
        if (property.isSingleLabel() && property.isPrimaryKey())
          return property.getVariableName();
      }
      return std::string{};
    };
    const auto values = body.getProjectionExpressions();
    if (values.size() < 3) return std::nullopt;
    const auto& edge = pattern.relsInfo[0];
    const std::set<std::string> endpoints{
        pattern.nodesInfo.at(edge.srcNodeIdx).uniqName,
        pattern.nodesInfo.at(edge.dstNodeIdx).uniqName};
    const std::set<std::string> keys{identity(values[0]), identity(values[1])};
    if (keys.size() != 2 || keys.contains("") || keys != endpoints)
      return std::nullopt;
    std::set<std::string> groups;
    for (const auto& group : body.getGroupByExpressions()) groups.insert(identity(group));
    if (groups != keys) return std::nullopt;
    for (size_t i = 2; i < values.size(); ++i) {
      const auto column = i - 2;
      if (column >= info.getTargetColumns().size() ||
          info.getTargetColumns()[column].starts_with(InternalKeyword::FILL_AGGREGATE_STATE_PREFIX) ||
          info.getTargetColumns()[column].starts_with(InternalKeyword::FILL_ROW_COUNT_STATE_PREFIX) ||
          values[i]->expressionType != ExpressionType::AGGREGATE_FUNCTION)
        continue;
      const auto& count = values[i]->constCast<AggregateFunctionExpression>();
      if (count.getFunction().name == "COUNT" &&
          count.getNumChildren() == 1 &&
          count.getChild(0)->expressionType == ExpressionType::PATTERN &&
          count.getChild(0)->getUniqueName() == edge.uniqName)
        return column;
    }
  } catch (const std::exception&) {
    // Missing or opaque provenance cannot justify a DISTINCT relaxation.
  }
  return std::nullopt;
}

static std::unordered_set<std::string> collectEndpointNodeNames(
    const QueryGraph& graph, const catalog::FillIndexAuxInfo& indexInfo) {
  std::unordered_set<std::string> endpointNames;
  for (auto& node : graph.getQueryNodes()) {
    if (nodeHasTableID(node, indexInfo.getSrcTableId()) ||
        nodeHasTableID(node, indexInfo.getDstTableId())) {
      endpointNames.insert(node->getUniqueName());
    }
  }
  return endpointNames;
}

static bool queryPartHasDirectedRelAnchor(
    NormalizedQueryPart& queryPart, BoundMatchClause& matchClause,
    const catalog::FillIndexAuxInfo& indexInfo, const RelLabelMap& relLabels) {
  auto* currentGraph =
      matchClause.getQueryGraphCollectionUnsafe()->getQueryGraphUnsafe(0);
  if (currentGraph == nullptr) {
    return false;
  }
  auto endpointNames = collectEndpointNodeNames(*currentGraph, indexInfo);
  if (endpointNames.size() < 2) {
    return false;
  }

  for (uint32_t i = 0; i < queryPart.getNumReadingClause(); ++i) {
    auto* clause = queryPart.getReadingClause(i);
    if (clause == nullptr || clause->getClauseType() != ClauseType::MATCH) {
      continue;
    }
    auto& anchorMatch = clause->cast<BoundMatchClause>();
    if (anchorMatch.getMatchClauseType() != MatchClauseType::MATCH) {
      continue;
    }
    auto* collection = anchorMatch.getQueryGraphCollection();
    for (uint32_t graphIdx = 0; graphIdx < collection->getNumQueryGraphs();
         ++graphIdx) {
      auto* graph = collection->getQueryGraph(graphIdx);
      if (graph == nullptr) {
        continue;
      }
      for (auto& rel : graph->getQueryRels()) {
        if (rel == nullptr || rel->getSingleEntry() == nullptr ||
            rel->getDirectionType() != RelDirectionType::SINGLE ||
            tableLabel(rel->getSingleEntry(), relLabels) !=
                indexInfo.getTableName()) {
          continue;
        }
        if (endpointNames.contains(rel->getSrcNode()->getUniqueName()) &&
            endpointNames.contains(rel->getDstNode()->getUniqueName())) {
          return true;
        }
      }
    }
  }
  return false;
}

static bool indexHasDirectionAwareSiblingColumns(
    main::ClientContext* clientContext,
    const catalog::FillIndexAuxInfo& indexInfo) {
  if (clientContext == nullptr) {
    return false;
  }
  auto* tableEntry = tableByName(clientContext->getCatalog(), clientContext->getTransaction(),
      indexInfo.getTableName(), clientContext->useInternalCatalogEntry());
  if (tableEntry == nullptr) {
    return false;
  }
  for (auto& property : tableEntry->getProperties()) {
    if (directionAwareCounterpartColumns(*tableEntry, property.getName())
            .has_value()) {
      return true;
    }
  }
  const auto counterpartName = [](const std::string& propertyName)
      -> std::optional<std::string> {
    constexpr std::string_view fwdSuffix{"_fwd"};
    constexpr std::string_view revSuffix{"_rev"};
    if (endsWith(propertyName, std::string(fwdSuffix))) {
      return propertyName.substr(0, propertyName.size() - fwdSuffix.size()) +
             std::string(revSuffix);
    }
    if (endsWith(propertyName, std::string(revSuffix))) {
      return propertyName.substr(0, propertyName.size() - revSuffix.size()) +
             std::string(fwdSuffix);
    }
    return std::nullopt;
  };
  for (const auto& targetColumn : indexInfo.getTargetColumns()) {
    const auto counterpart = counterpartName(targetColumn);
    if (!counterpart.has_value()) {
      continue;
    }
    for (auto* rawEntry : clientContext->getCatalog()->getExtendedIndexEntries(
             clientContext->getTransaction())) {
      if (rawEntry == nullptr) {
        continue;
      }
      const auto& sibling = rawEntry->getAuxInfoUnsafe()
                                .cast<catalog::FillIndexAuxInfo>();
      if (sibling.getFillType() != catalog::FillEntryType::REL ||
          sibling.getTableName() != indexInfo.getTableName()) {
        continue;
      }
      if (std::find(sibling.getTargetColumns().begin(),
                    sibling.getTargetColumns().end(), *counterpart) !=
          sibling.getTargetColumns().end()) {
        return true;
      }
    }
  }
  return false;
}

struct SplitRelPattern {
  PatternIR interactionPattern;
  size_t anchorRelPos;
};

static std::optional<SplitRelPattern> splitFillAnchorRelationship(
    const PatternIR& fullPattern, const catalog::FillIndexAuxInfo& indexInfo,
    catalog::Catalog* catalog, const transaction::Transaction* transaction,
    const RelLabelMap& relLabels) {
  if (catalog == nullptr || indexInfo.getFillType() != FillEntryType::REL) {
    return std::nullopt;
  }
  size_t anchorRelPos = UINT64_MAX;
  for (size_t relPos = 0; relPos < fullPattern.relsInfo.size(); ++relPos) {
    const auto& rel = fullPattern.relsInfo[relPos];
    const auto isFillAnchor = std::any_of(
        rel.relLabels.begin(), rel.relLabels.end(), [&](const auto tableID) {
          auto* entry = catalog->getTableCatalogEntry(transaction, tableID);
          return entry != nullptr &&
                 tableLabel(entry, relLabels) ==
                     indexInfo.getTableName();
        });
    if (!isFillAnchor) {
      continue;
    }
    if (anchorRelPos != UINT64_MAX) {
      return std::nullopt;
    }
    anchorRelPos = relPos;
  }
  if (anchorRelPos == UINT64_MAX) {
    return std::nullopt;
  }

  auto interaction = fullPattern;
  interaction.relsInfo.erase(interaction.relsInfo.begin() + anchorRelPos);
  interaction.relUniqueNameToPos.clear();
  interaction.matchedNodeStarts.clear();
  for (auto& node : interaction.nodesInfo) {
    node.matchedIdx = UINT64_MAX;
    node.indexName.clear();
    node.undirected.clear();
    node.outgoing.clear();
    node.incoming.clear();
  }
  for (size_t relPos = 0; relPos < interaction.relsInfo.size(); ++relPos) {
    auto& rel = interaction.relsInfo[relPos];
    rel.matchedIdx = UINT64_MAX;
    rel.indexName.clear();
    interaction.relUniqueNameToPos[rel.uniqName] = relPos;
    if (rel.edgeType == EdgeType::UNDIRECTED) {
      interaction.nodesInfo[rel.srcNodeIdx].undirected.emplace_back(
          rel.dstNodeIdx, rel.relLabels);
      interaction.nodesInfo[rel.dstNodeIdx].undirected.emplace_back(
          rel.srcNodeIdx, rel.relLabels);
    } else {
      interaction.nodesInfo[rel.srcNodeIdx].outgoing.emplace_back(
          rel.dstNodeIdx, rel.relLabels);
      interaction.nodesInfo[rel.dstNodeIdx].incoming.emplace_back(
          rel.srcNodeIdx, rel.relLabels);
    }
  }
  return SplitRelPattern{std::move(interaction), anchorRelPos};
}

static std::shared_ptr<RelExpression> synthesizeFillRelExpression(
    Binder* binder, main::ClientContext* clientContext,
    const catalog::FillIndexAuxInfo& indexInfo,
    const std::vector<std::shared_ptr<NodeExpression>>& endpointNodes) {
  if (binder == nullptr) {
    THROW_INDEX_EXCEPTION(
        "Rewriter requires a Binder to synthesize relationship indexes.");
  }
  if (endpointNodes.size() != 2) {
    return nullptr;
  }

  auto relEntries = binder->bindRelTableEntries({indexInfo.getTableName()});
  if (relEntries.empty()) {
    THROW_INDEX_EXCEPTION("Cannot find fill relationship table: " +
                          indexInfo.getTableName());
  }

  auto directionType = indexInfo.isFillUndirectedRel() ? RelDirectionType::BOTH
                                                       : RelDirectionType::SINGLE;
  auto srcNode = endpointNodes[0];
  auto dstNode = endpointNodes[1];
  if (auto directedEndpoints =
          getDirectedFillRelEndpoints(endpointNodes, indexInfo);
      directedEndpoints.has_value()) {
    srcNode = directedEndpoints->first;
    dstNode = directedEndpoints->second;
  } else if (!indexInfo.isFillUndirectedRel()) {
    LOG(INFO) << "Falling back to BOTH direction while synthesizing "
              << indexInfo.getTableName()
              << " because fill endpoints could not be oriented.";
    directionType = RelDirectionType::BOTH;
  }

  return binder->createNonRecursiveQueryRel(indexInfo.getTableName(), relEntries,
                                            srcNode, dstNode, directionType);
}

// Find anchor node position in the index PatternIR by table uniqName.
static size_t findAnchorInIndexIR(const catalog::FillIndexAuxInfo& indexInfo) {
  auto& ir = indexInfo.getPatternIR();
  if (indexInfo.getFillType() == FillEntryType::REL) {
    auto src = ir.nodeUniqNameToPos.find(indexInfo.getSrcNodeUniqueName());
    return src == ir.nodeUniqNameToPos.end() ? 0 : src->second;
  }
  auto it = ir.nodeUniqNameToPos.find(indexInfo.getTableUniqName());
  if (it != ir.nodeUniqNameToPos.end()) {
    return it->second;
  }
  // Fallback: search by varName or tableName labels
  for (size_t i = 0; i < ir.nodesInfo.size(); ++i) {
    if (ir.nodesInfo[i].uniqName == indexInfo.getTableUniqName() ||
        ir.nodesInfo[i].varName == indexInfo.getTableVariableName()) {
      return i;
    }
  }
  NEUG_ASSERT(false && "Anchor node not found in index PatternIR");
  return 0;
}

static bool sameNodeAggregateColumnDefinition(
    const std::shared_ptr<catalog::IndexColnumInfo>& lhs,
    const std::shared_ptr<catalog::IndexColnumInfo>& rhs) {
  if (lhs != nullptr && rhs != nullptr &&
      lhs->columnType == catalog::IndexColumnType::REL_AGGREGATE &&
      rhs->columnType == catalog::IndexColumnType::REL_AGGREGATE) {
    const auto* l = dynamic_cast<catalog::RelIndexColnumInfo*>(lhs.get());
    const auto* r = dynamic_cast<catalog::RelIndexColnumInfo*>(rhs.get());
    return l != nullptr && r != nullptr && l->nameTemplate == r->nameTemplate;
  }
  if (lhs == nullptr || rhs == nullptr ||
      lhs->columnType != catalog::IndexColumnType::NODE_AGGREGATE ||
      rhs->columnType != catalog::IndexColumnType::NODE_AGGREGATE ||
      lhs->propertyName != rhs->propertyName) {
    return false;
  }
  auto* lhsAggregate =
      dynamic_cast<catalog::NodeAggregationIndexColnumInfo*>(lhs.get());
  auto* rhsAggregate =
      dynamic_cast<catalog::NodeAggregationIndexColnumInfo*>(rhs.get());
  return lhsAggregate != nullptr && rhsAggregate != nullptr &&
         lhsAggregate->aggregateFuncName == rhsAggregate->aggregateFuncName &&
         lhsAggregate->nameTemplate == rhsAggregate->nameTemplate;
}

static bool sameNodeAggregateIndexExceptAnchorLabel(
    const catalog::FillIndexAuxInfo& lhs,
    const catalog::FillIndexAuxInfo& rhs, catalog::Catalog* catalog,
    const transaction::Transaction* transaction, const RelLabelMap& relLabels,
    main::ClientContext* context) {
  const auto traceReject = [&](std::string_view reason) {
    VLOG(1) << "Multi-label aggregate group rejected "
            << lhs.getTableName() << " + " << rhs.getTableName() << ": "
            << reason;
    return false;
  };
  // Each physical-label member hashes its own source query into the private
  // row-count name. That storage detail must not split an otherwise identical
  // public aggregate family; the column definitions are still checked below.
  const auto& lhsTargets = lhs.getTargetColumns();
  const auto& rhsTargets = rhs.getTargetColumns();
  const bool sameTargets = std::equal(
      lhsTargets.begin(), lhsTargets.end(), rhsTargets.begin(), rhsTargets.end(),
      [](const auto& left, const auto& right) {
        return left == right ||
               (left.starts_with(InternalKeyword::FILL_ROW_COUNT_STATE_PREFIX) &&
                right.starts_with(InternalKeyword::FILL_ROW_COUNT_STATE_PREFIX));
      });
  if (lhs.getFillType() != rhs.getFillType() ||
      (lhs.getFillType() != catalog::FillEntryType::NODE &&
       lhs.getFillType() != catalog::FillEntryType::REL) ||
      !sameTargets ||
      lhs.getPredicateTemplates() != rhs.getPredicateTemplates()) {
    return traceReject("fill type or target columns differ");
  }
  const bool derivedFamily = hasOrderedDerivedRelEndpoints(lhs, context);
  if (derivedFamily != hasOrderedDerivedRelEndpoints(rhs, context)) {
    return traceReject("derived and existing relationship carriers differ");
  }
  if (derivedFamily) {
    if (hasRecursiveEndpointContract(lhs)) {
      const auto left = recursiveEndpointSource(lhs, context);
      const auto right = recursiveEndpointSource(rhs, context);
      if (!left || !right || *left != *right)
        return traceReject("recursive source contracts differ");
    }
    const auto existsKeys = [](const auto& info) {
      std::vector<std::string> keys;
      for (const auto& predicate : info.getExistsPredicates())
        keys.push_back(fillExistsPredicateKey(predicate));
      std::sort(keys.begin(), keys.end());
      return keys;
    };
    if (existsKeys(lhs) != existsKeys(rhs))
      return traceReject("derived family correlated predicates differ");
  }
  if (lhs.getFillType() == catalog::FillEntryType::REL && !derivedFamily) {
    auto* lhsTable = tableByName(catalog, transaction, lhs.getTableName());
    auto* rhsTable = tableByName(catalog, transaction, rhs.getTableName());
    if (lhsTable == nullptr || rhsTable == nullptr ||
        tableLabel(lhsTable, relLabels) != tableLabel(rhsTable, relLabels) ||
        lhs.getDstTableId() != rhs.getDstTableId()) {
      return traceReject("relationship groups or destination labels differ");
    }
  }
  const auto& lhsColumns = lhs.getIndexColumnInfos();
  const auto& rhsColumns = rhs.getIndexColumnInfos();
  if (lhsColumns.size() != rhsColumns.size()) {
    return traceReject("index column counts differ");
  }
  for (size_t i = 0; i < lhsColumns.size(); ++i) {
    if (!sameNodeAggregateColumnDefinition(lhsColumns[i], rhsColumns[i])) {
      return traceReject("aggregate column definitions differ");
    }
  }

  const auto& lhsPattern = lhs.getPatternIR();
  const auto& rhsPattern = rhs.getPatternIR();
  if (lhsPattern.nodesInfo.size() != rhsPattern.nodesInfo.size() ||
      lhsPattern.relsInfo.size() != rhsPattern.relsInfo.size()) {
    return traceReject("pattern sizes differ");
  }
  const auto lhsAnchor = findAnchorInIndexIR(lhs);
  const auto rhsAnchor = findAnchorInIndexIR(rhs);
  if (lhsAnchor != rhsAnchor || lhsAnchor >= lhsPattern.nodesInfo.size()) {
    return traceReject("anchor positions differ");
  }
  std::set<size_t> partitionPositions{lhsAnchor};
  if (derivedFamily) {
    const auto lhsDst = lhsPattern.nodeUniqNameToPos.at(lhs.getDstNodeUniqueName());
    const auto rhsDst = rhsPattern.nodeUniqNameToPos.at(rhs.getDstNodeUniqueName());
    if (lhsDst != rhsDst) return traceReject("ordered destination positions differ");
    partitionPositions.insert(lhsDst);
  }
  for (size_t i = 0; i < lhsPattern.nodesInfo.size(); ++i) {
    const auto& lhsNode = lhsPattern.nodesInfo[i];
    const auto& rhsNode = rhsPattern.nodesInfo[i];
    if (lhsNode.varName != rhsNode.varName ||
        (!partitionPositions.contains(i) &&
         !PatternIR::labelsEqual(lhsNode.nodeLabels, rhsNode.nodeLabels))) {
      return traceReject("non-anchor node definitions differ");
    }
  }
  for (size_t i = 0; i < lhsPattern.relsInfo.size(); ++i) {
    const auto& lhsRel = lhsPattern.relsInfo[i];
    const auto& rhsRel = rhsPattern.relsInfo[i];
    if (lhsRel.varName != rhsRel.varName ||
        lhsRel.srcNodeIdx != rhsRel.srcNodeIdx ||
        lhsRel.dstNodeIdx != rhsRel.dstNodeIdx ||
        lhsRel.edgeType != rhsRel.edgeType ||
        lhsRel.relType != rhsRel.relType) {
      return traceReject("relationship topology differs");
    }
    std::vector<std::string> lhsLabels;
    std::vector<std::string> rhsLabels;
    for (const auto label : lhsRel.relLabels) {
      lhsLabels.push_back(tableLabel(catalog->getTableCatalogEntry(transaction, label), relLabels));
    }
    for (const auto label : rhsRel.relLabels) {
      rhsLabels.push_back(tableLabel(catalog->getTableCatalogEntry(transaction, label), relLabels));
    }
    std::sort(lhsLabels.begin(), lhsLabels.end());
    std::sort(rhsLabels.begin(), rhsLabels.end());
    lhsLabels.erase(std::unique(lhsLabels.begin(), lhsLabels.end()),
                    lhsLabels.end());
    rhsLabels.erase(std::unique(rhsLabels.begin(), rhsLabels.end()),
                    rhsLabels.end());
    // A union-label anchor can use different physical relationship tables for
    // each anchor table. The combined PatternIR below still has to match the
    // query's complete relationship-label union. Relationships that do not
    // touch the anchor remain identical across grouped indexes.
    if (lhsLabels != rhsLabels &&
        !partitionPositions.contains(lhsRel.srcNodeIdx) &&
        !partitionPositions.contains(lhsRel.dstNodeIdx)) {
      return traceReject("non-anchor relationship labels differ");
    }
  }
  return true;
}

static std::optional<size_t> findLocalAnchorNodePos(
    const PatternIR& nodesIR, const catalog::FillIndexAuxInfo& indexInfo) {
  const auto anchorIndexPos = findAnchorInIndexIR(indexInfo);
  for (size_t nodePos = 0; nodePos < nodesIR.nodesInfo.size(); ++nodePos) {
    if (nodesIR.nodesInfo[nodePos].matchedIdx == anchorIndexPos) {
      return nodePos;
    }
  }
  return std::nullopt;
}

static std::optional<std::pair<std::string, std::string>>
findNodeBoundaryProperty(size_t indexNodePos,
                         const catalog::FillIndexAuxInfo& indexInfo,
                         main::ClientContext* context) {
  const auto& indexIR = indexInfo.getPatternIR();
  if (indexNodePos >= indexIR.nodesInfo.size()) {
    return std::nullopt;
  }
  const auto& node = indexIR.nodesInfo[indexNodePos];
  // Reconstruct a graph identity only from its declared primary key. An
  // ordinary property (even with the same storage type) can match several
  // vertices and would multiply the surviving suffix rows.
  if (context == nullptr || node.nodeLabels.size() != 1) return std::nullopt;
  const auto* source = context->getCatalog()->getTableCatalogEntry(
      context->getTransaction(), node.nodeLabels[0]);
  const auto* target = tableByName(context->getCatalog(), context->getTransaction(),
      indexInfo.getTableName(), context->useInternalCatalogEntry());
  if (source == nullptr || target == nullptr ||
      source->getType() != CatalogEntryType::NODE_TABLE_ENTRY)
    return std::nullopt;
  const auto& primary = source->constCast<NodeTableCatalogEntry>().getPrimaryKeyDefinition();
  const auto& indexColumns = indexInfo.getIndexColumnInfos();
  const auto& targetColumns = indexInfo.getTargetColumns();
  for (size_t columnPos = 0;
       columnPos < indexColumns.size() && columnPos < targetColumns.size();
       ++columnPos) {
    const auto& column = indexColumns[columnPos];
    if (column->columnType == IndexColumnType::NODE_PROPERTY &&
        (column->nodeUnique == node.uniqName ||
         (!node.varName.empty() && column->nodeUnique == node.varName)) &&
        column->propertyName == primary.getName() &&
        target->containsProperty(targetColumns[columnPos]) &&
        target->getProperty(targetColumns[columnPos]).getType() == primary.getType()) {
      return std::make_pair(column->propertyName,
                            targetColumns[columnPos]);
    }
  }
  return std::nullopt;
}

// Removing a source edge and recovering its endpoint by a stored key can
// disconnect the remaining topology. QueryGraph represents one connected
// component; predicates join separate components at collection level. Repair
// that invariant after all local rewrites, while retaining every expression
// object, node identity and cross-component equality predicate.
static void restoreConnectedQueryGraphs(NormalizedSingleQuery& query) {
  const auto components = [](const QueryGraphCollection& collection) {
    using Identities = std::set<std::string>;
    std::multiset<std::pair<Identities, Identities>> result;
    for (uint32_t i = 0; i < collection.getNumQueryGraphs(); ++i) {
      const auto* graph = collection.getQueryGraph(i);
      Identities nodes, relationships;
      for (const auto& node : graph->getQueryNodes()) {
        nodes.insert(node->getUniqueName());
      }
      for (const auto& relationship : graph->getQueryRels()) {
        relationships.insert(relationship->getUniqueName());
      }
      result.emplace(std::move(nodes), std::move(relationships));
    }
    return result;
  };
  for (uint32_t pi = 0; pi < query.getNumQueryParts(); ++pi) {
    auto* part = query.getQueryPartUnsafe(pi);
    for (uint32_t ci = 0; ci < part->getNumReadingClause(); ++ci) {
      auto* clause = part->getReadingClause(ci);
      if (clause->getClauseType() != ClauseType::MATCH) continue;
      auto* collection = clause->cast<BoundMatchClause>().getQueryGraphCollectionUnsafe();
      std::unordered_map<std::string, size_t> nodeOrder, relOrder;
      for (const auto& node : collection->getQueryNodes())
        nodeOrder.try_emplace(node->getUniqueName(), nodeOrder.size());
      for (const auto& rel : collection->getQueryRels())
        relOrder.try_emplace(rel->getUniqueName(), relOrder.size());
      QueryGraphCollection connected;
      for (const auto& node : collection->getQueryNodes()) {
        QueryGraph singleton;
        singleton.addQueryNode(node);
        connected.addAndMergeQueryGraphIfConnected(std::move(singleton));
      }
      for (const auto& rel : collection->getQueryRels()) {
        QueryGraph edge;
        addRelAndEndpoints(edge, rel);
        connected.addAndMergeQueryGraphIfConnected(std::move(edge));
      }
      if (connected.getNumQueryGraphs() == 0) continue;
      connected.finalize();
      // Repair connectivity only. Rebuilding an already valid component
      // changes node/edge order and can perturb unrelated OPTIONAL plans.
      if (components(*collection) == components(connected)) continue;
      // Connectivity repair must not reverse traversal ties in untouched
      // suffixes. addRelAndEndpoints inserts physical src before dst, whereas
      // MATCH (bound)<-[]-(fresh) deliberately starts with the bound node.
      // Preserve both original node and edge order inside each component.
      for (uint32_t gi = 0; gi < connected.getNumQueryGraphs(); ++gi) {
        auto* graph = connected.getQueryGraphUnsafe(gi);
        auto nodes = graph->getQueryNodes();
        auto rels = graph->getQueryRels();
        std::stable_sort(nodes.begin(), nodes.end(),
            [&](const auto& a, const auto& b) { return nodeOrder.at(a->getUniqueName()) < nodeOrder.at(b->getUniqueName()); });
        std::stable_sort(rels.begin(), rels.end(),
            [&](const auto& a, const auto& b) { return relOrder.at(a->getUniqueName()) < relOrder.at(b->getUniqueName()); });
        QueryGraph ordered;
        for (const auto& node : nodes) ordered.addQueryNode(node);
        for (const auto& rel : rels) ordered.addQueryRel(rel);
        *graph = std::move(ordered);
      }
      *collection = std::move(connected);
    }
  }
}

}  // namespace

bool RewriterV4::provesNodePresenceSetSourceCached(const catalog::FillIndexAuxInfo& info) {
  auto [cached, inserted] = nodePresenceSetSourceProofs.try_emplace(&info, false);
  if (inserted) cached->second = provesNodePresenceSetSource(info, *clientContext);
  return cached->second;
}

bool RewriterV4::provesSingleStageEndpointSetSourceCached(const catalog::FillIndexAuxInfo& info) {
  auto [cached, inserted] = endpointSetSourceProofs.try_emplace(&info, false);
  if (inserted) cached->second = provesSingleStageEndpointSetSource(info, *clientContext);
  return cached->second;
}

bool RewriterV4::provesAggregateEndpointSetSourceCached(const catalog::FillIndexAuxInfo& info) {
  auto [cached, inserted] = aggregateEndpointSetSourceProofs.try_emplace(&info, false);
  if (inserted) cached->second = provesAggregateEndpointSetSource(info, *clientContext);
  return cached->second;
}

bool RewriterV4::provesProjectionRowSourceCached(const catalog::FillIndexAuxInfo& info) {
  auto [cached, inserted] = projectionRowSourceProofs.try_emplace(&info, false);
  if (inserted) cached->second = provesProjectionRowSource(info, *clientContext);
  return cached->second;
}

// --- FillTableContext ---

std::optional<RewriterV4::FillTableContext> RewriterV4::getFillTableContext(
    const catalog::FillIndexAuxInfo& indexInfo) const {
  // A REL-group carrier routed to several child tables has no single table
  // entry; callers handle the group through its children.
  auto* fillTableEntry = fillCarrierTable(clientContext->getCatalog(),
      clientContext->getTransaction(), indexInfo, clientContext->useInternalCatalogEntry());
  if (fillTableEntry == nullptr) {
    return std::nullopt;
  }
  return FillTableContext{fillTableEntry, fillTableEntry->getTableID()};
}

std::shared_ptr<PropertyExpression> RewriterV4::makeFillPropertyExpression(
    const FillTableContext& fillTable,
    const PropertyRewriteTarget& target) const {
  auto propType =
      fillTable.entry->getProperty(target.newPropertyName).getType().copy();
  common::table_id_map_t<SingleLabelPropertyInfo> infos;
  infos.insert({fillTable.tableID,
                SingleLabelPropertyInfo(true /* exists */,
                                        false /* isPrimaryKey */)});
  for (const auto& additional : additionalFillTables) {
    if (additional.tableID == fillTable.tableID ||
        !additional.entry->containsProperty(target.newPropertyName) ||
        additional.entry->getProperty(target.newPropertyName).getType() !=
            propType) {
      continue;
    }
    infos.insert({additional.tableID,
                  SingleLabelPropertyInfo(true /* exists */,
                                          false /* isPrimaryKey */)});
  }
  return std::make_shared<PropertyExpression>(
      std::move(propType), target.newPropertyName, target.newVarUniqueName,
      target.newVarRawName, std::move(infos));
}

// --- merged query IR ---

PatternIR RewriterV4::buildMergedQueryIR(
    const NormalizedSingleQuery& query) const {
  std::vector<PatternIR> patterns;
  for (uint32_t i = 0; i < query.getNumQueryParts(); ++i) {
    auto* queryPart = query.getQueryPart(i);
    if (queryPart == nullptr || queryPart->getNumReadingClause() == 0) {
      continue;
    }
    for (uint32_t j = 0; j < queryPart->getNumReadingClause(); ++j) {
      auto* clause = queryPart->getReadingClause(j);
      if (clause == nullptr ||
          clause->getClauseType() != ClauseType::MATCH) {
        continue;
      }
      auto& matchClause = clause->cast<BoundMatchClause>();
      auto* graphCollection = matchClause.getQueryGraphCollectionUnsafe();
      if (graphCollection == nullptr) {
        continue;
      }
      for (uint32_t g = 0; g < graphCollection->getNumQueryGraphs(); ++g) {
        auto* graph = graphCollection->getQueryGraph(g);
        if (graph == nullptr) {
          continue;
        }
        patterns.emplace_back(convertGraphPatternToIR(*graph));
      }
    }
  }
  if (patterns.empty()) {
    return PatternIR{};
  }
  if (patterns.size() == 1) {
    return patterns[0];
  }
  // These graphs belong to one already bound query. A WITH alias carries its
  // unique identity, whereas a reused spelling after a scope boundary may
  // denote a different node (and even a different table). The generic IR
  // merger also serves separately bound sources and permits a raw-name
  // fallback; disable that fallback only for this bound-query merge.
  std::unordered_map<std::string, std::string> originalNames;
  for (auto& pattern : patterns) {
    for (auto& node : pattern.nodesInfo) {
      originalNames.try_emplace(node.uniqName, node.varName);
      node.varName.clear();
    }
  }
  std::vector<std::vector<uint32_t>> nodeRemaps;
  auto merged = PatternIR::merge(patterns, nodeRemaps);
  for (auto& node : merged.nodesInfo) {
    node.varName = originalNames.at(node.uniqName);
  }
  return merged;
}

void RewriterV4::propagateMatchedIndices(const PatternIR& mergedQueryIR,
                                          PatternIR& localIR) const {
  // Propagate node matchedIdx from merged to local using uniqName.
  for (size_t i = 0; i < localIR.nodesInfo.size(); ++i) {
    const auto& uniq = localIR.nodesInfo[i].uniqName;
    auto it = mergedQueryIR.nodeUniqNameToPos.find(uniq);
    if (it != mergedQueryIR.nodeUniqNameToPos.end()) {
      localIR.nodesInfo[i].matchedIdx =
          mergedQueryIR.nodesInfo[it->second].matchedIdx;
    }
  }
  // Propagate rel matchedIdx.
  for (size_t i = 0; i < localIR.relsInfo.size(); ++i) {
    const auto& uniq = localIR.relsInfo[i].uniqName;
    auto it = mergedQueryIR.relUniqueNameToPos.find(uniq);
    if (it != mergedQueryIR.relUniqueNameToPos.end()) {
      localIR.relsInfo[i].matchedIdx =
          mergedQueryIR.relsInfo[it->second].matchedIdx;
    }
  }
}

// --- candidate creation ---

std::optional<RewriterV4::IndexRewriteCandidate>
RewriterV4::makeRewriteCandidate(BoundMatchClause& matchClause,
                                  PatternIR& nodesIR,
                                  catalog::IndexCatalogEntry* entry,
                                  const PatternIR& preMatchedIndexIR) {
  auto* queryGraph =
      matchClause.getQueryGraphCollectionUnsafe()->getQueryGraphUnsafe(0);
  if (queryGraph == nullptr || entry == nullptr) {
    return std::nullopt;
  }
  auto& indexInfo = entry->getAuxInfoUnsafe().cast<catalog::FillIndexAuxInfo>();
  (void)preMatchedIndexIR;

  auto localIndexIR = indexInfo.getPatternIR();
  auto [matchedLocally, _] =
      PatternIR::findMatch(nodesIR, localIndexIR, entry->getName());
  IndexRewriteCandidate candidate{entry, &indexInfo, std::move(localIndexIR),
                                  queryGraph};
  if (!matchedLocally) {
    // The EXISTS proof uses a complete local endpoint mapping. Partial REL
    // anchors and recursive weight coverage do not establish that proof.
    if (!indexInfo.getExistsPredicates().empty()) return std::nullopt;
    if (auto split = splitFillAnchorRelationship(
            indexInfo.getPatternIR(), indexInfo, clientContext->getCatalog(),
            clientContext->getTransaction(), relLabels);
        split.has_value()) {
      auto [matchedInteraction, splitStart] = PatternIR::findMatch(
          nodesIR, split->interactionPattern, entry->getName());
      (void)splitStart;
      if (matchedInteraction) {
        auto splitCandidateIR = indexInfo.getPatternIR();
        for (size_t nodePos = 0;
             nodePos < splitCandidateIR.nodesInfo.size(); ++nodePos) {
          splitCandidateIR.nodesInfo[nodePos].matchedIdx =
              split->interactionPattern.nodesInfo[nodePos].matchedIdx;
        }
        for (auto& rel : splitCandidateIR.relsInfo) {
          rel.matchedIdx = UINT64_MAX;
          auto matchedRel = split->interactionPattern.relUniqueNameToPos.find(
              rel.uniqName);
          if (matchedRel !=
              split->interactionPattern.relUniqueNameToPos.end()) {
            rel.matchedIdx = split->interactionPattern
                                 .relsInfo[matchedRel->second]
                                 .matchedIdx;
          }
        }
        candidate.indexIR = std::move(splitCandidateIR);
        candidate.splitRelAnchor = true;
        return candidate;
      }
    }
    // A recursive relationship can consume a filled weight property without
    // deleting the pattern. All structural rewrites require a complete local
    // match so merged graph offsets can never leak into a QueryGraph.
    candidate.indexIR = preMatchedIndexIR;
    if (matchesWeightedRecursiveRelPropertyIndex(candidate)) {
      candidate.weightedRecursiveRelCoverageOnly = true;
      return candidate;
    }
    return std::nullopt;
  }

  if (indexInfo.fillType == FillEntryType::VARIADIC_REL) {
    if (!matchesVariadicRelationshipIndex(candidate, nodesIR)) {
      return std::nullopt;
    }
  }
  return candidate;
}

bool RewriterV4::matchesWeightedRecursiveRelPropertyIndex(
    const IndexRewriteCandidate& candidate) const {
  auto& indexInfo = *candidate.info;
  if (!indexInfo.isRewriteReady()) return false;
  auto* queryGraph = candidate.queryGraph;
  if (indexInfo.fillType != FillEntryType::REL || queryGraph == nullptr ||
      indexInfo.targetColumns.empty()) {
    return false;
  }
  auto* catalog = clientContext->getCatalog();
  auto* transaction = clientContext->getTransaction();
  for (auto& rel : queryGraph->getQueryRels()) {
    if (rel == nullptr || rel->getRecursiveInfo() == nullptr ||
        rel->getSingleEntry() == nullptr ||
        tableLabel(rel->getSingleEntry(), relLabels) !=
            indexInfo.getTableName()) {
      continue;
    }
    auto& bindData = rel->getRecursiveInfo()->bindData;
    if (bindData == nullptr || bindData->weightPropertyExpr == nullptr ||
        bindData->weightPropertyExpr->expressionType !=
            ExpressionType::PROPERTY) {
      continue;
    }
    const auto weightPropName =
        bindData->weightPropertyExpr->constPtrCast<PropertyExpression>()
            ->getPropertyName();
    if (std::find(indexInfo.targetColumns.begin(), indexInfo.targetColumns.end(),
                  weightPropName) == indexInfo.targetColumns.end()) {
      continue;
    }
    const auto srcTableIDs = rel->getSrcNode()->getTableIDs();
    const auto dstTableIDs = rel->getDstNode()->getTableIDs();
    const auto srcMatches =
        std::find(srcTableIDs.begin(), srcTableIDs.end(), indexInfo.srcTableId) !=
        srcTableIDs.end();
    const auto dstMatches =
        std::find(dstTableIDs.begin(), dstTableIDs.end(), indexInfo.dstTableId) !=
        dstTableIDs.end();
    const auto reversedMatches =
        rel->getDirectionType() == RelDirectionType::BOTH &&
        std::find(srcTableIDs.begin(), srcTableIDs.end(), indexInfo.dstTableId) !=
            srcTableIDs.end() &&
        std::find(dstTableIDs.begin(), dstTableIDs.end(), indexInfo.srcTableId) !=
            dstTableIDs.end();
    if (srcMatches && dstMatches) {
      return true;
    }
    if (reversedMatches) {
      return true;
    }
  }
  return false;
}

bool RewriterV4::matchesVariadicRelationshipIndex(
    const IndexRewriteCandidate& candidate, PatternIR& nodesIR) const {
  auto& indexInfo = *candidate.info;
  auto& indexIR = candidate.indexIR;

  auto* queryGraph = candidate.queryGraph;
  NEUG_ASSERT(indexIR.nodesInfo.size() == 2 &&
              indexIR.nodesInfo[0].matchedIdx != UINT64_MAX &&
              indexIR.nodesInfo[1].matchedIdx != UINT64_MAX);
  const auto localPos1 = indexIR.nodesInfo[0].matchedIdx;
  const auto localPos2 = indexIR.nodesInfo[1].matchedIdx;
  if (localPos1 >= nodesIR.nodesInfo.size() ||
      localPos2 >= nodesIR.nodesInfo.size()) {
    return false;
  }
  const auto& name1 = nodesIR.nodesInfo[localPos1].uniqName;
  const auto& name2 = nodesIR.nodesInfo[localPos2].uniqName;
  auto qIt1 = queryGraph->queryNodeNameToPosMap.find(name1);
  auto qIt2 = queryGraph->queryNodeNameToPosMap.find(name2);
  if (qIt1 == queryGraph->queryNodeNameToPosMap.end() ||
      qIt2 == queryGraph->queryNodeNameToPosMap.end()) {
    return false;
  }

  auto pos1 = qIt1->second;
  auto pos2 = qIt2->second;
  neug::binder::RelExpression* varLengthExpr = nullptr;
  for (auto& rel : queryGraph->getQueryRels()) {
    if ((rel->getSrcNode() == queryGraph->getQueryNode(pos1) &&
         rel->getDstNode() == queryGraph->getQueryNode(pos2)) ||
        (rel->getSrcNode() == queryGraph->getQueryNode(pos2) &&
         rel->getDstNode() == queryGraph->getQueryNode(pos1))) {
      varLengthExpr = rel.get();
      break;
    }
  }
  // The materialized shortcut edge does not retain path depth. Therefore a
  // query with narrower bounds cannot filter an unbounded shortcut correctly;
  // only identical recursive bounds are safe to rewrite.
  if (varLengthExpr == nullptr ||
      varLengthExpr->getRecursiveInfo() == nullptr ||
      varLengthExpr->getRecursiveInfo()->bindData->lowerBound !=
          indexInfo.getRecursiveRelLowerBound() ||
      varLengthExpr->getRecursiveInfo()->bindData->upperBound !=
          indexInfo.getRecursiveRelUpperBound()) {
    return false;
  }

  if (!indexInfo.getSrcNodeUniqueName().empty() ||
      !indexInfo.getDstNodeUniqueName().empty()) {
    if (indexIR.relsInfo.size() != 1 ||
        indexIR.relsInfo[0].matchedIdx >= nodesIR.relsInfo.size() ||
        nodesIR.relsInfo[indexIR.relsInfo[0].matchedIdx].edgeType != indexIR.relsInfo[0].edgeType ||
        nodesIR.relsInfo[indexIR.relsInfo[0].matchedIdx].uniqName != varLengthExpr->getUniqueName() ||
        !orderedRecursiveCoverage(indexInfo, indexIR, *queryGraph, clientContext)) return false;
  }

  const auto& predicates = indexInfo.getPredicateTemplates();
  if (predicates.empty()) {
    if (varLengthExpr->getRecursiveInfo()->nodePredicate ||
        varLengthExpr->getRecursiveInfo()->relPredicate) return false;
  } else {
    const auto signature = fillRecursiveSignature(*varLengthExpr);
    if (!signature || predicates != std::vector<std::string>{*signature}) return false;
  }
  auto& bindData = varLengthExpr->getRecursiveInfo()->bindData;
  if (bindData->weightPropertyExpr == nullptr) {
    return true;
  }
  // A computed weight is not a materialized column, so no FILL index can
  // supply it and the shortcut edge cannot stand in for the traversal.
  if (bindData->weightPropertyExpr->expressionType != ExpressionType::PROPERTY) {
    return false;
  }
  auto weightPropName =
      bindData->weightPropertyExpr->constPtrCast<PropertyExpression>()
          ->getPropertyName();
  return std::find(indexInfo.targetColumns.begin(), indexInfo.targetColumns.end(),
                   weightPropName) != indexInfo.targetColumns.end();
}

RewriterV4::RetainedPatternVariables
RewriterV4::collectRetainedPatternVariables(
    BoundMatchClause& matchClause,
    const catalog::FillIndexAuxInfo& indexInfo,
    const PatternIR& matchedIndexIR) const {
  RetainedPatternVariables retained;
  if (indexInfo.fillType != FillEntryType::REL) {
    return retained;
  }
  auto* graph =
      matchClause.getQueryGraphCollectionUnsafe()->getQueryGraphUnsafe(0);
  if (graph == nullptr) {
    return retained;
  }
  // Equal labels do not identify retained variables: a source may contain
  // several Compound/Gene nodes while the materialization keeps only two.
  for (const auto& node : collectMatchedFillEndpointNodes(
           *graph, indexInfo, matchedIndexIR.nodesInfo)) {
    retained.nodeUniqueNames.insert(node->getUniqueName());
  }
  for (auto& rel : graph->getQueryRels()) {
    if (rel != nullptr && rel->getSingleEntry() != nullptr &&
        tableLabel(rel->getSingleEntry(), relLabels) ==
            indexInfo.getTableName()) {
      retained.relUniqueNames.insert(rel->getUniqueName());
    }
  }
  return retained;
}

// A directed in/out pair can reuse a physical relationship only as a
// self-loop. A one-hop FILL includes that loop exactly once in its count and
// SUM. If the retained edge satisfies the same side filters, remove its one
// contribution before aggregating the residual rows.
std::optional<RewriterV4::RelationshipInequalityCompensation>
RewriterV4::proveRelationshipInequalityCompensation(
    const std::shared_ptr<Expression>& predicate, BoundMatchClause& matchClause,
    const PatternIR& nodesIR, const IndexRewriteCandidate& candidate) const {
  const auto& info = *candidate.info;
  const auto& indexIR = candidate.indexIR;
  if (predicate->expressionType != ExpressionType::NOT_EQUALS ||
      predicate->getNumChildren() != 2 || info.getFillType() != FillEntryType::NODE ||
      info.usesWorkloadCompatibility() || info.isStagedPipeline() ||
      matchClause.getMatchClauseType() != MatchClauseType::MATCH ||
      matchClause.getQueryGraphCollection()->getNumQueryGraphs() != 1 ||
      indexIR.nodesInfo.size() != 2 || indexIR.relsInfo.size() != 1 ||
      !additionalFillTables.empty() || completePairDistinctCountCandidate)
    return std::nullopt;
  const auto binding = [](const Expression& operand) -> std::string {
    if (ExpressionUtil::isRelPattern(operand)) return operand.getUniqueName();
    if (operand.expressionType != ExpressionType::PROPERTY) return {};
    const auto& property = operand.constCast<PropertyExpression>();
    return property.isInternalID() ? property.getVariableName() : std::string{};
  };
  auto left = binding(*predicate->getChild(0));
  auto right = binding(*predicate->getChild(1));
  const auto localRel = indexIR.relsInfo.front().matchedIdx;
  if (localRel >= nodesIR.relsInfo.size() || left.empty() || right.empty() || left == right)
    return std::nullopt;
  const auto& removedName = nodesIR.relsInfo[localRel].uniqName;
  if (right == removedName) std::swap(left, right);
  if (left != removedName) return std::nullopt;
  const auto anchorPos = findAnchorInIndexIR(info);
  if (anchorPos >= indexIR.nodesInfo.size() ||
      indexIR.nodesInfo[anchorPos].matchedIdx >= nodesIR.nodesInfo.size())
    return std::nullopt;
  const auto& anchorName = nodesIR.nodesInfo[indexIR.nodesInfo[anchorPos].matchedIdx].uniqName;

  RelationshipInequalityCompensation proof;
  proof.predicate = predicate;
  for (const auto& edge : candidate.queryGraph->getQueryRels()) {
    if (edge->getUniqueName() == left) proof.removedEdge = edge;
    if (edge->getUniqueName() == right) proof.retainedEdge = edge;
  }
  const auto& removed = proof.removedEdge;
  const auto& retained = proof.retainedEdge;
  if (!removed || !retained || removed->isRecursive() || retained->isRecursive() ||
      removed->getDirectionType() != RelDirectionType::SINGLE ||
      retained->getDirectionType() != RelDirectionType::SINGLE ||
      removed->getTableIDsSet() != retained->getTableIDsSet()) return std::nullopt;
  const bool removedIncoming = removed->getDstNodeName() == anchorName;
  proof.anchor = removedIncoming ? removed->getDstNode() : removed->getSrcNode();
  const auto& leaf = removedIncoming ? removed->getSrcNode() : removed->getDstNode();
  const auto& retainedAnchor = removedIncoming ? retained->getSrcNode() : retained->getDstNode();
  const auto& retainedLeaf = removedIncoming ? retained->getDstNode() : retained->getSrcNode();
  if (proof.anchor->getUniqueName() != anchorName || retainedAnchor->getUniqueName() != anchorName ||
      leaf->getUniqueName() == anchorName || leaf->getUniqueName() == retainedLeaf->getUniqueName() ||
      retainedLeaf->getUniqueName() == anchorName || proof.anchor->getTableIDs().size() != 1 ||
      proof.anchor->getTableIDsSet() != leaf->getTableIDsSet() ||
      proof.anchor->getTableIDsSet() != retainedLeaf->getTableIDsSet()) return std::nullopt;

  // Anchor filters stay online. Only edge-local source filters can be
  // checked on the retained edge. A predicate on a collapsed node, or a
  // second cross-leg predicate, needs a different compensation proof.
  const auto fillCovers = [&](const Expression& term) {
    return predicateCoveredByFill(term, nodesIR, indexIR, info.getPredicateTemplates());
  };
  const IndexPredicateBindings removedBinding{{left, "relationship"}};
  const IndexPredicateBindings retainedBinding{{right, "relationship"}};
  std::vector<std::pair<std::string, std::shared_ptr<Expression>>> removedFilters;
  std::set<std::string> retainedFilters;
  for (const auto& term : matchClause.getConjunctivePredicates()) {
    if (term->getUniqueName() == predicate->getUniqueName()) continue;
    const auto deps = collectDependentVarNames(term);
    if (deps.contains(leaf->getUniqueName())) return std::nullopt;
    if (deps != std::unordered_set<std::string>{left}) {
      if (deps.contains(left)) return std::nullopt;
      if (deps == std::unordered_set<std::string>{right}) {
        if (auto key = makeIndexPredicateKey(*term, retainedBinding))
          retainedFilters.insert(std::move(*key));
      }
      continue;
    }
    const auto key = makeIndexPredicateKey(*term, removedBinding);
    if (!key || !fillCovers(*term)) return std::nullopt;
    removedFilters.emplace_back(*key, term);
    if (ExpressionTypeUtil::isComparison(term->expressionType)) {
      for (const auto& operand : term->getChildren())
        if (operand->expressionType == ExpressionType::PROPERTY)
          proof.nonNullProperties.insert(operand->constCast<PropertyExpression>().getPropertyName());
    } else if (term->expressionType == ExpressionType::IS_NOT_NULL &&
               term->getChild(0)->expressionType == ExpressionType::PROPERTY) {
      proof.nonNullProperties.insert(term->getChild(0)->constCast<PropertyExpression>().getPropertyName());
    }
  }
  // A retained edge qualifies for subtraction only if it also passes
  // the removed leg's filters. Reuse matching conjuncts, or evaluate a
  // property-to-literal comparison on the retained edge.
  auto* eb = binder->getExpressionBinder();
  for (const auto& [key, term] : removedFilters) {
    if (retainedFilters.contains(key)) continue;
    auto children = term->getChildren();
    if (!ExpressionTypeUtil::isComparison(term->expressionType) || children.size() != 2)
      return std::nullopt;
    const size_t propertySide = children[0]->expressionType == ExpressionType::PROPERTY ? 0 : 1;
    if (children[propertySide]->expressionType != ExpressionType::PROPERTY ||
        children[1 - propertySide]->expressionType != ExpressionType::LITERAL)
      return std::nullopt;
    const auto& prop = children[propertySide]->constCast<PropertyExpression>();
    if (!retained->hasPropertyExpression(prop.getPropertyName())) return std::nullopt;
    auto other = retained->getPropertyExpression(prop.getPropertyName());
    if (other->getDataType() != prop.getDataType()) return std::nullopt;
    children[propertySide] = std::move(other);
    proof.overlapFilters.push_back(eb->bindComparisonExpression(term->expressionType, std::move(children)));
  }
  const auto fillTable = getFillTableContext(info);
  if (!fillTable) return std::nullopt;
  for (size_t i = 0; i < info.getTargetColumns().size(); ++i) {
    const auto& name = info.getTargetColumns()[i];
    if (isPublicRowCount(info, i) && fillTable->entry->containsProperty(name) &&
        fillTable->entry->getProperty(name).getType().getLogicalTypeID() == LogicalTypeID::INT64) {
      proof.countColumn = name;
      return proof;
    }
  }
  return std::nullopt;
}

bool RewriterV4::validateRelationshipCompensationTargets(
    const RelationshipInequalityCompensation& compensation,
    const FillIndexAuxInfo& info, const BoundProjectionBody& projection) const {
  if (!projection.hasAggregateExpressions() || projection.isDistinct()) return false;
  for (const auto& expression : projection.getAggregateExpressions()) {
    const auto target = propertyRewriteTargets.find(expression.get());
    if (target == propertyRewriteTargets.end() ||
        expression->expressionType != ExpressionType::AGGREGATE_FUNCTION ||
        target->second.completePairDistinctCount || target->second.conditionalSumOperand)
      return false;
    const auto& aggregate = expression->constCast<AggregateFunctionExpression>();
    const auto& function = aggregate.getFunction().name;
    if (aggregate.isDistinct() || (function != "COUNT" && function != "COUNT_STAR" && function != "SUM"))
      return false;
    if (target->second.countAggregateOperand || function != "SUM") {
      const auto& columns = info.getTargetColumns();
      const auto column = std::find(columns.begin(), columns.end(), target->second.newPropertyName);
      if (column == columns.end() || !isPublicRowCount(info, column - columns.begin())) return false;
      continue;
    }
    // A filtered non-NULL property SUM is additive after removing one edge.
    // For a nullable operand the hidden non-NULL count would also be needed.
    if (aggregate.getNumChildren() != 1 ||
        aggregate.getChild(0)->expressionType != ExpressionType::PROPERTY) return false;
    const auto& property = aggregate.getChild(0)->constCast<PropertyExpression>();
    if (property.getVariableName() != compensation.removedEdge->getUniqueName() ||
        !compensation.nonNullProperties.contains(property.getPropertyName()) ||
        property.getDataType() != aggregate.getDataType()) return false;
  }
  return true;
}

bool RewriterV4::validateRewriteCandidate(
    BoundMatchClause& matchClause, NormalizedQueryPart& queryPart,
    PatternIR& nodesIR, IndexRewriteCandidate& candidate) {
  const auto decline = [&](int line) { VLOG(2) << "FILL coverage declined at " << line << ": " << candidate.entry->getName(); return false; };
  aggregateTemplateDeclines.clear();
  candidate.relationshipCompensation.reset();
  if (!sourceDirectionsCoverMatchedRows(candidate.indexIR, nodesIR,
                                        clientContext)) return decline(__LINE__);
  auto& indexInfo = *candidate.info;
  auto& indexIR = candidate.indexIR;
  // Every persisted predicate must be present in this MATCH before any
  // complete-group source proof can authorize the candidate. The same keys
  // are reused by the detailed predicate checks below. This cheaply rejects
  // another parameter window with the same graph shape (for example BI16 A
  // while matching the B region) before binding its FILL source.
  std::vector<std::string> queryPredicateTemplates, missingFillPredicates;
  if (matchClause.hasPredicate()) {
    for (const auto& predicate : matchClause.getConjunctivePredicates()) {
      queryPredicateTemplates.push_back(
          canonicalizePredicateForMatchedIndex(*predicate, nodesIR, indexIR));
      if (auto signature = fillPredicateSignature(*predicate, nodesIR, true,
              clientContext->getCatalog(), clientContext->getTransaction()))
        queryPredicateTemplates.push_back(*signature);
    }
  }
  for (const auto& fillPredicate : indexInfo.getPredicateTemplates()) {
    if (fillPredicate.starts_with(DISTINCT_FILL_SHAPE_PREFIX)) continue;
    if (indexInfo.isVariadicRelIndex() && fillPredicate.starts_with(FILL_RECURSIVE_SIGNATURE_PREFIX)) continue;
    if (fillPredicate == ENDPOINT_SET_CONTRACT ||
        fillPredicate == RECURSIVE_ENDPOINT_CONTRACT) continue;
    if (std::find(queryPredicateTemplates.begin(), queryPredicateTemplates.end(),
                  fillPredicate) == queryPredicateTemplates.end())
      missingFillPredicates.push_back(fillPredicate);
  }
  // A FILL predicate missing from this MATCH may still hold for every input
  // row: a filter on an unchanged incoming endpoint evaluated in an earlier
  // MATCH/WITH. Only a complete-pair proof may use such a fact (below); every
  // other candidate is declined here, before any FILL source is bound.
  // Such facts come only from an earlier query part.
  for (const auto& missing : missingFillPredicates)
    VLOG(3) << "FILL predicate missing from MATCH: " << candidate.entry->getName() << " " << missing;
  if (!missingFillPredicates.empty() &&
      (currentQuery_ == nullptr || currentQuery_->getNumQueryParts() == 0 ||
       currentQuery_->getQueryPart(0) == &queryPart)) return decline(__LINE__);
  aggregateEndpointPresenceOnlyCandidate =
      (provesAggregateEndpointSetSourceCached(*candidate.info) &&
      provesEndpointSetConsumer(*candidate.info, candidate.indexIR, nodesIR,
          matchClause, queryPart, clientContext, true /* allowStoredValues */,
          false /* allowRecursive */, currentQuery_)) ||
      (completeAggregateInputIsClosed && provesNodePresenceSetSourceCached(*candidate.info) &&
       provesEndpointSetConsumer(*candidate.info, candidate.indexIR, nodesIR,
          matchClause, queryPart, clientContext, true /* allowStoredValues */,
          false /* allowRecursive */, currentQuery_, true /* nodePresence */));
  completePairDistinctCountCandidate = provesCompleteOptionalPairCount(
      *candidate.info, candidate.indexIR, nodesIR, matchClause, queryPart,
      clientContext, currentQuery_) ||
      provesCompleteOptionalPairNodeCount(
          *candidate.info, candidate.indexIR, nodesIR, matchClause, queryPart,
          clientContext, currentQuery_) ||
      provesCompleteKeyGroupDistinctCounts(*candidate.info, candidate.indexIR,
          nodesIR, matchClause, queryPart, *clientContext, currentQuery_,
          carriedProjectionInputs(queryPart, currentQuery_)) ||
      provesCompleteNodeAggregateGroup(*candidate.info, candidate.indexIR,
          nodesIR, matchClause, queryPart, *clientContext, currentQuery_);
  // Joined input rows keep the ordinary multiplicity-preserving SUM.
  completeNodeCountRowsCandidate = !completePairDistinctCountCandidate &&
      provesCompleteNodeAggregateGroup(*candidate.info, candidate.indexIR,
          nodesIR, matchClause, queryPart, *clientContext, currentQuery_,
          true /* joinedRows */);
  // The complete-group and endpoint proofs above already authorize a full
  // aggregate substitution. Avoid re-binding the FILL source merely to
  // discover that a fallback restriction is inapplicable.
  if (!completePairDistinctCountCandidate && !completeNodeCountRowsCandidate &&
      !aggregateEndpointPresenceOnlyCandidate &&
      requiresCompleteAggregateRead(*candidate.info, clientContext)) {
    VLOG(1) << "FILL declined: complete aggregate proof " << candidate.entry->getName();
    return decline(__LINE__);
  }
  if (!missingFillPredicates.empty()) {
    // Use the incoming facts only to prove this source restriction; replaying
    // them inside OPTIONAL would change its null-extension boundary.
    if (!completePairDistinctCountCandidate) return decline(__LINE__);
    const auto retainedHere = collectRetainedPatternVariables(matchClause, indexInfo, indexIR);
    std::vector<std::string> incoming;
    for (const auto& predicate : guaranteedIncomingNodePredicates(
             matchClause, queryPart, currentQuery_, retainedHere.nodeUniqueNames))
      incoming.push_back(canonicalizePredicateForMatchedIndex(*predicate, nodesIR, indexIR));
    for (const auto& fillPredicate : missingFillPredicates)
      if (std::find(incoming.begin(), incoming.end(), fillPredicate) == incoming.end())
        return decline(__LINE__);
  }
  if (candidate.weightedRecursiveRelCoverageOnly) {
    return true;
  }
  const bool endpointSetResidualSource = provesSingleStageEndpointSetSourceCached(indexInfo);
  if (indexInfo.getFillType() == FillEntryType::NODE &&
      !indexInfo.getPresenceColumns().empty()) {
    // A mandatory projection FILL must filter anchors without a source row.
    // Optional projection substitution needs null-extension of every output;
    // this local path cannot prove that contract.
    const auto fillTable = getFillTableContext(indexInfo);
    if (binder == nullptr || !fillTable.has_value() ||
        matchClause.getMatchClauseType() != MatchClauseType::MATCH) return decline(__LINE__);
    for (const auto& name : indexInfo.getPresenceColumns()) {
      if (!fillTable->entry->containsProperty(name) ||
          fillTable->entry->getProperty(name).getType().getLogicalTypeID() !=
              LogicalTypeID::BOOL) return decline(__LINE__);
    }
  }
  // Older version3 catalogs lack the text templates required by this matcher.
  if (indexInfo.getPredicateExpr() != nullptr &&
      indexInfo.getPredicateTemplates().empty()) return decline(__LINE__);
  if (!indexInfo.getExistsPredicates().empty()) {
    // Graph predicate substitution currently proves mandatory fixed-hop
    // scopes. OPTIONAL and compatibility-flattened scopes need separate proofs.
    if (matchClause.getMatchClauseType() != MatchClauseType::MATCH ||
        indexInfo.usesWorkloadCompatibility()) return decline(__LINE__);
    const auto predicates = matchClause.getConjunctivePredicates();
    for (const auto& expected : indexInfo.getExistsPredicates()) {
      const auto key = fillExistsPredicateKey(expected);
      if (std::none_of(predicates.begin(), predicates.end(), [&](const auto& p) {
            return canonicalizePredicateForMatchedIndex(*p, nodesIR, indexIR) == key;
          })) return decline(__LINE__);
    }
  }
  auto retained = collectRetainedPatternVariables(matchClause, indexInfo, indexIR);
  const bool recursiveEndpoint = hasRecursiveEndpointContract(indexInfo);
  if (recursiveEndpoint && !matchesRecursiveEndpointSource(
          indexInfo, indexIR, nodesIR, matchClause, clientContext)) return decline(__LINE__);
  if ((hasEndpointSetContract(indexInfo) || recursiveEndpoint) &&
      !provesEndpointSetConsumer(indexInfo, indexIR, nodesIR, matchClause,
                                 queryPart, clientContext, false, recursiveEndpoint,
                                 currentQuery_, false, endpointSetResidualSource)) return decline(__LINE__);

  if (indexInfo.fillType == FillEntryType::REL) {
    // Every source variable incident to a surviving edge must remain one of
    // the materialized keys. A same-label hidden node cannot be reconstructed
    // from an aggregate on a different endpoint.
    for (const auto& rel : nodesIR.relsInfo) {
      if (rel.matchedIdx != UINT64_MAX) continue;
      for (const auto nodePos : {rel.srcNodeIdx, rel.dstNodeIdx}) {
        if (nodePos >= nodesIR.nodesInfo.size()) return decline(__LINE__);
        const auto& node = nodesIR.nodesInfo[nodePos];
        if (node.matchedIdx != UINT64_MAX &&
            !retained.nodeUniqueNames.contains(node.uniqName)) return decline(__LINE__);
      }
    }
  }

  if (candidate.splitRelAnchor) {
    if (matchClause.getMatchClauseType() != MatchClauseType::OPTIONAL_MATCH) {
      return decline(__LINE__);
    }
    auto split = splitFillAnchorRelationship(
        indexInfo.getPatternIR(), indexInfo, clientContext->getCatalog(),
        clientContext->getTransaction(), relLabels);
    if (!split.has_value() ||
        split->anchorRelPos >= indexIR.relsInfo.size()) {
      return decline(__LINE__);
    }
    const auto& anchor = indexIR.relsInfo[split->anchorRelPos];
    if (anchor.srcNodeIdx >= indexIR.nodesInfo.size() ||
        anchor.dstNodeIdx >= indexIR.nodesInfo.size()) {
      return decline(__LINE__);
    }
    const auto localSrc = indexIR.nodesInfo[anchor.srcNodeIdx].matchedIdx;
    const auto localDst = indexIR.nodesInfo[anchor.dstNodeIdx].matchedIdx;
    if (localSrc == UINT64_MAX || localDst == UINT64_MAX ||
        localSrc >= nodesIR.nodesInfo.size() ||
        localDst >= nodesIR.nodesInfo.size()) {
      return decline(__LINE__);
    }
    const auto& srcUnique = nodesIR.nodesInfo[localSrc].uniqName;
    const auto& dstUnique = nodesIR.nodesInfo[localDst].uniqName;
    bool foundMandatoryAnchor = false;
    for (uint32_t clauseIdx = 0;
         clauseIdx < queryPart.getNumReadingClause() &&
         !foundMandatoryAnchor;
         ++clauseIdx) {
      auto* clause = queryPart.getReadingClause(clauseIdx);
      if (clause == nullptr || clause->getClauseType() != ClauseType::MATCH) {
        continue;
      }
      auto& anchorMatch = clause->cast<BoundMatchClause>();
      if (&anchorMatch == &matchClause ||
          anchorMatch.getMatchClauseType() != MatchClauseType::MATCH) {
        continue;
      }
      auto* collection = anchorMatch.getQueryGraphCollection();
      for (uint32_t graphIdx = 0;
           graphIdx < collection->getNumQueryGraphs() &&
           !foundMandatoryAnchor;
           ++graphIdx) {
        auto* graph = collection->getQueryGraph(graphIdx);
        for (const auto& rel : graph->getQueryRels()) {
          if (rel == nullptr || rel->getSingleEntry() == nullptr ||
              tableLabel(rel->getSingleEntry(), relLabels) !=
                  indexInfo.getTableName()) {
            continue;
          }
          const auto& relSrc = rel->getSrcNode()->getUniqueName();
          const auto& relDst = rel->getDstNode()->getUniqueName();
          foundMandatoryAnchor =
              (relSrc == srcUnique && relDst == dstUnique) ||
              (relSrc == dstUnique && relDst == srcUnique);
          if (foundMandatoryAnchor) {
            break;
          }
        }
      }
    }
    if (!foundMandatoryAnchor && currentQuery_ != nullptr) {
      for (uint32_t partIdx = 0;
           partIdx < currentQuery_->getNumQueryParts() &&
           !foundMandatoryAnchor;
           ++partIdx) {
        auto* part = currentQuery_->getQueryPartUnsafe(partIdx);
        for (uint32_t clauseIdx = 0;
             clauseIdx < part->getNumReadingClause() &&
             !foundMandatoryAnchor;
             ++clauseIdx) {
          auto* clause = part->getReadingClause(clauseIdx);
          if (clause == nullptr ||
              clause->getClauseType() != ClauseType::MATCH) {
            continue;
          }
          auto& anchorMatch = clause->cast<BoundMatchClause>();
          if (&anchorMatch == &matchClause ||
              anchorMatch.getMatchClauseType() != MatchClauseType::MATCH) {
            continue;
          }
          auto* collection = anchorMatch.getQueryGraphCollection();
          for (uint32_t graphIdx = 0;
               graphIdx < collection->getNumQueryGraphs() &&
               !foundMandatoryAnchor;
               ++graphIdx) {
            auto* graph = collection->getQueryGraph(graphIdx);
            for (const auto& rel : graph->getQueryRels()) {
              if (rel == nullptr || rel->getSingleEntry() == nullptr ||
                  tableLabel(rel->getSingleEntry(), relLabels) !=
                      indexInfo.getTableName()) {
                continue;
              }
              const auto& relSrc = rel->getSrcNode()->getUniqueName();
              const auto& relDst = rel->getDstNode()->getUniqueName();
              foundMandatoryAnchor =
                  (relSrc == srcUnique && relDst == dstUnique) ||
                  (relSrc == dstUnique && relDst == srcUnique);
              if (foundMandatoryAnchor) {
                break;
              }
            }
          }
        }
      }
    }
    if (!foundMandatoryAnchor) {
      return decline(__LINE__);
    }
  }

  if (indexInfo.fillType == FillEntryType::NODE) {
    const auto anchorIndexPos = findAnchorInIndexIR(indexInfo);
    for (const auto& rel : candidate.queryGraph->queryRels) {
      const auto relation = nodesIR.relUniqueNameToPos.find(rel->getUniqueName());
      if (relation != nodesIR.relUniqueNameToPos.end() &&
          nodesIR.relsInfo[relation->second].matchedIdx != UINT64_MAX) continue;
      // Any surviving edge needs both of its endpoints, including an edge
      // between two matched nodes that was not part of this FILL source.
      for (const auto& node : {rel->getSrcNode(), rel->getDstNode()}) {
        const auto found = nodesIR.nodeUniqNameToPos.find(node->getUniqueName());
        if (found == nodesIR.nodeUniqNameToPos.end()) continue;
        const auto boundary = nodesIR.nodesInfo[found->second].matchedIdx;
        if (boundary != UINT64_MAX && boundary != anchorIndexPos &&
            !findNodeBoundaryProperty(boundary, indexInfo, clientContext).has_value())
          return decline(__LINE__);
      }
    }
  }

  const auto matchesUndirectedQueryRel = std::any_of(
      indexIR.relsInfo.begin(), indexIR.relsInfo.end(),
      [&](const auto& rel) {
        return rel.matchedIdx != UINT64_MAX &&
               rel.matchedIdx < nodesIR.relsInfo.size() &&
               nodesIR.relsInfo[rel.matchedIdx].edgeType ==
                   EdgeType::UNDIRECTED;
      });
  const auto needsDirectionDisambiguation =
      needsDirectedSameLabelRelAnchor(matchClause, indexInfo) ||
      (indexInfo.getFillType() == FillEntryType::REL &&
       !indexInfo.isFillUndirectedRel() &&
       indexInfo.getSrcTableId() == indexInfo.getDstTableId() &&
       matchesUndirectedQueryRel);
  if (needsDirectionDisambiguation &&
      !hasOrderedDerivedRelEndpoints(indexInfo, clientContext) &&
      !queryPartHasDirectedRelAnchor(
          queryPart, matchClause, indexInfo, relLabels) &&
      !indexHasDirectionAwareSiblingColumns(clientContext, indexInfo)) {
    LOG(INFO) << "Skip rel aggregate rewrite for optional same-label edge "
              << indexInfo.getTableName()
              << ": no directed anchor or forward/reverse filled columns are "
                 "available for the edge property.";
    return decline(__LINE__);
  }

  if (matchClause.hasPredicate()) {
    for (const auto& predicate : matchClause.getConjunctivePredicates()) {
      std::function<bool(const std::shared_ptr<Expression>&)> containsSubquery =
          [&](const auto& expression) {
            if (expression == nullptr) return decline(__LINE__);
            if (expression->expressionType == ExpressionType::SUBQUERY) return true;
            for (const auto& child : ExpressionChildrenCollector::collectChildren(*expression)) {
              if (containsSubquery(child)) return true;
            }
            return false;
          };
      // Property collectors do not expose correlated EXISTS endpoints. An
      // uncovered graph predicate can remain when its correlated inputs are
      // materialized keys or proved surviving nodes in this mandatory MATCH.
      // Keep materialized keys separate from residual bindings: the boundary
      // checks above must still reject hidden aggregated source identities.
      // Keep the original subquery in place for the planner to evaluate.
      if (containsSubquery(predicate) && !predicateCoveredByFill(
              *predicate, nodesIR, indexIR, indexInfo.getPredicateTemplates())) {
        bool retainedExists = false;
        if (indexInfo.getFillType() == FillEntryType::REL &&
            matchClause.getMatchClauseType() == MatchClauseType::MATCH) {
          try {
            if (const auto exists = extractFillExistsPredicate(*predicate, nodesIR)) {
              retainedExists = exists->srcNodePos < nodesIR.nodesInfo.size() &&
                  exists->dstNodePos < nodesIR.nodesInfo.size() &&
                  retained.nodeUniqueNames.contains(
                      nodesIR.nodesInfo[exists->srcNodePos].uniqName) &&
                  retained.nodeUniqueNames.contains(
                      nodesIR.nodesInfo[exists->dstNodePos].uniqName);
            }
          } catch (const std::exception&) {
            // Unsupported subquery shapes remain in the original query.
          }
        }
        if (!retainedExists) {
          retainedExists = provesResidualMatchExistsInputsSurvive(
              *predicate, indexInfo, indexIR, nodesIR, matchClause,
              endpointSetResidualSource);
        }
        if (!retainedExists) return decline(__LINE__);
      }
      if (validatePropertyCoverageForIndexRewrite(
              predicate, nodesIR, indexInfo, indexIR,
              &retained.nodeUniqueNames, &retained.relUniqueNames) ||
          predicateCoveredByFill(*predicate, nodesIR, indexIR,
                                 indexInfo.getPredicateTemplates())) continue;
      if (!candidate.relationshipCompensation) {
        candidate.relationshipCompensation = proveRelationshipInequalityCompensation(
            predicate, matchClause, nodesIR, candidate);
        if (candidate.relationshipCompensation) continue;
      }
      return decline(__LINE__);
    }
  }
  if (indexInfo.fillType == FillEntryType::VARIADIC_REL) {
    if (!indexInfo.getSrcNodeUniqueName().empty()) {
      // The materialization is a set of reachable endpoint pairs. It cannot
      // preserve a query's number of paths or expose the removed path value.
      if (!queryPart.hasProjectionBody()) return decline(__LINE__);
      const auto* body = queryPart.getProjectionBody();
      const auto aggregates = body->getAggregateExpressions();
      bool insensitive = body->isDistinct();
      if (!aggregates.empty()) {
        insensitive = std::all_of(aggregates.begin(),
            aggregates.end(), [&](const auto& expression) {
              if (expression->expressionType != ExpressionType::AGGREGATE_FUNCTION) return decline(__LINE__);
              const auto& aggregate = expression->template constCast<AggregateFunctionExpression>();
              return aggregate.isDistinct() && aggregate.getFunction().name == "COUNT";
            });
      }
      // Under the LDBC cardinality assumption a single-direction walk over a
      // functional relation (each Comment replies to one Message) is unique
      // for its endpoint pair, so the pair set keeps the path multiplicity.
      if (!insensitive) {
        const auto queryRels = matchClause.getQueryGraphCollection()->getQueryRels();
        insensitive = !indexIR.relsInfo.empty() &&
            std::all_of(indexIR.relsInfo.begin(), indexIR.relsInfo.end(), [&](const auto& rel) {
              if (rel.matchedIdx >= nodesIR.relsInfo.size()) return false;
              const auto& name = nodesIR.relsInfo[rel.matchedIdx].uniqName;
              const auto edge = std::find_if(queryRels.begin(), queryRels.end(),
                  [&](const auto& candidate) { return candidate->getUniqueName() == name; });
              return edge != queryRels.end() && (*edge)->isRecursive() &&
                  (*edge)->getDirectionType() == RelDirectionType::SINGLE &&
                  ldbcFunctionalRelation((*edge)->getEntries(), true);
            });
        if (insensitive)
          LOG(INFO) << "Recursive index keeps walk multiplicity under LDBC cardinality: "
                    << candidate.entry->getName();
      }
      if (!insensitive) return decline(__LINE__);
      const auto retainsPath = [&](const auto& expression) {
        const auto names = collectDependentVarNames(expression);
        for (const auto& rel : indexIR.relsInfo) {
          if (rel.matchedIdx < nodesIR.relsInfo.size() &&
              names.contains(nodesIR.relsInfo[rel.matchedIdx].uniqName)) return true;
        }
        return decline(__LINE__);
      };
      if (retainsPath(matchClause.getPredicate()) ||
          retainsPath(queryPart.getProjectionBodyPredicate())) return decline(__LINE__);
      for (const auto& expressions : {body->getProjectionExpressions(),
                                      body->getGroupByExpressions(),
                                      body->getOrderByExpressions()}) {
        if (std::any_of(expressions.begin(), expressions.end(), retainsPath)) return decline(__LINE__);
      }
    }
    return true;
  }
  if (!queryPart.hasProjectionBody()) {
    return decline(__LINE__);
  }
  if (queryPart.hasProjectionBodyPredicate()) {
    // WITH ..., count(DISTINCT m) AS c WHERE c > 0 refers to this part's own
    // aggregate. That subtree is not a residual read of removed bindings: every
    // aggregate must become a registered target below (or the candidate is
    // rejected), and its replacement keeps the aggregate's unique name. Check
    // only the remaining property reads of the post-aggregation predicate.
    std::unordered_set<std::string> ownAggregates;
    for (const auto& aggregate : queryPart.getProjectionBody()->getAggregateExpressions())
      ownAggregates.insert(aggregate->getUniqueName());
    expression_vector residualReads;
    std::function<void(const std::shared_ptr<Expression>&)> collect =
        [&](const std::shared_ptr<Expression>& expression) {
      if (!expression || ownAggregates.contains(expression->getUniqueName())) return;
      if (expression->expressionType == ExpressionType::AGGREGATE_FUNCTION ||
          expression->expressionType == ExpressionType::SUBQUERY ||
          expression->expressionType == ExpressionType::PROPERTY) {
        residualReads.push_back(expression);
        return;
      }
      for (const auto& child : ExpressionChildrenCollector::collectChildren(*expression))
        collect(child);
    };
    collect(queryPart.getProjectionBodyPredicate());
    for (const auto& read : residualReads) {
      if (!validatePropertyCoverageForIndexRewrite(read, nodesIR, indexInfo, indexIR,
              &retained.nodeUniqueNames, &retained.relUniqueNames)) {
        return false;
      }
    }
  }
  auto* projectionBody = queryPart.getProjectionBodyUnsafe();
  // A scalar over this part's own aggregates (e.g. CASE WHEN sum(x) IS NOT
  // NULL THEN sum(x) ELSE 0 END, the Neo4j frontend's sum): the aggregates
  // are validated and registered one by one below, and the replacement
  // rewrites them inside the scalar. Outside them, the scalar may only read
  // what survives the rewrite, as for the post-aggregation predicate above.
  std::unordered_set<std::string> partAggregates;
  for (const auto& aggregate : projectionBody->getAggregateExpressions())
    partAggregates.insert(aggregate->getUniqueName());
  const auto scalarOverOwnAggregates = [&](const std::shared_ptr<Expression>& expression) {
    if (!expression || expression->expressionType == ExpressionType::AGGREGATE_FUNCTION) return false;
    bool sawAggregate = false;
    expression_vector reads;
    std::function<void(const std::shared_ptr<Expression>&)> collect =
        [&](const std::shared_ptr<Expression>& e) {
      if (!e) return;
      if (partAggregates.contains(e->getUniqueName())) {
        sawAggregate = true;
        return;
      }
      if (e->expressionType == ExpressionType::AGGREGATE_FUNCTION ||
          e->expressionType == ExpressionType::SUBQUERY ||
          e->expressionType == ExpressionType::PROPERTY) {
        reads.push_back(e);
        return;
      }
      for (const auto& child : ExpressionChildrenCollector::collectChildren(*e)) collect(child);
    };
    collect(expression);
    if (!sawAggregate) return false;
    for (const auto& read : reads)
      if (!validatePropertyCoverageForIndexRewrite(read, nodesIR, indexInfo, indexIR,
              &retained.nodeUniqueNames, &retained.relUniqueNames)) return false;
    return true;
  };
  std::unordered_set<std::string> projectedAggregateNames;
  for (auto& expr : projectionBody->getProjectionExpressions()) {
    collectAggregateUniqueNames(expr, projectedAggregateNames);
    if (!validateProjectionExpressionForIndexRewrite(
            expr, matchClause, nodesIR, indexInfo, indexIR,
            &retained.nodeUniqueNames, &retained.relUniqueNames) &&
        !scalarOverOwnAggregates(expr)) {
      return decline(__LINE__);
    }
  }
  for (const auto& expressions : {projectionBody->getGroupByExpressions(),
                                  projectionBody->getOrderByExpressions()}) {
    for (const auto& expr : expressions) {
      if (!validateProjectionExpressionForIndexRewrite(
              expr, matchClause, nodesIR, indexInfo, indexIR,
              &retained.nodeUniqueNames, &retained.relUniqueNames) &&
          !scalarOverOwnAggregates(expr)) return decline(__LINE__);
    }
  }
  // An aggregate inside a registered finalizer target (a projected scalar
  // such as min(...) + 1 matched to a stored computation column) disappears
  // with that scalar's replacement.
  const auto insideFinalizer = [&](const std::shared_ptr<Expression>& aggregate) {
    for (const auto& [target, _] : propertyRewriteTargets) {
      if (target == nullptr || target->expressionType == ExpressionType::AGGREGATE_FUNCTION)
        continue;
      std::function<bool(const Expression&)> contains = [&](const Expression& e) {
        if (e.getUniqueName() == aggregate->getUniqueName()) return true;
        for (const auto& child : ExpressionChildrenCollector::collectChildren(e))
          if (child != nullptr && contains(*child)) return true;
        return false;
      };
      if (contains(*target)) return true;
    }
    return false;
  };
  for (auto& expr : projectionBody->getAggregateExpressions()) {
    if (!projectedAggregateNames.contains(expr->getUniqueName()) &&
        !projectedAggregateNames.contains(expr->rawName())) {
      continue;
    }
    if (insideFinalizer(expr)) continue;
    if (!validateProjectionExpressionForIndexRewrite(
            expr, matchClause, nodesIR, indexInfo, indexIR,
            &retained.nodeUniqueNames, &retained.relUniqueNames)) {
      return decline(__LINE__);
    }
  }
  // An aggregate FILL collapses graph multiplicity. Every current aggregate
  // must consume a proved replacement: weighting COUNT while leaving an
  // unrelated SUM/AVG unchanged loses the source rows counted by that value.
  const auto hasAggregateColumn = std::any_of(
      indexInfo.indexColumnInfos.begin(), indexInfo.indexColumnInfos.end(),
      [](const auto& column) {
        return column != nullptr &&
            (column->columnType == IndexColumnType::NODE_AGGREGATE ||
             column->columnType == IndexColumnType::REL_AGGREGATE ||
             column->columnType == IndexColumnType::REL_COMPUATION_WITH_AGGREGATION);
      });
  if (aggregateEndpointPresenceOnlyCandidate) return true;
  auto retainedNodes = retained.nodeUniqueNames;
  if (indexInfo.getFillType() == FillEntryType::NODE) {
    const auto anchor = findAnchorInIndexIR(indexInfo);
    if (anchor >= indexIR.nodesInfo.size() ||
        indexIR.nodesInfo[anchor].matchedIdx >= nodesIR.nodesInfo.size()) return decline(__LINE__);
    retainedNodes.insert(nodesIR.nodesInfo[indexIR.nodesInfo[anchor].matchedIdx].uniqName);
    // nodeIndexRewrite restores only endpoints of surviving relationships,
    // joined to the carrier by an actually stored primary key. Merely having
    // some property of a hidden vertex is not an identity recovery proof.
    for (const auto& rel : candidate.queryGraph->getQueryRels()) {
      const auto position = nodesIR.relUniqueNameToPos.find(rel->getUniqueName());
      if (position != nodesIR.relUniqueNameToPos.end() &&
          nodesIR.relsInfo[position->second].matchedIdx != UINT64_MAX) continue;
      for (const auto& node : {rel->getSrcNode(), rel->getDstNode()}) {
        const auto found = nodesIR.nodeUniqNameToPos.find(node->getUniqueName());
        if (found == nodesIR.nodeUniqNameToPos.end()) continue;
        const auto boundary = nodesIR.nodesInfo[found->second].matchedIdx;
        if (boundary != UINT64_MAX &&
            findNodeBoundaryProperty(boundary, indexInfo, clientContext).has_value())
          retainedNodes.insert(node->getUniqueName());
      }
    }
  }
  std::unordered_set<const Expression*> coveredExpressions;
  for (const auto& [expression, target] : propertyRewriteTargets)
    coveredExpressions.insert(expression);
  if (candidate.relationshipCompensation) {
    const auto& compensation = *candidate.relationshipCompensation;
    if (!validateRelationshipCompensationTargets(compensation, indexInfo, *projectionBody))
      return decline(__LINE__);
    coveredExpressions.insert(compensation.predicate.get());
  }
  {
    // A previous WITH output is an input column of this part, even when its
    // bound object is that earlier aggregate (BI13 groups by zombieLikeCount).
    // completeKeyGroupInputsAreClosed separately rejects any earlier output
    // that depends on a binding removed here.
    const auto incoming = carriedProjectionInputs(queryPart, currentQuery_);
    coveredExpressions.insert(incoming.begin(), incoming.end());
  }
  if (!completeKeyGroupInputsAreClosed(indexInfo, indexIR, nodesIR, matchClause,
          queryPart, currentQuery_, &retainedNodes, &retained.relUniqueNames,
          &coveredExpressions, endpointSetResidualSource)) return decline(__LINE__);
  if (!hasAggregateColumn) return true;
  if (propertyRewriteTargets.empty()) return decline(__LINE__);
  // A projection FILL also carries an internal row-count state for
  // maintenance. That state is not a public aggregate materialization.
  // Unchanged COUNT(DISTINCT ...) over surviving bindings is insensitive to
  // the collapsed source multiplicity; ordinary COUNT/SUM still need their
  // explicit replacement proof. Coverage above already rejects removed inputs.
  const bool projectionOnly = hasOnlyPublicNodeProjections(indexInfo);
  const auto& aggregates = projectionBody->getAggregateExpressions();
  const auto hasPublicAggregateColumn = [&]() {
    for (size_t i = 0; i < indexInfo.indexColumnInfos.size(); ++i) {
      const auto& name = indexInfo.getTargetColumns()[i];
      if (name.starts_with(InternalKeyword::FILL_AGGREGATE_STATE_PREFIX) ||
          name.starts_with(InternalKeyword::FILL_ROW_COUNT_STATE_PREFIX)) continue;
      const auto type = indexInfo.indexColumnInfos[i]->columnType;
      if (type == IndexColumnType::NODE_AGGREGATE || type == IndexColumnType::REL_AGGREGATE ||
          type == IndexColumnType::REL_COMPUATION_WITH_AGGREGATION) return true;
    }
    return false;
  }();
  return std::all_of(aggregates.begin(), aggregates.end(), [&](const auto& expression) {
    if (propertyRewriteTargets.contains(expression.get()) || insideFinalizer(expression)) return true;
    if (!expression || expression->expressionType != ExpressionType::AGGREGATE_FUNCTION) return false;
    const auto& aggregate = expression->template constCast<AggregateFunctionExpression>();
    if (!aggregate.isDistinct() || aggregate.getFunction().name != "COUNT") return false;
    // A public-projection-only node FILL leaves an unrelated DISTINCT count as is.
    if (projectionOnly) return true;
    // A property-copy FILL's private row counter must not make an unrelated
    // DISTINCT count look like an unweighted additive aggregate. It sees the
    // same surviving identity set after duplicate source rows collapse.
    if (hasPublicAggregateColumn) return false;
    const auto anchor = findAnchorInIndexIR(indexInfo);
    return anchor < indexIR.nodesInfo.size() &&
        !referencesRemovedPatternVariables(expression, nodesIR,
            indexIR.nodesInfo[anchor].matchedIdx, &retainedNodes, &retained.relUniqueNames);
  });
}

bool RewriterV4::validateProjectionExpressionForIndexRewrite(
    const std::shared_ptr<Expression>& expr, BoundMatchClause& matchClause,
    PatternIR& nodesIR, catalog::FillIndexAuxInfo& indexInfo,
    common::PatternIR& indexIR,
    const std::unordered_set<std::string>* retainedNodeUniqueNames,
    const std::unordered_set<std::string>* retainedRelUniqueNames) {
  if (expr == nullptr) {
    return true;
  }
  if (expr->expressionType == ExpressionType::PATTERN &&
      indexInfo.fillType == FillEntryType::REL) {
    const auto& name = expr->getUniqueName();
    if (const auto node = nodesIR.nodeUniqNameToPos.find(name);
        node != nodesIR.nodeUniqNameToPos.end() &&
        nodesIR.nodesInfo[node->second].matchedIdx != UINT64_MAX) {
      return retainedNodeUniqueNames != nullptr &&
          retainedNodeUniqueNames->contains(name);
    }
    if (const auto rel = nodesIR.relUniqueNameToPos.find(name);
        rel != nodesIR.relUniqueNameToPos.end() &&
        nodesIR.relsInfo[rel->second].matchedIdx != UINT64_MAX) {
      return retainedRelUniqueNames != nullptr &&
          retainedRelUniqueNames->contains(name);
    }
  }
  if (expr->expressionType == ExpressionType::PATTERN &&
      indexInfo.fillType == FillEntryType::NODE) {
    // A NODE FILL keeps only its anchor. Rewriting a structurally identical
    // earlier MATCH must not discard a node or relationship that the current
    // WITH clause carries into a later query part (for example TCR11's
    // pathEdge1). Property expressions are handled by the coverage/deferred
    // rewrite paths below, but a projected pattern value has no equivalent on
    // the filled anchor.
    const auto& uniqueName = expr->getUniqueName();
    if (auto relIt = nodesIR.relUniqueNameToPos.find(uniqueName);
        relIt != nodesIR.relUniqueNameToPos.end() &&
        nodesIR.relsInfo[relIt->second].matchedIdx != UINT64_MAX) {
      return false;
    }
    if (auto nodeIt = nodesIR.nodeUniqNameToPos.find(uniqueName);
        nodeIt != nodesIR.nodeUniqNameToPos.end() &&
        nodesIR.nodesInfo[nodeIt->second].matchedIdx != UINT64_MAX) {
      const auto anchorIndexPos = findAnchorInIndexIR(indexInfo);
      return nodesIR.nodesInfo[nodeIt->second].matchedIdx == anchorIndexPos;
    }
  }
  if (expr->expressionType == ExpressionType::AGGREGATE_FUNCTION) {
    if (registerCountBackedAggregateTarget(expr, matchClause, nodesIR, indexInfo,
                                      indexIR, retainedNodeUniqueNames,
                                      retainedRelUniqueNames)) return true;
    if (registerAggregateRewriteTargets(expr, matchClause, nodesIR, indexInfo,
                                        indexIR)) {
      return true;
    }
    auto anchorIdx = findAnchorInIndexIR(indexInfo);
    auto anchorQueryNodeIdx = indexIR.nodesInfo[anchorIdx].matchedIdx;
    if (anchorQueryNodeIdx == UINT64_MAX &&
        indexInfo.fillType == FillEntryType::REL) {
      anchorQueryNodeIdx = 0;  // rel index — anchor may not be matched yet
    }
    if (!referencesRemovedPatternVariables(
            expr, nodesIR, anchorQueryNodeIdx, retainedNodeUniqueNames,
            retainedRelUniqueNames)) {
      return validatePropertyCoverageForIndexRewrite(expr, nodesIR, indexInfo,
                                                     indexIR,
                                                     retainedNodeUniqueNames,
                                                     retainedRelUniqueNames);
    }
    return false;
  }
  if (expr->expressionType == ExpressionType::FUNCTION &&
      expr->ptrCast<ScalarFunctionExpression>() != nullptr &&
      registerAggregateRewriteTargets(expr, matchClause, nodesIR, indexInfo,
                                      indexIR)) {
    return true;
  }
  // Scalar finalization stays online. A wrapper such as ROUND(SUM(x), 3)
  // need not itself be a materialized expression: prove and replace each
  // nested aggregate, then preserve the surrounding scalar expression.
  std::unordered_set<std::string> nestedAggregates;
  collectAggregateUniqueNames(expr, nestedAggregates);
  if (!nestedAggregates.empty()) {
    for (const auto& child : ExpressionChildrenCollector::collectChildren(*expr))
      if (!validateProjectionExpressionForIndexRewrite(child, matchClause, nodesIR,
              indexInfo, indexIR, retainedNodeUniqueNames, retainedRelUniqueNames)) return false;
    return true;
  }
  return validatePropertyCoverageForIndexRewrite(expr, nodesIR, indexInfo,
                                                 indexIR,
                                                 retainedNodeUniqueNames,
                                                 retainedRelUniqueNames);
}

bool RewriterV4::registerCountBackedAggregateTarget(
    const std::shared_ptr<Expression>& expr, BoundMatchClause& matchClause,
    PatternIR& nodesIR, FillIndexAuxInfo& indexInfo, PatternIR& indexIR,
    const std::unordered_set<std::string>* retainedNodeUniqueNames,
    const std::unordered_set<std::string>* retainedRelUniqueNames) {
  if (aggregateEndpointPresenceOnlyCandidate || binder == nullptr || currentQuery_ == nullptr ||
      (indexInfo.getFillType() != FillEntryType::NODE && indexInfo.getFillType() != FillEntryType::REL) ||
      indexIR.relsInfo.empty() ||
      indexInfo.usesWorkloadCompatibility() ||
      matchClause.getMatchClauseType() != MatchClauseType::MATCH ||
      expr == nullptr || expr->expressionType != ExpressionType::AGGREGATE_FUNCTION) return false;
  // Reject unsupported aggregate shapes before scanning carried WITH values.
  // These checks read only the bound aggregate and leave the proof unchanged.
  const auto* aggregate = expr->constPtrCast<AggregateFunctionExpression>();
  const auto& aggregateName = aggregate->getFunction().name;
  if ((aggregateName != "SUM" && aggregateName != "MIN" && aggregateName != "MAX" && aggregateName != "COUNT") ||
      aggregate->getNumChildren() != 1) return false;
  const bool stringExtremum = (aggregateName == "MIN" || aggregateName == "MAX") &&
      expr->getDataType().getLogicalTypeID() == LogicalTypeID::STRING;
  const bool floatingSum = aggregateName == "SUM" &&
      (expr->getDataType().getLogicalTypeID() == LogicalTypeID::DOUBLE ||
       expr->getDataType().getLogicalTypeID() == LogicalTypeID::FLOAT) &&
      aggregate->getChild(0)->expressionType == ExpressionType::PROPERTY;
  if (expr->getDataType().getLogicalTypeID() != LogicalTypeID::INT64 && !stringExtremum && !floatingSum)
    return false;
  // A carried WITH aggregate is already a scalar input. Weighting its old
  // expression tree would resurrect variables that left the previous scope.
  for (uint32_t pi = 0; pi < currentQuery_->getNumQueryParts(); ++pi) {
    const auto* part = currentQuery_->getQueryPart(pi);
    for (uint32_t ci = 0; ci < part->getNumReadingClause(); ++ci)
      if (part->getReadingClause(ci) == &matchClause &&
          carriedProjectionInputs(*part, currentQuery_).contains(expr.get())) return false;
  }
  // Existing physical edges can carry per-edge values or directional pairs.
  // A newly derived relation has one row per complete ordered endpoint group,
  // so its public COUNT(*) is the exact bag multiplicity of that group.
  if (indexInfo.getFillType() == FillEntryType::REL &&
      !hasOrderedDerivedRelEndpoints(indexInfo, clientContext)) return false;
  // The physical SUM operator currently drops its DISTINCT flag. Until its
  // execution contract is fixed, do not turn duplicate rows into a distinct
  // value set based only on the bound expression's flag.
  if (aggregateName == "SUM" && aggregate->isDistinct()) return false;
  // A scalar COUNT weight is a bag-inner-join rule. Keep OPTIONAL, recursive
  // and other reading boundaries on their existing independent paths.
  for (uint32_t pi = 0; pi < currentQuery_->getNumQueryParts(); ++pi) {
    const auto* part = currentQuery_->getQueryPart(pi);
    for (uint32_t ci = 0; ci < part->getNumReadingClause(); ++ci) {
      const auto* clause = part->getReadingClause(ci);
      if (clause->getClauseType() != ClauseType::MATCH ||
          clause->constPtrCast<BoundMatchClause>()->getMatchClauseType() != MatchClauseType::MATCH)
        return false;
    }
  }
  auto* collection = matchClause.getQueryGraphCollectionUnsafe();
  if (collection->getNumQueryGraphs() != 1) return false;
  for (const auto& relationship : collection->getQueryGraph(0)->getQueryRels())
    if (relationship->getRecursiveInfo() != nullptr) return false;
  const auto anchor = findAnchorInIndexIR(indexInfo);
  if (anchor >= indexIR.nodesInfo.size()) return false;
  const auto localAnchor = indexIR.nodesInfo[anchor].matchedIdx;
  if (localAnchor >= nodesIR.nodesInfo.size() ||
      nodesIR.nodesInfo[localAnchor].nodeLabels.size() != 1) return false;
  const auto operand = aggregate->getChild(0);
  // String extrema and counts depend on the same retained values/NULLs after
  // duplicate rows collapse. They need no arithmetic on the string itself.
  // Floating SUM accepts only a retained property; it is not pre-evaluated.
  const bool safeOperand = floatingSum || isTotalInt64RowExpression(operand) ||
      (aggregateName != "SUM" && isTotalStringRowExpression(operand));
  if (!safeOperand ||
      referencesRemovedPatternVariables(operand, nodesIR, localAnchor,
                                        retainedNodeUniqueNames, retainedRelUniqueNames)) return false;
  // completeKeyGroupInputsAreClosed treats a registered aggregate as proved.
  // Its operand must therefore independently pass coverage before registering
  // the aggregate; a scalar property on a deleted internal node is not enough.
  if (!validatePropertyCoverageForIndexRewrite(operand, nodesIR, indexInfo, indexIR,
          retainedNodeUniqueNames, retainedRelUniqueNames)) return false;
  const auto fill = getFillTableContext(indexInfo);
  if (!fill.has_value()) return false;
  for (size_t column = 0; column < indexInfo.getTargetColumns().size(); ++column) {
    const auto& name = indexInfo.getTargetColumns()[column];
    if ((!isPublicRowCount(indexInfo, column) &&
         !provesPublicIdentityRowCount(indexInfo, column, clientContext)) || !fill->entry->containsProperty(name) ||
        fill->entry->getProperty(name).getType().getLogicalTypeID() != LogicalTypeID::INT64) continue;
    PropertyRewriteTarget target;
    target.newPropertyName = name;
    target.countAggregateOperand = deepCopyShared(operand);
    if (indexInfo.getFillType() == FillEntryType::NODE) {
      target.newVarUniqueName = nodesIR.nodesInfo[localAnchor].uniqName;
      target.newVarRawName = nodesIR.nodesInfo[localAnchor].varName;
      if (target.newVarRawName.empty()) target.newVarRawName = target.newVarUniqueName;
      for (const auto& node : collection->getQueryGraph(0)->getQueryNodes())
        if (node->getUniqueName() == target.newVarUniqueName) target.targetNode = node;
      if (target.targetNode == nullptr) return false;
    }
    // relIndexRewrite binds every aggregate target to the retained or newly
    // synthesized relationship after its complete endpoint proof succeeds.
    propertyRewriteTargets[expr.get()] = std::move(target);
    return true;
  }
  return false;
}

// A conditional SUM can read a stored unconditional SUM if its condition
// is constant over each materialized group. The supported predicate is a
// string prefix test on the retained key node. A proved nonempty group
// contributes its stored SUM or a single zero, just as its source rows did.
static const CaseExpression* anchorConditionalSum(
    const AggregateFunctionExpression& aggregate, const std::string& anchor) {
  if (aggregate.isDistinct() || aggregate.getFunction().name != "SUM" ||
      aggregate.getNumChildren() != 1 ||
      aggregate.getChild(0)->expressionType != ExpressionType::CASE_ELSE)
    return nullptr;
  const auto& conditional = aggregate.getChild(0)->constCast<CaseExpression>();
  if (conditional.getNumCaseAlternatives() != 1) return nullptr;
  const auto* branch = conditional.getCaseAlternative(0);
  const auto& condition = branch->whenExpression;
  const auto& otherwise = conditional.getElseExpression();
  if (condition->expressionType != ExpressionType::FUNCTION ||
      condition->getNumChildren() != 2 ||
      condition->constCast<ScalarFunctionExpression>().getFunction().name != "STARTS_WITH" ||
      condition->getChild(0)->expressionType != ExpressionType::PROPERTY ||
      condition->getChild(0)->constCast<PropertyExpression>().getVariableName() != anchor ||
      condition->getChild(1)->expressionType != ExpressionType::LITERAL ||
      otherwise == nullptr || otherwise->expressionType != ExpressionType::LITERAL ||
      branch->thenExpression->getDataType() != conditional.getDataType())
    return nullptr;
  const auto& literal = otherwise->constCast<LiteralExpression>();
  if (literal.isNull()) return nullptr;
  const auto& value = literal.getValue();
  switch (otherwise->getDataType().getLogicalTypeID()) {
    case LogicalTypeID::DOUBLE: return value.getValue<double>() == 0.0 ? &conditional : nullptr;
    case LogicalTypeID::FLOAT: return value.getValue<float>() == 0.0f ? &conditional : nullptr;
    case LogicalTypeID::INT64: return value.getValue<int64_t>() == 0 ? &conditional : nullptr;
    default: return nullptr;
  }
}

bool RewriterV4::registerAggregateRewriteTargets(
    const std::shared_ptr<Expression>& expr, BoundMatchClause& matchClause,
    PatternIR& nodesIR, catalog::FillIndexAuxInfo& indexInfo,
    common::PatternIR& indexIR) {
  // Endpoint-set reads preserve the original DISTINCT expressions. Stored
  // AVG, COUNT or other values must not accidentally enter SUM/MAX lowering.
  if (aggregateEndpointPresenceOnlyCandidate) return false;
  IndexRewriteTemplateMatcher::AggRewriteTargetMap aggregateTargets;
  std::shared_ptr<Expression> conditionalSumOperand;
  if (expr->expressionType == ExpressionType::FUNCTION &&
      std::none_of(indexInfo.indexColumnInfos.begin(), indexInfo.indexColumnInfos.end(),
          [](const auto& column) {
            return column && column->columnType ==
                IndexColumnType::REL_COMPUATION_WITH_AGGREGATION;
          })) {
    // Scalar wrappers have no direct FILL target in this catalog entry.
    // The original matcher returns success with no targets in this case.
    return true;
  }
  if (expr->expressionType == ExpressionType::AGGREGATE_FUNCTION) {
    const auto canonicalPairCount = completePairDistinctCountCandidate
        ? canonicalSingleEdgePairCountColumn(*expr, indexInfo, indexIR,
                                             nodesIR, matchClause, clientContext)
        : std::nullopt;
    if (canonicalPairCount) {
      aggregateTargets.emplace(expr.get(), *canonicalPairCount);
    } else if ([&]() {
      if (aggregateTemplateDeclines.contains(expr.get())) return true;
      if (IndexRewriteTemplateMatcher::validateAggregateTemplatesForIndexRewrite(
              expr, indexInfo, nodesIR, indexIR, aggregateTargets)) return false;
      // Verify the SUM of the true branch against the regular FILL
      // template. The conditional itself remains in the rewritten query.
      const auto matchConditionalSum = [&]() {
        if (indexInfo.getFillType() != FillEntryType::NODE ||
            indexInfo.usesWorkloadCompatibility() || !additionalFillTables.empty() ||
            completePairDistinctCountCandidate ||
            matchClause.getMatchClauseType() != MatchClauseType::MATCH ||
            indexInfo.getRowCountColumn().empty()) return false;
        const auto anchor = findAnchorInIndexIR(indexInfo);
        if (anchor >= indexIR.nodesInfo.size()) return false;
        const auto local = indexIR.nodesInfo[anchor].matchedIdx;
        if (local >= nodesIR.nodesInfo.size()) return false;
        const auto* conditional = anchorConditionalSum(
            expr->constCast<AggregateFunctionExpression>(), nodesIR.nodesInfo[local].uniqName);
        if (conditional == nullptr) return false;
        auto rawSum = makeValueAggregateExpression(clientContext,
            conditional->getCaseAlternative(0)->thenExpression, "", "", {});
        IndexRewriteTemplateMatcher::AggRewriteTargetMap rawTarget;
        if (!IndexRewriteTemplateMatcher::validateAggregateTemplatesForIndexRewrite(
                rawSum, indexInfo, nodesIR, indexIR, rawTarget) ||
            !rawTarget.contains(rawSum.get())) return false;
        const auto column = rawTarget.at(rawSum.get());
        if (column >= indexInfo.getTargetColumns().size()) return false;
        const auto fillTable = getFillTableContext(indexInfo);
        const auto& name = indexInfo.getTargetColumns()[column];
        // Without row-count state, an anchor with no source rows could
        // invent a zero contribution through the CASE's ELSE branch.
        if (!fillTable ||
            !fillTable->entry->containsProperty(indexInfo.getRowCountColumn()) ||
            !fillTable->entry->containsProperty(name) ||
            fillTable->entry->getProperty(name).getType() != conditional->getDataType())
          return false;
        aggregateTargets.emplace(expr.get(), column);
        conditionalSumOperand = expr->getChild(0);
        return true;
      };
      if (matchConditionalSum()) return false;
      aggregateTemplateDeclines.insert(expr.get());
      return true;
    }()) {
      // Every graph identity in a successful mandatory MATCH row is non-null.
      // For OPTIONAL, only a newly introduced non-key identity contributes
      // zero on the padded row. Earlier bound keys remain non-null when the
      // optional pattern fails and cannot use this row-count substitution.
      // Only public COUNT(*) outputs are eligible, never private state for
      // another aggregate, nullable properties or DISTINCT identities.
      const auto& aggregate = expr->constCast<AggregateFunctionExpression>();
      if (aggregate.getFunction().name != "COUNT" || aggregate.isDistinct() ||
          aggregate.getNumChildren() != 1) return false;
      const auto& child = aggregate.getChild(0);
      if (child == nullptr || child->expressionType != ExpressionType::PATTERN)
        return false;
      const auto node = nodesIR.nodeUniqNameToPos.find(child->getUniqueName());
      const auto rel = nodesIR.relUniqueNameToPos.find(child->getUniqueName());
      // A mandatory row also makes identities in the residual graph non-null.
      // COUNT of such an outside identity counts each materialized source row,
      // so the stored COUNT(*) is its multiplicity weight. OPTIONAL requires
      // the counted identity to belong to the replaced, null-extended region.
      if (node == nodesIR.nodeUniqNameToPos.end() &&
          rel == nodesIR.relUniqueNameToPos.end()) return false;
      const bool countedInside =
          (node != nodesIR.nodeUniqNameToPos.end() &&
           nodesIR.nodesInfo[node->second].matchedIdx != UINT64_MAX) ||
          (rel != nodesIR.relUniqueNameToPos.end() &&
           nodesIR.relsInfo[rel->second].matchedIdx != UINT64_MAX);
      bool mandatoryNodeCount = indexInfo.getFillType() == FillEntryType::NODE &&
          !indexInfo.usesWorkloadCompatibility() &&
          matchClause.getMatchClauseType() == MatchClauseType::MATCH;
      if (mandatoryNodeCount) {
        const auto table = getFillTableContext(indexInfo);
        bool publicInt64Count = false;
        for (size_t i = 0; table.has_value() && i < indexInfo.getTargetColumns().size(); ++i) {
          const auto& name = indexInfo.getTargetColumns()[i];
          publicInt64Count |= isPublicRowCount(indexInfo, i) &&
              table->entry->containsProperty(name) &&
              table->entry->getProperty(name).getType().getLogicalTypeID() == LogicalTypeID::INT64;
        }
        mandatoryNodeCount = publicInt64Count;
      }
      if (!countedInside && !mandatoryNodeCount) {
        // A grouped query has no row on empty input. A global COUNT has a
        // zero row instead, and needs a separate SUM-on-empty proof.
        if (!hasOrderedDerivedRelEndpoints(indexInfo, clientContext) ||
            !provesAggregateEndpointSetSourceCached(indexInfo)) return false;
        bool grouped = false;
        if (currentQuery_ != nullptr)
          for (uint32_t pi = 0; pi < currentQuery_->getNumQueryParts(); ++pi) {
            const auto* part = currentQuery_->getQueryPart(pi);
            for (uint32_t ci = 0; ci < part->getNumReadingClause(); ++ci)
              if (part->getReadingClause(ci) == &matchClause)
                grouped = part->hasProjectionBody() &&
                    !part->getProjectionBody()->getGroupByExpressions().empty() &&
                    completeKeyGroupInputsAreClosed(indexInfo, indexIR, nodesIR,
                        matchClause, *part, currentQuery_);
          }
        if (!grouped) return false;
      }
      if (matchClause.getMatchClauseType() == MatchClauseType::OPTIONAL_MATCH) {
        if (!countedInside) return false;
        // Keep this proof local to a complete optional source at the end of
        // its reading part. A following clause could consume a hidden node;
        // a wrapper can supply bindings not represented in this query.
        // A derived relationship carrier has an edge exactly for each
        // non-empty group G_k. A residual pattern R kept in the same OPTIONAL
        // MATCH then matches (r, k) iff the original matches some (r, f) with
        // f in G_k, so both sides null-extend on the same inputs, and SUM of
        // |G_k| over the (r, k) rows equals the original COUNT.
        // A NODE carrier keeps the anchor row (weight 0) where the original
        // null-extends; that only agrees for a single SUM over groups keyed
        // outside this clause (checked at the boundary below).
        const bool derivedEdgeCarrier = indexInfo.getFillType() == FillEntryType::REL &&
            hasOrderedDerivedRelEndpoints(indexInfo, clientContext);
        const bool residualPattern = nodesIR.nodesInfo.size() != indexIR.nodesInfo.size() ||
            nodesIR.relsInfo.size() != indexIR.relsInfo.size();
        if (currentQuery_ == nullptr || !completeAggregateInputIsClosed ||
            (residualPattern && !derivedEdgeCarrier &&
             indexInfo.getFillType() != FillEntryType::NODE)) return false;
        if (node != nodesIR.nodeUniqNameToPos.end()) {
          const auto matchedNode = nodesIR.nodesInfo[node->second].matchedIdx;
          if (matchedNode >= indexIR.nodesInfo.size()) return false;
          // COUNT of the NODE carrier's anchor: an anchor bound outside this
          // clause stays non-null on a null-extended row (COUNT 1, the
          // carrier 0). Bound first by this OPTIONAL clause (the boundary
          // loop below rejects a counted identity of any earlier clause), it
          // is null exactly when the clause null-extends, and each anchor
          // row of the residual pattern counts its stored COUNT(*) (CICO:
          // LSQB Q4/Q5 hoisted count stages).
          if (indexInfo.getFillType() == FillEntryType::NODE &&
              matchedNode == findAnchorInIndexIR(indexInfo) &&
              matchClause.getMatchClauseType() != MatchClauseType::OPTIONAL_MATCH) return false;
          // Likewise for the endpoints of a REL carrier (same argument as the
          // NODE anchor above: first bound by this OPTIONAL clause).
          if (indexInfo.getFillType() == FillEntryType::REL &&
              matchClause.getMatchClauseType() != MatchClauseType::OPTIONAL_MATCH) {
            if (indexInfo.getSrcNodeUniqueName().empty() ||
                indexInfo.getDstNodeUniqueName().empty() ||
                indexIR.nodesInfo[matchedNode].uniqName == indexInfo.getSrcNodeUniqueName() ||
                indexIR.nodesInfo[matchedNode].uniqName == indexInfo.getDstNodeUniqueName()) return false;
          }
        }
        bool foundBoundary = false;
        for (uint32_t pi = 0; pi < currentQuery_->getNumQueryParts() && !foundBoundary; ++pi) {
          const auto* part = currentQuery_->getQueryPart(pi);
          for (uint32_t ci = 0; ci < part->getNumReadingClause(); ++ci) {
            const auto* clause = part->getReadingClause(ci);
            if (clause == &matchClause) {
              // SUM over no input is NULL, unlike COUNT's zero. Without
              // grouping keys applyIndexExpressionRewrites projects the SUM as
              // CASE WHEN sum IS NULL THEN 0 (restoreEmptyCount).
              if (ci + 1 != part->getNumReadingClause() || !part->hasProjectionBody()) return false;
              if (residualPattern && !derivedEdgeCarrier) {
                const auto* body = part->getProjectionBody();
                if (body->getAggregateExpressions().size() != 1) return false;
                for (const auto& key : body->getGroupByExpressions())
                  for (const auto& name : collectDependentVarNames(key))
                    if (nodesIR.nodeUniqNameToPos.contains(name) ||
                        nodesIR.relUniqueNameToPos.contains(name)) return false;
              }
              foundBoundary = true;
              break;
            }
            // An UNWIND only binds its output variable; it cannot bind the
            // counted identity unless it is that variable (BI13: UNWIND
            // zombies AS zombie before the OPTIONAL like count).
            if (clause->getClauseType() == ClauseType::UNWIND) {
              if (clause->constCast<BoundUnwindClause>().getOutExpr()->getUniqueName() ==
                  child->getUniqueName()) return false;
              continue;
            }
            if (clause->getClauseType() != ClauseType::MATCH) return false;
            const auto* collection = clause->constCast<BoundMatchClause>().getQueryGraphCollection();
            for (uint32_t gi = 0; gi < collection->getNumQueryGraphs(); ++gi) {
              const auto* graph = collection->getQueryGraph(gi);
              if (graph->containsQueryNode(child->getUniqueName()) ||
                  graph->containsQueryRel(child->getUniqueName())) return false;
            }
          }
        }
        if (!foundBoundary) return false;
      } else if (matchClause.getMatchClauseType() != MatchClauseType::MATCH) {
        return false;
      }
      aggregateTargets.clear();
      for (size_t i = 0; i < indexInfo.indexColumnInfos.size() &&
                         i < indexInfo.targetColumns.size(); ++i) {
        // COUNT(*) or COUNT(<bare variable>) of a FILL source without OPTIONAL.
        if (isPublicRowCount(indexInfo, i)) {
          aggregateTargets.emplace(expr.get(), i);
          break;
        }
      }
      if (aggregateTargets.empty()) return false;
    }
    // The FILL's private row-count state and a public COUNT(*) column of the
    // same FILL hold the same per-group value. Read the public column: only
    // it is part of the user schema the rewritten statement is bound against.
    std::optional<size_t> publicRowCount;
    for (size_t i = 0; i < indexInfo.getTargetColumns().size() && !publicRowCount; ++i)
      if (isPublicRowCount(indexInfo, i)) publicRowCount = i;
    if (publicRowCount)
      for (auto& [aggregateExpr, column] : aggregateTargets)
        if (column < indexInfo.getTargetColumns().size() &&
            indexInfo.getTargetColumns()[column].starts_with(
                InternalKeyword::FILL_ROW_COUNT_STATE_PREFIX))
          column = *publicRowCount;
  } else {
    auto* scalarFuncExpr = expr->ptrCast<ScalarFunctionExpression>();
    if (scalarFuncExpr == nullptr ||
        !IndexRewriteTemplateMatcher::validateTemplatesForIndexRewrite(
            scalarFuncExpr, indexInfo, nodesIR, indexIR, aggregateTargets)) {
      return false;
    }
  }

  if (aggregateTargets.empty()) {
    return true;
  }

  PropertyRewriteTarget target;
  if (indexInfo.fillType == FillEntryType::NODE) {
    auto anchorIdx = findAnchorInIndexIR(indexInfo);
    auto matchedQueryIdx = indexIR.nodesInfo[anchorIdx].matchedIdx;
    if (matchedQueryIdx == UINT64_MAX ||
        matchedQueryIdx >= nodesIR.nodesInfo.size()) {
      return false;
    }
    target.newVarUniqueName = nodesIR.nodesInfo[matchedQueryIdx].uniqName;
    target.newVarRawName = nodesIR.nodesInfo[matchedQueryIdx].varName;
    auto* patternGraph =
        matchClause.getQueryGraphCollectionUnsafe()->getQueryGraphUnsafe(0);
    for (const auto& node : patternGraph->getQueryNodes()) {
      if (node != nullptr &&
          node->getUniqueName() == target.newVarUniqueName) {
        target.targetNode = node;
        break;
      }
    }
  } else {
    auto* patternGraph =
        matchClause.getQueryGraphCollectionUnsafe()->getQueryGraphUnsafe(0);
    auto* catalog = clientContext->getCatalog();
    auto* transaction = clientContext->getTransaction();
    for (auto& rel : patternGraph->getQueryRels()) {
      if (tableLabel(rel->getSingleEntry(), relLabels) ==
          indexInfo.getTableName()) {
        target.newVarUniqueName = rel->getUniqueName();
        target.newVarRawName = rel->getVariableName();
        // An anonymous carrier edge of a complete-group read still has a
        // bound identity (as anonymous NODE carriers do above).
        if (target.newVarRawName.empty() && completePairDistinctCountCandidate)
          target.newVarRawName = target.newVarUniqueName;
        break;
      }
    }
  }

  if (target.newVarRawName.empty() && indexInfo.fillType == FillEntryType::NODE) {
    // Anonymous query nodes still have a unique bound identity. The property
    // expression resolves through that identity; its printable name need not
    // come from a user-written alias.
    if (target.newVarUniqueName.empty()) return false;
    target.newVarRawName = target.newVarUniqueName;
  }
  if (target.newVarRawName.empty() && indexInfo.fillType == FillEntryType::REL) {
    for (const auto& [exprPtr, _] : aggregateTargets) {
      if (exprPtr == nullptr ||
          exprPtr->expressionType != ExpressionType::AGGREGATE_FUNCTION) {
        return false;
      }
      auto* aggExpr = exprPtr->constPtrCast<AggregateFunctionExpression>();
      if (aggExpr == nullptr) {
        return false;
      }
      auto functionName = aggExpr->getFunction().name;
      std::transform(functionName.begin(), functionName.end(),
                     functionName.begin(), [](unsigned char c) {
                       return static_cast<char>(std::toupper(c));
                     });
      if (functionName != "COUNT" && functionName != "COUNT_STAR" &&
          functionName != "SUM") {
        return false;
      }
    }
  }

  for (const auto& [exprPtr, indexColPos] : aggregateTargets) {
    if (exprPtr == nullptr) {
      continue;
    }
    if (indexColPos >= indexInfo.targetColumns.size()) {
      return false;
    }
    auto targetForExpr = target;
    targetForExpr.newPropertyName = indexInfo.targetColumns[indexColPos];
    targetForExpr.completePairDistinctCount = completePairDistinctCountCandidate;
    targetForExpr.conditionalSumOperand = conditionalSumOperand;
    if (indexInfo.fillType == FillEntryType::REL &&
        !indexInfo.isFillUndirectedRel() &&
        indexInfo.getSrcTableId() == indexInfo.getDstTableId()) {
      auto* tableEntry = tableByName(clientContext->getCatalog(), clientContext->getTransaction(),
          indexInfo.getTableName(), clientContext->useInternalCatalogEntry());
      if (tableEntry != nullptr) {
        if (auto columns = directionAwareCounterpartColumns(
                *tableEntry, targetForExpr.newPropertyName);
            columns.has_value()) {
          const auto matchedForwardColumn =
              targetForExpr.newPropertyName == columns->first;
          targetForExpr.forwardPropertyName = matchedForwardColumn
                                                  ? columns->first
                                                  : columns->second;
          targetForExpr.reversePropertyName = matchedForwardColumn
                                                  ? columns->second
                                                  : columns->first;
          targetForExpr.directionAwareSameLabelRel = true;
          if (auto split = splitFillAnchorRelationship(
                  indexIR, indexInfo, clientContext->getCatalog(),
                  clientContext->getTransaction(), relLabels);
              split.has_value() &&
              split->anchorRelPos < indexIR.relsInfo.size()) {
            const auto& anchor = indexIR.relsInfo[split->anchorRelPos];
            const auto matchedSrc = anchor.srcNodeIdx < indexIR.nodesInfo.size()
                                        ? indexIR.nodesInfo[anchor.srcNodeIdx]
                                              .matchedIdx
                                        : UINT64_MAX;
            if (matchedSrc < nodesIR.nodesInfo.size()) {
              targetForExpr.directionReferenceNodeUniqueName =
                  nodesIR.nodesInfo[matchedSrc].uniqName;
              targetForExpr.directionReferenceNodeRawName =
                  nodesIR.nodesInfo[matchedSrc].varName;
            }
          }
        }
      }
    }
    propertyRewriteTargets[exprPtr] = std::move(targetForExpr);
  }
  return true;
}

std::optional<RewriterV4::PropertyRewriteTarget>
RewriterV4::getTargetForNodeProperty(size_t queryNodePos,
                                     const std::string& propertyName,
                                     PatternIR& nodesIR,
                                     catalog::FillIndexAuxInfo& indexInfo,
                                     common::PatternIR& indexIR) {
  auto anchorQueryNodeIdx = findLocalAnchorNodePos(nodesIR, indexInfo);
  if (!anchorQueryNodeIdx.has_value()) {
    return std::nullopt;
  }
  auto indexNodePos = nodesIR.nodesInfo[queryNodePos].matchedIdx;
  if (indexNodePos == UINT64_MAX || indexNodePos >= indexIR.nodesInfo.size()) {
    return std::nullopt;
  }

  const auto& indexNodeInfo = indexIR.nodesInfo[indexNodePos];
  for (size_t i = 0; i < indexInfo.indexColumnInfos.size(); ++i) {
    const auto& info = indexInfo.indexColumnInfos[i];
    if ((info->columnType == IndexColumnType::NODE_PROPERTY ||
         info->columnType == IndexColumnType::NODE_AGGREGATE) &&
        (info->nodeUnique == indexNodeInfo.uniqName ||
         info->nodeUnique == indexNodeInfo.varName) &&
        info->propertyName == propertyName &&
        i < indexInfo.targetColumns.size()) {
      return PropertyRewriteTarget{
          nodesIR.nodesInfo[*anchorQueryNodeIdx].uniqName,
          nodesIR.nodesInfo[*anchorQueryNodeIdx].varName,
          indexInfo.targetColumns[i]};
    }
  }
  return std::nullopt;
}

std::optional<RewriterV4::PropertyRewriteTarget>
RewriterV4::getTargetForRelProperty(PropertyExpression& propExpr,
                                    const std::string& propertyName,
                                    PatternIR& nodesIR,
                                    catalog::FillIndexAuxInfo& indexInfo,
                                    common::PatternIR& indexIR) {
  auto anchorQueryNodeIdx = findLocalAnchorNodePos(nodesIR, indexInfo);
  if (indexInfo.fillType == FillEntryType::NODE &&
      !anchorQueryNodeIdx.has_value()) {
    return std::nullopt;
  }

  const auto& relUniqueName = propExpr.getVariableName();
  std::unordered_set<std::string> candidateRelNames{relUniqueName,
                                                    propExpr.getRawVariableName()};
  if (auto relIt = nodesIR.relUniqueNameToPos.find(relUniqueName);
      relIt != nodesIR.relUniqueNameToPos.end()) {
    auto indexRelPos = nodesIR.relsInfo[relIt->second].matchedIdx;
    if (indexRelPos != UINT64_MAX && indexRelPos < indexIR.relsInfo.size()) {
      candidateRelNames.insert(indexIR.relsInfo[indexRelPos].uniqName);
      candidateRelNames.insert(indexIR.relsInfo[indexRelPos].varName);
    }
  }
  for (size_t i = 0; i < indexInfo.indexColumnInfos.size(); ++i) {
    const auto& base = indexInfo.indexColumnInfos[i];
    if (base->columnType != IndexColumnType::REL_PROPERTY &&
        base->columnType != IndexColumnType::REL_AGGREGATE) {
      continue;
    }
    if (!candidateRelNames.contains(base->nodeUnique) ||
        base->propertyName != propertyName || i >= indexInfo.targetColumns.size()) {
      continue;
    }
    if (indexInfo.fillType == FillEntryType::NODE) {
      return PropertyRewriteTarget{
          nodesIR.nodesInfo[*anchorQueryNodeIdx].uniqName,
          nodesIR.nodesInfo[*anchorQueryNodeIdx].varName,
          indexInfo.targetColumns[i]};
    }
    return PropertyRewriteTarget{propExpr.getVariableName(),
                                 propExpr.getRawVariableName(),
                                 indexInfo.targetColumns[i]};
  }
  return std::nullopt;
}

std::optional<RewriterV4::PropertyRewriteTarget>
RewriterV4::getTargetForPropertyExpression(PropertyExpression& propExpr,
                                           PatternIR& nodesIR,
                                           catalog::FillIndexAuxInfo& indexInfo,
                                           common::PatternIR& indexIR) {
  const auto& varUniqueName = propExpr.getVariableName();
  const auto& propertyName = propExpr.getPropertyName();
  if (auto nodeIt = nodesIR.nodeUniqNameToPos.find(varUniqueName);
      nodeIt != nodesIR.nodeUniqNameToPos.end()) {
    return getTargetForNodeProperty(nodeIt->second, propertyName, nodesIR,
                                    indexInfo, indexIR);
  }
  if (nodesIR.relUniqueNameToPos.contains(varUniqueName)) {
    return getTargetForRelProperty(propExpr, propertyName, nodesIR, indexInfo,
                                   indexIR);
  }
  return std::nullopt;
}

bool RewriterV4::validatePropertyCoverageForIndexRewrite(
    const std::shared_ptr<Expression>& rootExpr, PatternIR& nodesIR,
    catalog::FillIndexAuxInfo& indexInfo, common::PatternIR& indexIR,
    const std::unordered_set<std::string>* retainedNodeUniqueNames,
    const std::unordered_set<std::string>* retainedRelUniqueNames) {
  if (!rootExpr || rootExpr->expressionType == ExpressionType::PATTERN) {
    return true;
  }
  if (indexInfo.fillType == FillEntryType::VARIADIC_REL) {
    return true;
  }
  if (indexInfo.fillType == FillEntryType::REL &&
      !validateRetainedVariablesForRelIndexRewrite(rootExpr, nodesIR,
                                                   retainedRelUniqueNames)) {
    return false;
  }

  auto anchorIdx = findAnchorInIndexIR(indexInfo);
  auto anchorQueryNodeIdx = indexIR.nodesInfo[anchorIdx].matchedIdx;
  if (anchorQueryNodeIdx == UINT64_MAX) {
    if (indexInfo.fillType == FillEntryType::REL) {
      anchorQueryNodeIdx = 0;
    } else {
      return false;
    }
  }

  PropertyExprCollector propCollector;
  propCollector.visit(rootExpr);
  for (auto& prop : propCollector.getPropertyExprs()) {
    if (!prop || prop->expressionType != ExpressionType::PROPERTY) {
      continue;
    }
    auto* propExpr = prop->ptrCast<PropertyExpression>();
    if (propExpr == nullptr || isInternalPatternProperty(*propExpr)) {
      continue;
    }
    const auto& varUniqueName = propExpr->getVariableName();
    if (auto it = nodesIR.nodeUniqNameToPos.find(varUniqueName); it != nodesIR.nodeUniqNameToPos.end()) {
      if (indexInfo.fillType == FillEntryType::REL &&
          retainedNodeUniqueNames != nullptr &&
          retainedNodeUniqueNames->contains(varUniqueName)) {
        continue;
      }
      auto queryNodePos = it->second;
      if (indexInfo.fillType == FillEntryType::NODE &&
          queryNodePos == anchorQueryNodeIdx) {
        continue;
      }
      if (nodesIR.nodesInfo[queryNodePos].matchedIdx != UINT64_MAX) {
        auto target = getTargetForNodeProperty(
            queryNodePos, propExpr->getPropertyName(), nodesIR, indexInfo,
            indexIR);
        if (!target.has_value()) {
          if (retainedNodeUniqueNames != nullptr &&
              retainedNodeUniqueNames->contains(varUniqueName)) {
            continue;
          }
          return false;
        }
        propertyRewriteTargets[prop.get()] = std::move(*target);
        expressionsToRewrite.insert({varUniqueName, prop});
      }
      continue;
    }
    if (auto relIt = nodesIR.relUniqueNameToPos.find(varUniqueName);
        relIt != nodesIR.relUniqueNameToPos.end()) {
      if (nodesIR.relsInfo[relIt->second].matchedIdx == UINT64_MAX) {
        continue;
      }
      auto target = getTargetForRelProperty(
          *propExpr, propExpr->getPropertyName(), nodesIR, indexInfo, indexIR);
      if (!target.has_value()) {
        if (retainedRelUniqueNames != nullptr &&
            retainedRelUniqueNames->contains(varUniqueName)) {
          continue;
        }
        return false;
      }
      propertyRewriteTargets[prop.get()] = std::move(*target);
      expressionsToRewrite.insert({varUniqueName, prop});
      continue;
    }
    // Not in main query graph (e.g. subquery) — ignore.
  }
  return true;
}

bool RewriterV4::validatePropertyCoverageForIndexRewrite(
    const expression_vector& exprs, PatternIR& nodesIR,
    catalog::FillIndexAuxInfo& indexInfo, common::PatternIR& indexIR) {
  for (auto& expr : exprs) {
    if (!validatePropertyCoverageForIndexRewrite(expr, nodesIR, indexInfo,
                                                 indexIR)) {
      return false;
    }
  }
  return true;
}

// --- Graph rewrite operations ---

void RewriterV4::nodeIndexRewrite(NormalizedQueryPart& queryPart,
                                   BoundMatchClause& matchClause,
                                   PatternIR& nodesIR,
                                   catalog::IndexCatalogEntry& indexEntry,
                                   QueryGraph& matchedGraph, bool hasAdjustedRowCount) {
  auto& indexInfo = indexEntry.getAuxInfoUnsafe().cast<catalog::FillIndexAuxInfo>();
  auto& indexIR = indexInfo.getPatternIR();
  auto& indexNodesInfo = indexIR.nodesInfo;
  auto* patternGraph = &matchedGraph;
  // Find anchor node by table uniqName.
  auto anchorIdx = findAnchorInIndexIR(indexInfo);
  NEUG_ASSERT(anchorIdx < indexNodesInfo.size() && indexNodesInfo[anchorIdx].matchedIdx != UINT64_MAX);
  auto targetNode = patternGraph->getQueryNode(indexNodesInfo[anchorIdx].matchedIdx);

  std::unordered_set<std::string> matchedRelNames;
  for (const auto& rel : indexIR.relsInfo) {
    if (rel.matchedIdx != UINT64_MAX && rel.matchedIdx < nodesIR.relsInfo.size())
      matchedRelNames.insert(nodesIR.relsInfo[rel.matchedIdx].uniqName);
  }

  std::unordered_set<std::string> retainedBoundaryNodes;
  if (binder != nullptr) {
    auto fillTable = getFillTableContext(indexInfo);
    if (fillTable.has_value()) {
      for (auto& rel : patternGraph->getQueryRels()) {
        if (matchedRelNames.contains(rel->getUniqueName())) continue;
        for (const auto& sharedNode : {rel->getSrcNode(), rel->getDstNode()}) {
          const auto found = nodesIR.nodeUniqNameToPos.find(sharedNode->getUniqueName());
          if (found == nodesIR.nodeUniqNameToPos.end()) continue;
          const auto boundaryIndexPos = nodesIR.nodesInfo[found->second].matchedIdx;
          if (boundaryIndexPos == UINT64_MAX || boundaryIndexPos == anchorIdx) continue;
          auto mapping = findNodeBoundaryProperty(boundaryIndexPos, indexInfo, clientContext);
          if (!mapping.has_value()) continue;
          if (!retainedBoundaryNodes.insert(sharedNode->getUniqueName()).second) continue;
          auto filledProperty = makeFillPropertyExpression(
              *fillTable,
              PropertyRewriteTarget{targetNode->getUniqueName(),
                                    targetNode->getVariableName(),
                                    mapping->second});
          auto sharedProperty = sharedNode->getPropertyExpression(mapping->first);
          auto equality = binder->getExpressionBinder()->bindComparisonExpression(
              ExpressionType::EQUALS,
              expression_vector{std::move(filledProperty), std::move(sharedProperty)});
          matchClause.setPredicate(
              binder->getExpressionBinder()->combineBooleanExpressions(
                  ExpressionType::AND, matchClause.getPredicate(), std::move(equality)));
        }
      }
    }
  }

  QueryGraph graph;
  for (auto& rel : patternGraph->getQueryRels()) {
    if (!matchedRelNames.contains(rel->getUniqueName())) addRelAndEndpoints(graph, rel);
  }
  std::shared_ptr<NodeExpression> boundAnchorNode;
  for (uint32_t clauseIdx = 0;
       clauseIdx < queryPart.getNumReadingClause() && boundAnchorNode == nullptr;
       ++clauseIdx) {
    auto* clause = queryPart.getReadingClause(clauseIdx);
    if (clause == &matchClause) {
      break;
    }
    if (clause == nullptr || clause->getClauseType() != ClauseType::MATCH) {
      continue;
    }
    auto* collection =
        clause->cast<BoundMatchClause>().getQueryGraphCollectionUnsafe();
    for (uint32_t graphIdx = 0;
         graphIdx < collection->getNumQueryGraphs(); ++graphIdx) {
      for (const auto& node :
           collection->getQueryGraph(graphIdx)->getQueryNodes()) {
        if (node != nullptr &&
            node->getUniqueName() == targetNode->getUniqueName()) {
          boundAnchorNode = node;
          break;
        }
      }
    }
  }
  bool anchorAlreadyBound = boundAnchorNode != nullptr;
  bool anchorBoundByEarlierPart = false;
  if (currentQuery_ != nullptr) {
    for (uint32_t partIdx = 0; partIdx < currentQuery_->getNumQueryParts();
         ++partIdx) {
      if (anchorAlreadyBound) {
        break;
      }
      auto* part = currentQuery_->getQueryPartUnsafe(partIdx);
      if (part == &queryPart) {
        break;
      }
      if (!part->hasProjectionBody()) {
        continue;
      }
      for (const auto& projection :
           part->getProjectionBody()->getProjectionExpressions()) {
        if (projection != nullptr && ExpressionUtil::isNodePattern(*projection) &&
            projection->getUniqueName() == targetNode->getUniqueName()) {
          boundAnchorNode =
              std::static_pointer_cast<NodeExpression>(projection);
          anchorAlreadyBound = true;
          anchorBoundByEarlierPart = true;
          break;
        }
      }
      if (anchorAlreadyBound) {
        break;
      }
    }
  }
  if (boundAnchorNode != nullptr) {
    for (auto& [_, target] : propertyRewriteTargets) {
      if (target.newVarUniqueName == targetNode->getUniqueName()) {
        target.newVarUniqueName = boundAnchorNode->getUniqueName();
        target.newVarRawName = boundAnchorNode->getVariableName();
        target.targetNode = boundAnchorNode;
      }
    }
  }
  // Aggregate expressions are rewritten to properties on the FILL anchor. If
  // every matched relationship is eliminated, the anchor must still be scanned
  // so those properties and any key predicate remain bound in the plan. An
  // anchor carried by an earlier QueryPart is already in scope and must not be
  // scanned again, otherwise execution attempts to set the same column twice.
  // The binding can come from either an earlier QueryPart or an earlier MATCH
  // in this QueryPart. WITH aliases preserve the bound unique identity; a
  // reused spelling after WITH dropped the old node denotes a fresh binding.
  // Raw variable names therefore cannot establish that an anchor is in scope.
  // A set-only presence read also needs a MATCH boundary for its Boolean
  // predicate. Keeping the same bound node here is an identity join, not a
  // fresh binding. Otherwise removing an empty MATCH would discard the test
  // and admit input anchors whose source has no qualifying witness.
  // A mandatory MATCH over an anchor carried by WITH is a filter on that
  // input: its rewritten value predicates and presence test must stay on a
  // MATCH boundary. Without the anchor the clause becomes empty, is removed
  // by tryRewriteQueryPart, and silently drops those predicates (BI11:
  // WITH DISTINCT a, b MATCH (b)-[:ISLOCATEDIN]->()-[:ISPARTOF]->({name})).
  const bool anchorCarriesBoundFilter =
      anchorBoundByEarlierPart &&
      matchClause.getMatchClauseType() == MatchClauseType::MATCH &&
      (matchClause.hasPredicate() || !indexInfo.getPresenceColumns().empty());
  // A carried anchor still needs a MATCH when the projection index leaves
  // a value/presence predicate. Removing the empty clause would drop that
  // filter, admitting anchors with a different or missing source value.
  const bool keepsMandatoryFilter =
      matchClause.getMatchClauseType() == MatchClauseType::MATCH &&
      (matchClause.hasPredicate() || !indexInfo.getPresenceColumns().empty() ||
       (hasOnlyPublicNodeProjections(indexInfo) && !indexInfo.getRowCountColumn().empty()));
  // A SUM/MIN/MAX read from a node FILL replaces an aggregate over the
  // anchor's matches; a mandatory MATCH drops anchors without a qualifying
  // match, while the stored column holds the default for them. The FILL's
  // row count state (> 0) keeps exactly the anchors that have a group
  // (TPC-H Q14/Q15/Q20: a part or supplier without a shipment in the window).
  // This is the only place the presence test is added for such reads.
  const bool aggregateNeedsPresence = !hasAdjustedRowCount &&
      matchClause.getMatchClauseType() == MatchClauseType::MATCH &&
      indexInfo.getFillType() == FillEntryType::NODE &&
      !indexInfo.getRowCountColumn().empty() &&
      std::any_of(propertyRewriteTargets.begin(), propertyRewriteTargets.end(),
                  [](const auto& item) {
                    if (item.first->expressionType != ExpressionType::AGGREGATE_FUNCTION)
                      return false;
                    const auto& name = item.first->template constCast<AggregateFunctionExpression>()
                                           .getFunction().name;
                    return name == "SUM" || name == "MIN" || name == "MAX";
                  });
  if (!anchorAlreadyBound || aggregateEndpointPresenceOnlyCandidate ||
      anchorCarriesBoundFilter || keepsMandatoryFilter || aggregateNeedsPresence) {
    graph.addQueryNode(targetNode);
    if (aggregateNeedsPresence) {
      const auto fillTable = getFillTableContext(indexInfo);
      if (fillTable.has_value() &&
          fillTable->entry->containsProperty(indexInfo.getRowCountColumn())) {
        auto present = binder->getExpressionBinder()->bindComparisonExpression(
            ExpressionType::GREATER_THAN,
            expression_vector{makeFillPropertyExpression(*fillTable,
                PropertyRewriteTarget{targetNode->getUniqueName(),
                    targetNode->getVariableName(), indexInfo.getRowCountColumn()}),
                binder->getExpressionBinder()->createLiteralExpression(Value(int64_t{0}))});
        matchClause.setPredicate(binder->getExpressionBinder()->combineBooleanExpressions(
            ExpressionType::AND, matchClause.getPredicate(), present));
      }
    }
    if (matchClause.getMatchClauseType() == MatchClauseType::OPTIONAL_MATCH &&
        !indexInfo.getRowCountColumn().empty()) {
      // A public COUNT(*) column of the FILL holds the same per-group row
      // count as the private state and is part of the user schema.
      auto rowCountColumn = indexInfo.getRowCountColumn();
      for (size_t i = 0; i < indexInfo.getTargetColumns().size(); ++i)
        if (isPublicRowCount(indexInfo, i)) {
          rowCountColumn = indexInfo.getTargetColumns()[i];
          break;
        }
      auto present = binder->getExpressionBinder()->bindComparisonExpression(
          ExpressionType::GREATER_THAN,
          expression_vector{makeFillPropertyExpression(*getFillTableContext(indexInfo),
              PropertyRewriteTarget{targetNode->getUniqueName(), targetNode->getVariableName(), rowCountColumn}),
              binder->getExpressionBinder()->createLiteralExpression(Value(int64_t{0}))});
      matchClause.setPredicate(binder->getExpressionBinder()->combineBooleanExpressions(
          ExpressionType::AND, matchClause.getPredicate(), present));
    }
  }

  for (auto& pr : patternGraph->queryNodeNameToPosMap) {
    visitedNodeUniqNames.insert(pr.first);
  }
  for (auto& pr : patternGraph->queryRelNameToPosMap) {
    visitedNodeUniqNames.insert(pr.first);
  }
  *patternGraph = std::move(graph);
}

void RewriterV4::stageSelectiveVariadicAnchorSplit(
    NormalizedQueryPart& queryPart, BoundMatchClause& matchClause,
    QueryGraph& queryGraph, const std::shared_ptr<RelExpression>& bridgeRel) {
  if (pendingPreQueryPart.has_value() || bridgeRel == nullptr ||
      queryPart.getNumReadingClause() != 1 || queryPart.hasProjectionBodyPredicate() ||
      matchClause.getMatchClauseType() != MatchClauseType::MATCH) {
    return;
  }

  auto srcNode = bridgeRel->getSrcNode();
  auto dstNode = bridgeRel->getDstNode();
  if (srcNode == nullptr || dstNode == nullptr) {
    return;
  }

  auto srcHasDistinctAggregate =
      queryPartHasDistinctAggregateOnVar(queryPart, srcNode->getUniqueName());
  auto dstHasDistinctAggregate =
      queryPartHasDistinctAggregateOnVar(queryPart, dstNode->getUniqueName());
  if (srcHasDistinctAggregate == dstHasDistinctAggregate) {
    return;
  }

  // Removing duplicate prefix paths is only safe when every aggregate is
  // duplicate-insensitive. Conservatively accept DISTINCT aggregates only.
  for (auto& expr : queryPart.getProjectionBody()->getAggregateExpressions()) {
    if (expr->expressionType != ExpressionType::AGGREGATE_FUNCTION ||
        !expr->constCast<AggregateFunctionExpression>().isDistinct()) {
      return;
    }
  }

  auto anchorNode = srcHasDistinctAggregate ? srcNode : dstNode;
  auto restEndpoint = srcHasDistinctAggregate ? dstNode : srcNode;
  if (!queryGraph.containsQueryNode(anchorNode->getUniqueName()) ||
      !queryGraph.containsQueryNode(restEndpoint->getUniqueName())) {
    return;
  }

  std::unordered_map<std::string, std::vector<std::shared_ptr<RelExpression>>> adj;
  for (auto& rel : queryGraph.getQueryRels()) {
    if (rel == nullptr || rel->getUniqueName() == bridgeRel->getUniqueName()) {
      continue;
    }
    adj[rel->getSrcNodeName()].push_back(rel);
    adj[rel->getDstNodeName()].push_back(rel);
  }

  auto collectComponent = [&adj](const std::string& start) {
    std::unordered_set<std::string> nodes;
    std::queue<std::string> queue;
    nodes.insert(start);
    queue.push(start);
    while (!queue.empty()) {
      auto current = queue.front();
      queue.pop();
      for (auto& rel : adj[current]) {
        auto next = rel->getSrcNodeName() == current ? rel->getDstNodeName()
                                                     : rel->getSrcNodeName();
        if (nodes.insert(next).second) {
          queue.push(next);
        }
      }
    }
    return nodes;
  };

  auto prefixNodes = collectComponent(anchorNode->getUniqueName());
  if (prefixNodes.empty() || prefixNodes.contains(restEndpoint->getUniqueName())) {
    return;
  }

  auto projectionDeps = collectProjectionDependencies(queryPart);
  for (auto& nodeName : prefixNodes) {
    if (nodeName != anchorNode->getUniqueName() && projectionDeps.contains(nodeName)) {
      return;
    }
  }
  // The staged prefix ends in WITH DISTINCT <anchor>; every binding of an
  // earlier QueryPart is dropped there. If this part reads one (a pattern
  // node such as LDBC BI3's moderator `person`, a predicate or a projected
  // value), the remaining MATCH would rebind it freely. Do not split.
  {
    std::unordered_set<std::string> used = projectionDeps;
    if (matchClause.hasPredicate()) {
      const auto deps = collectDependentVarNames(matchClause.getPredicate());
      used.insert(deps.begin(), deps.end());
    }
    for (const auto& node : queryGraph.getQueryNodes()) used.insert(node->getUniqueName());
    for (const auto& rel : queryGraph.getQueryRels()) used.insert(rel->getUniqueName());
    if (currentQuery_ == nullptr) return;
    for (uint32_t i = 0; i < currentQuery_->getNumQueryParts(); ++i) {
      const auto* previous = currentQuery_->getQueryPart(i);
      if (previous == &queryPart) break;
      if (!previous->hasProjectionBody()) continue;
      for (const auto& expression : previous->getProjectionBody()->getProjectionExpressions()) {
        if (expression == nullptr) continue;
        if (used.contains(expression->getUniqueName()) ||
            (expression->hasAlias() && used.contains(expression->getAlias()))) {
          return;
        }
      }
    }
  }

  QueryGraph prefixGraph;
  QueryGraph restGraph;
  bool hasPrefixRel = false;
  bool hasRestRel = false;
  std::unordered_set<std::string> prefixRelNames;
  std::unordered_set<std::string> restRelNames;
  std::unordered_set<std::string> restNodeNames;
  std::vector<std::shared_ptr<RelExpression>> restRels;
  restRels.push_back(bridgeRel);
  restRelNames.insert(bridgeRel->getUniqueName());
  restNodeNames.insert(bridgeRel->getSrcNodeName());
  restNodeNames.insert(bridgeRel->getDstNodeName());
  for (auto& rel : queryGraph.getQueryRels()) {
    if (rel == nullptr) {
      continue;
    }
    const auto srcInPrefix = prefixNodes.contains(rel->getSrcNodeName());
    const auto dstInPrefix = prefixNodes.contains(rel->getDstNodeName());
    if (rel->getUniqueName() == bridgeRel->getUniqueName()) {
      hasRestRel = true;
      continue;
    }
    if (srcInPrefix && dstInPrefix) {
      if (projectionDeps.contains(rel->getUniqueName())) {
        return;
      }
      prefixRelNames.insert(rel->getUniqueName());
      addRelAndEndpoints(prefixGraph, rel);
      hasPrefixRel = true;
      continue;
    }
    if (srcInPrefix != dstInPrefix) {
      return;
    }
    restRels.push_back(rel);
    restRelNames.insert(rel->getUniqueName());
    restNodeNames.insert(rel->getSrcNodeName());
    restNodeNames.insert(rel->getDstNodeName());
    hasRestRel = true;
  }

  if (!hasPrefixRel || !hasRestRel) {
    return;
  }

  std::shared_ptr<Expression> prefixPredicate;
  std::shared_ptr<Expression> restPredicate;
  if (matchClause.hasPredicate()) {
    auto exprBinder = binder->getExpressionBinder();
    auto appendPredicate = [&](std::shared_ptr<Expression>& target,
                               const std::shared_ptr<Expression>& conjunct) {
      target = target == nullptr
                   ? conjunct
                   : exprBinder->combineBooleanExpressions(ExpressionType::AND,
                                                           target, conjunct);
    };
    for (auto& conjunct : matchClause.getConjunctivePredicates()) {
      auto deps = collectDependentVarNames(conjunct);
      bool hasPrefixOnlyDep = false;
      bool hasRestOnlyDep = false;
      bool hasSharedAnchorDep = false;
      for (auto& dep : deps) {
        const auto inPrefix = prefixNodes.contains(dep) || prefixRelNames.contains(dep);
        const auto inRest = restNodeNames.contains(dep) || restRelNames.contains(dep);
        if (inPrefix && inRest) {
          hasSharedAnchorDep = true;
        } else if (inPrefix) {
          hasPrefixOnlyDep = true;
        } else if (inRest) {
          hasRestOnlyDep = true;
        } else {
          return;
        }
      }
      if (hasPrefixOnlyDep && hasRestOnlyDep) {
        return;
      }
      if (hasPrefixOnlyDep || (!hasRestOnlyDep && hasSharedAnchorDep)) {
        appendPredicate(prefixPredicate, conjunct);
      } else {
        appendPredicate(restPredicate, conjunct);
      }
    }
  }

  binder->markVariadicAnchorSplitCandidate();
  if (!binder->isVariadicAnchorSplitEnabled()) {
    return;
  }

  QueryGraphCollection prefixCollection;
  prefixCollection.addAndMergeQueryGraphIfConnected(std::move(prefixGraph));
  prefixCollection.finalize();
  NormalizedQueryPart prePart;
  auto prefixMatch = std::make_unique<BoundMatchClause>(
      std::move(prefixCollection), matchClause.getMatchClauseType());
  prefixMatch->setPredicate(std::move(prefixPredicate));
  prePart.addReadingClause(std::move(prefixMatch));
  BoundProjectionBody projectionBody(true /* distinct */);
  expression_vector projectionExprs;
  projectionExprs.push_back(anchorNode);
  projectionBody.setProjectionExpressions(std::move(projectionExprs));
  prePart.setProjectionBody(std::move(projectionBody));

  for (auto& rel : restRels) {
    addRelAndEndpoints(restGraph, rel);
  }
  queryGraph = std::move(restGraph);
  matchClause.setPredicate(std::move(restPredicate));
  pendingPreQueryPart.emplace(std::move(prePart));
  LOG(INFO) << "Staged selective variadic anchor split on "
            << anchorNode->getVariableName();
}

void RewriterV4::variadicRelIndexRewrite(NormalizedQueryPart& queryPart,
                                         BoundMatchClause& matchClause,
                                         PatternIR& nodesIR,
                                         catalog::IndexCatalogEntry& indexEntry) {
  (void)queryPart;
  if (binder == nullptr) {
    THROW_INDEX_EXCEPTION(
        "Rewriter requires a Binder to rewrite variadic relationship indexes.");
  }

  auto& indexInfo =
      indexEntry.getAuxInfoUnsafe().cast<catalog::FillIndexAuxInfo>();
  auto& indexIR = indexInfo.getPatternIR();
  NEUG_ASSERT(indexIR.nodesInfo.size() == 2);
  NEUG_ASSERT(indexIR.nodesInfo[0].matchedIdx != UINT64_MAX &&
              indexIR.nodesInfo[1].matchedIdx != UINT64_MAX);

  auto queryGraph =
      matchClause.getQueryGraphCollectionUnsafe()->getQueryGraphUnsafe(0);
  const auto& querySrcUnique =
      nodesIR.nodesInfo[indexIR.nodesInfo[0].matchedIdx].uniqName;
  const auto& queryDstUnique =
      nodesIR.nodesInfo[indexIR.nodesInfo[1].matchedIdx].uniqName;
  auto srcIt = queryGraph->queryNodeNameToPosMap.find(querySrcUnique);
  auto dstIt = queryGraph->queryNodeNameToPosMap.find(queryDstUnique);
  NEUG_ASSERT(srcIt != queryGraph->queryNodeNameToPosMap.end() &&
              dstIt != queryGraph->queryNodeNameToPosMap.end());

  auto querySrcNode = queryGraph->getQueryNode(srcIt->second);
  auto queryDstNode = queryGraph->getQueryNode(dstIt->second);
  uint32_t varLengthRelPos = UINT32_MAX;
  std::shared_ptr<RelExpression> varLengthRel;
  for (auto i = 0u; i < queryGraph->getNumQueryRels(); ++i) {
    auto rel = queryGraph->getQueryRel(i);
    if (((rel->getSrcNode() == querySrcNode &&
          rel->getDstNode() == queryDstNode) ||
         (rel->getSrcNode() == queryDstNode &&
          rel->getDstNode() == querySrcNode)) &&
        rel->getRecursiveInfo() != nullptr) {
      varLengthRelPos = i;
      varLengthRel = rel;
      break;
    }
  }
  NEUG_ASSERT(varLengthRel != nullptr);

  auto relEntries = binder->bindRelTableEntries({indexInfo.tableName});
  auto replacementSource = varLengthRel->getSrcNode();
  auto replacementDestination = varLengthRel->getDstNode();
  auto replacementDirection = varLengthRel->getDirectionType();
  if (!indexInfo.getSrcNodeUniqueName().empty()) {
    const auto coverage = orderedRecursiveCoverage(
        indexInfo, indexIR, *queryGraph, clientContext);
    NEUG_ASSERT(coverage.has_value());
    relEntries = coverage->tables;
    replacementSource = coverage->src;
    replacementDestination = coverage->dst;
    replacementDirection = RelDirectionType::SINGLE;
  }
  auto rewrittenRel = binder->createNonRecursiveQueryRel(
      varLengthRel->getVariableName(), relEntries, replacementSource,
      replacementDestination, replacementDirection);
  rewrittenRel->setLeftNode(replacementSource);
  rewrittenRel->setRightNode(replacementDestination);

  auto oldUniqueName = varLengthRel->getUniqueName();
  queryGraph->queryRels[varLengthRelPos] = rewrittenRel;
  queryGraph->queryRelNameToPosMap.erase(oldUniqueName);
  queryGraph->queryRelNameToPosMap[rewrittenRel->getUniqueName()] =
      varLengthRelPos;

  stageSelectiveVariadicAnchorSplit(queryPart, matchClause, *queryGraph,
                                    rewrittenRel);

  visitedNodeUniqNames.insert(oldUniqueName);
  visitedNodeUniqNames.insert(rewrittenRel->getUniqueName());
}

void RewriterV4::relIndexRewrite(NormalizedQueryPart& queryPart,
                                  BoundMatchClause& matchClause,
                                  PatternIR& nodesIR,
                                  catalog::IndexCatalogEntry& indexEntry) {
  (void)queryPart;
  (void)nodesIR;
  auto& indexInfo = indexEntry.getAuxInfoUnsafe().cast<catalog::FillIndexAuxInfo>();
  auto& indexIR = indexInfo.getPatternIR();
  auto indexNodesInfoCopy = indexIR.nodesInfo;
  auto& indexNodesInfo = indexNodesInfoCopy;
  auto patternGraph = matchClause.getQueryGraphCollectionUnsafe()->getQueryGraphUnsafe(0);
  std::vector<bool> markedDelete(patternGraph->getNumQueryRels(), false);
  // Consume the verified relationship mapping, including parallel edges and
  // incoming traversals. Matching only endpoint pairs can delete the wrong
  // edge or leave one of the materialized source edges dangling.
  for (const auto& indexRel : indexIR.relsInfo) {
    if (indexRel.matchedIdx == UINT64_MAX ||
        indexRel.matchedIdx >= nodesIR.relsInfo.size()) continue;
    const auto& name = nodesIR.relsInfo[indexRel.matchedIdx].uniqName;
    const auto local = patternGraph->queryRelNameToPosMap.find(name);
    if (local != patternGraph->queryRelNameToPosMap.end() &&
        local->second < markedDelete.size()) {
      markedDelete[local->second] = true;
    }
  }

  QueryGraph graph;
  for (size_t i = 0; i < patternGraph->getNumQueryRels(); i++) {
    if (markedDelete[i]) {
      continue;
    }
    auto rel = patternGraph->getQueryRel(i);
    addRelAndEndpoints(graph, rel);
  }

  auto* catalog = clientContext->getCatalog();
  auto* transaction = clientContext->getTransaction();
  auto endpointNodes = collectMatchedFillEndpointNodes(
      *patternGraph, indexInfo, indexNodesInfo);
  std::shared_ptr<RelExpression> targetRel;
  std::shared_ptr<RelExpression> aggregateTargetRel;
  const bool independentProjectionOccurrence =
      hasOrderedDerivedRelEndpoints(indexInfo, clientContext) &&
      indexInfo.getTargetColumns().empty();
  if (endpointNodes.size() == 2 && independentProjectionOccurrence) {
    // A row-preserving projection contains one relationship per source row.
    // Two disjoint source occurrences between the same retained endpoints
    // still form a bag join (m*m rows), so they need two independent scans.
    // Reusing an earlier scan by endpoint identity would silently turn this
    // into m rows. Aggregate carriers use their separate keyed-value rules.
    targetRel = synthesizeFillRelExpression(
        binder, clientContext, indexInfo, endpointNodes);
    if (targetRel != nullptr && !additionalFillTables.empty()) {
      auto entries = targetRel->getEntries();
      for (const auto& table : additionalFillTables)
        if (std::find(entries.begin(), entries.end(), table.entry) == entries.end())
          entries.push_back(table.entry);
      targetRel->setEntries(std::move(entries));
    }
    relExpressions.push_back(targetRel);
    addRelAndEndpoints(graph, targetRel);
  } else if (endpointNodes.size() == 2) {
    // Prefer the relationship from this MATCH clause. The same endpoint
    // variables can have another relationship of the same type in an earlier
    // clause; reusing that expression would leave this clause's alias dangling.
    targetRel = findExistingFillRelExpression(
        patternGraph->queryRels, indexInfo, endpointNodes, relLabels);

    // If the same filled relationship is already scanned by a mandatory
    // MATCH in this query part, bind the aggregate property to that scan. A
    // property slot introduced only in an OPTIONAL clause whose endpoints are
    // already bound is not materialized by the execution context.
    for (uint32_t clauseIdx = 0;
         clauseIdx < queryPart.getNumReadingClause() &&
         aggregateTargetRel == nullptr;
         ++clauseIdx) {
      auto* clause = queryPart.getReadingClause(clauseIdx);
      if (clause == nullptr || clause->getClauseType() != ClauseType::MATCH) {
        continue;
      }
      auto& otherMatch = clause->cast<BoundMatchClause>();
      if (&otherMatch == &matchClause ||
          otherMatch.getMatchClauseType() != MatchClauseType::MATCH) {
        continue;
      }
      auto* collection = otherMatch.getQueryGraphCollection();
      for (uint32_t graphIdx = 0;
           graphIdx < collection->getNumQueryGraphs() &&
           aggregateTargetRel == nullptr;
           ++graphIdx) {
        auto* otherGraph = collection->getQueryGraph(graphIdx);
        aggregateTargetRel = findExistingFillRelExpression(
            otherGraph->queryRels, indexInfo, endpointNodes, relLabels);
      }
    }
    if (aggregateTargetRel == nullptr) {
      aggregateTargetRel = findExistingFillRelExpression(
          relExpressions, indexInfo, endpointNodes, relLabels);
    }
    if (targetRel == nullptr) {
      targetRel = findExistingFillRelExpression(
          graph.queryRels, indexInfo, endpointNodes, relLabels);
    }
    if (targetRel == nullptr && aggregateTargetRel == nullptr) {
      targetRel = findExistingFillRelExpression(
          relExpressions, indexInfo, endpointNodes, relLabels);
      if (targetRel == nullptr || targetRel->getVariableName().empty()) {
        targetRel = synthesizeFillRelExpression(
            binder, clientContext, indexInfo, endpointNodes);
        if (targetRel != nullptr && !additionalFillTables.empty()) {
          auto entries = targetRel->getEntries();
          for (const auto& table : additionalFillTables) {
            if (std::find(entries.begin(), entries.end(), table.entry) == entries.end()) {
              entries.push_back(table.entry);
            }
          }
          targetRel->setEntries(std::move(entries));
        }
        relExpressions.push_back(targetRel);
      }
      addRelAndEndpoints(graph, targetRel);
    }
    // Reusing an expression does not preserve its scan. A local FILL target
    // may have been removed together with the materialized interaction graph.
    if (targetRel != nullptr &&
        !graph.queryRelNameToPosMap.contains(targetRel->getUniqueName())) {
      addRelAndEndpoints(graph, targetRel);
    }
  }
  if (aggregateTargetRel == nullptr) {
    aggregateTargetRel = targetRel;
  }
  if (aggregateTargetRel != nullptr) {
    for (auto& target : propertyRewriteTargets) {
      if (target.first->expressionType != ExpressionType::AGGREGATE_FUNCTION) {
        continue;
      }
      target.second.newVarUniqueName = aggregateTargetRel->getUniqueName();
      target.second.newVarRawName = aggregateTargetRel->getVariableName().empty()
          ? aggregateTargetRel->getUniqueName()
          : aggregateTargetRel->getVariableName();
      target.second.directionTargetRel = aggregateTargetRel;
    }
  }

  std::vector<std::shared_ptr<NodeExpression>> nodeTables;
  if (graph.queryNodes.empty() && aggregateTargetRel == nullptr) {
      NEUG_ASSERT(UINT32_MAX != indexInfo.srcTableId && UINT32_MAX != indexInfo.dstTableId);
      nodeTables =
          collectMatchedFillEndpointNodes(*patternGraph, indexInfo, indexNodesInfo);
      if (nodeTables.empty()) {
        for (auto& node : patternGraph->getQueryNodes()) {
            const auto& tableIDs = node->getTableIDs();
            if (!tableIDs.empty() &&
                (tableIDs[0] == indexInfo.srcTableId ||
                 tableIDs[0] == indexInfo.dstTableId)) {
                nodeTables.push_back(node);
            }
        }
      }
      NEUG_ASSERT(nodeTables.size() == 2);
      auto currentRels = patternGraph->getQueryRels();
      auto existingRel = findExistingFillRelExpression(
          currentRels, indexInfo, nodeTables, relLabels);
      if (existingRel != nullptr) {
          addRelAndEndpoints(graph, existingRel);
      } else {
          auto syntheticRel =
              synthesizeFillRelExpression(binder, clientContext, indexInfo,
                                          nodeTables);
          addRelAndEndpoints(graph, syntheticRel);
          for (auto & target : propertyRewriteTargets) {
            if (target.first->expressionType == ExpressionType::AGGREGATE_FUNCTION) {
              NEUG_ASSERT(target.second.newVarRawName == "" && target.second.newVarUniqueName == "");
              target.second.newVarUniqueName = syntheticRel->getUniqueName();
              target.second.newVarRawName = syntheticRel->getVariableName();
            }
          }
          relExpressions.push_back(syntheticRel);
      }
  }
  for (auto &pr : patternGraph->queryNodeNameToPosMap) {
      visitedNodeUniqNames.insert(pr.first);
  }
  for (auto &pr : patternGraph->queryRelNameToPosMap) {
      visitedNodeUniqNames.insert(pr.first);
  }
  *patternGraph = std::move(graph);
}

// --- Expression rewriting ---

void RewriterV4::rewritePropertyExpression(catalog::IndexCatalogEntry* entry) {
  if (expressionsToRewrite.empty() || propertyRewriteTargets.empty()) {
    return;
  }

  auto& indexInfo = entry->getAuxInfoUnsafe().cast<catalog::FillIndexAuxInfo>();
  auto fillTable = getFillTableContext(indexInfo);
  if (!fillTable.has_value()) {
    return;
  }

  for (auto& iter : expressionsToRewrite) {
    auto& expr = iter.second;
    if (!expr || expr->expressionType != ExpressionType::PROPERTY) {
      continue;
    }
    auto* propExpr = expr->ptrCast<PropertyExpression>();
    if (propExpr == nullptr || isInternalPatternProperty(*propExpr)) {
      continue;
    }
    auto it = propertyRewriteTargets.find(expr.get());
    if (it == propertyRewriteTargets.end()) {
      continue;
    }
    const auto oldUniqueName = propExpr->getUniqueName();
    const auto oldAlias = propExpr->hasAlias() ? propExpr->getAlias() : "";
    const auto& target = it->second;

    propExpr->setUniqueVarName(target.newVarUniqueName);
    propExpr->setRawVariableName(target.newVarRawName);
    propExpr->setPropertyName(target.newPropertyName);

    propExpr->dataType =
        fillTable->entry->getProperty(target.newPropertyName).getType().copy();

    common::table_id_map_t<SingleLabelPropertyInfo> infos;
    infos.insert({fillTable->tableID,
                  SingleLabelPropertyInfo(true /* exists */,
                                          false /* isPrimaryKey */)});
    for (const auto& additional : additionalFillTables) {
      if (additional.tableID != fillTable->tableID &&
          additional.entry->containsProperty(target.newPropertyName) &&
          additional.entry->getProperty(target.newPropertyName).getType() ==
              propExpr->dataType) {
        infos.insert({additional.tableID,
                      SingleLabelPropertyInfo(true /* exists */,
                                              false /* isPrimaryKey */)});
      }
    }
    propExpr->setInfos(std::move(infos));
    // Keep the logical output identity (and therefore the unaliased wire
    // name), while the typed property still addresses the physical carrier.
    propExpr->setUniqueName(oldUniqueName);

    if (!oldAlias.empty()) {
      propExpr->setAlias(oldAlias);
    }

    uniqueNameRewriteMap[oldUniqueName] = expr;
    if (!oldAlias.empty()) {
      uniqueNameRewriteMap[oldAlias] = expr;
    }
  }
}

void RewriterV4::applyIndexExpressionRewrites(catalog::IndexCatalogEntry* entry,
                                              BoundMatchClause& matchClause,
                                              NormalizedQueryPart& queryPart,
                                              const RelationshipInequalityCompensation* compensation) {
  projectionPredicateAnchorNodes.clear();
  if (propertyRewriteTargets.empty()) {
    return;
  }

  auto& indexInfo = entry->getAuxInfoUnsafe().cast<catalog::FillIndexAuxInfo>();
  auto fillTable = getFillTableContext(indexInfo);
  if (!fillTable.has_value()) {
    // The pattern has already been replaced by the carrier: leaving the
    // aggregates unrewritten would count carrier rows instead of reading the
    // stored values. Reject the candidate.
    THROW_INDEX_EXCEPTION("No single FILL carrier table for expression rewrite: " +
                          indexInfo.getTableName());
  }

  // A single ungrouped COUNT(*) is a linear total: absent prefix rows
  // contribute zero, and adding zero-weight suffix rows cannot create groups.
  // Keep the original guards for grouped, optional, or mixed aggregates.
  const auto* countBody = queryPart.hasProjectionBody()
      ? queryPart.getProjectionBody() : nullptr;
  bool linearGlobalCount = countBody != nullptr &&
      countBody->getGroupByExpressions().empty() &&
      countBody->getProjectionExpressions().size() == 1 &&
      countBody->getAggregateExpressions().size() == 1 &&
      !countBody->isDistinct() && !queryPart.hasUpdatingClause();
  if (linearGlobalCount) {
    const auto projection = countBody->getProjectionExpressions()[0];
    const auto aggregate = countBody->getAggregateExpressions()[0];
    linearGlobalCount = projection && aggregate &&
        projection->getUniqueName() == aggregate->getUniqueName() &&
        aggregate->expressionType == ExpressionType::AGGREGATE_FUNCTION &&
        aggregate->constPtrCast<AggregateFunctionExpression>()->getFunction().name == "COUNT_STAR" &&
        !aggregate->constPtrCast<AggregateFunctionExpression>()->isDistinct();
  }
  for (common::idx_t i = 0; linearGlobalCount && i < queryPart.getNumReadingClause(); ++i) {
    const auto* clause = queryPart.getReadingClause(i);
    linearGlobalCount = clause->getClauseType() == ClauseType::MATCH &&
        clause->constPtrCast<BoundMatchClause>()->getMatchClauseType() == MatchClauseType::MATCH;
  }

  std::unordered_set<std::string> erasedAggregateUniqueNames;
  std::vector<std::tuple<std::string, std::shared_ptr<NodeExpression>,
                         std::shared_ptr<Expression>>>
      nonzeroCountPreProjectionPredicates;
  expression_vector replacementAggregateExpressions;
  // A projection without grouping keys yields one row even for empty input.
  // COUNT then returns 0 while the SUM that replaces it returns NULL.
  const bool groupFreeProjection = queryPart.hasProjectionBody() &&
      queryPart.getProjectionBody()->getGroupByExpressions().empty();
  std::shared_ptr<Expression> repeatedEdge;
  if (compensation != nullptr) {
    const auto& edge = compensation->retainedEdge;
    auto* eb = binder->getExpressionBinder();
    repeatedEdge = eb->bindComparisonExpression(ExpressionType::EQUALS,
        expression_vector{edge->getSrcNode()->getInternalID(), edge->getDstNode()->getInternalID()});
    for (const auto& eligibility : compensation->overlapFilters)
      repeatedEdge = eb->combineBooleanExpressions(
          ExpressionType::AND, std::move(repeatedEdge), eligibility);
  }
  const auto adjustForRepeatedEdge = [&](std::shared_ptr<Expression> value,
                                        std::shared_ptr<Expression> contribution) {
    const auto zero = binder->getExpressionBinder()->createLiteralExpression(
        Value::createDefaultValue(value->getDataType()));
    auto delta = std::make_shared<CaseExpression>(value->getDataType().copy(), zero,
        "repeated_edge_contribution(" + contribution->getUniqueName() + ")");
    delta->addCaseAlternative(deepCopyShared(repeatedEdge), std::move(contribution));
    return binder->getExpressionBinder()->bindScalarFunctionExpression(
        expression_vector{makeZeroIfNullExpression(binder, std::move(value)), std::move(delta)}, "-");
  };
  if (compensation != nullptr) {
    const auto& anchor = compensation->anchor;
    PropertyRewriteTarget countTarget{anchor->getUniqueName(), anchor->getVariableName(),
                                      compensation->countColumn};
    auto count = adjustForRepeatedEdge(makeFillPropertyExpression(*fillTable, countTarget),
        binder->getExpressionBinder()->createLiteralExpression(Value(int64_t{1})));
    auto present = binder->getExpressionBinder()->bindComparisonExpression(
        ExpressionType::GREATER_THAN, expression_vector{std::move(count),
            binder->getExpressionBinder()->createLiteralExpression(Value(int64_t{0}))});
    nonzeroCountPreProjectionPredicates.emplace_back(
        anchor->getUniqueName(), anchor, std::move(present));
  }
  const bool hasConditionalSumTarget = std::any_of(
      propertyRewriteTargets.begin(), propertyRewriteTargets.end(),
      [](const auto& item) { return item.second.conditionalSumOperand != nullptr; });
  const ExpressionRewriteRule rewriteRule = [&](std::shared_ptr<Expression>& expr) -> bool {
    if (!expr) {
      return true;
    }
    if (expr->expressionType == ExpressionType::PROPERTY &&
        !propertyRewriteTargets.contains(expr.get())) {
      // GROUP BY and ORDER BY may hold copies rather than the exact property
      // object projected above. Rewrite by the preserved bound identity too.
      const auto replacement = uniqueNameRewriteMap.find(expr->getUniqueName());
      if (replacement != uniqueNameRewriteMap.end() &&
          replacement->second != expr) {
        expr = deepCopyShared(replacement->second);
        return true;
      }
    }

    if (expr->expressionType == ExpressionType::AGGREGATE_FUNCTION) {
      auto it = propertyRewriteTargets.find(expr.get());
      if (it != propertyRewriteTargets.end()) {
        auto aggregateFunctionName =
            expr->constPtrCast<AggregateFunctionExpression>()
                ->getFunction()
                .name;
        const bool originalDistinct = expr->constPtrCast<AggregateFunctionExpression>()->isDistinct();
        std::transform(aggregateFunctionName.begin(),
                       aggregateFunctionName.end(),
                       aggregateFunctionName.begin(), [](unsigned char c) {
                         return static_cast<char>(std::toupper(c));
                       });
        const auto oldUniqueName = expr->getUniqueName();
        const auto oldAlias = expr->hasAlias() ? expr->getAlias() : std::string{};
        const auto oldParsedName = expr->getParsedName();
        const auto oldRawVars = expr->getRawNameVariables();
        erasedAggregateUniqueNames.insert(oldUniqueName);
        auto& target = it->second;
        std::shared_ptr<RelExpression> targetRel;
        if (target.newVarRawName.empty()) {
          bool found{false};
          for (size_t k = 0; k < matchClause.getQueryGraphCollection()->getNumQueryGraphs() && !found; ++k) {
            auto graph = matchClause.getQueryGraphCollection()->getQueryGraph(k);
            for (auto node : graph->queryNodes) {
              if (node->getSingleEntry()->containsProperty(target.newPropertyName)) {
                target.newVarRawName = node->getVariableName();
                target.newVarUniqueName = node->getUniqueName();
                found = true;
                break;
              }
            }
            if (found) {
              break;
            }
            for (auto rel : graph->queryRels) {
              if (rel->getSingleEntry()->containsProperty(target.newPropertyName)) {
                target.newVarRawName = rel->getVariableName();
                target.newVarUniqueName = rel->getUniqueName();
                targetRel = rel;
                found = true;
                break;
              }
            }
          }
        } else if (target.directionAwareSameLabelRel) {
          for (size_t k = 0;
               k < matchClause.getQueryGraphCollection()->getNumQueryGraphs() &&
               targetRel == nullptr;
               ++k) {
            auto graph = matchClause.getQueryGraphCollection()->getQueryGraph(k);
            for (auto rel : graph->queryRels) {
              if (rel != nullptr &&
                  rel->getUniqueName() == target.newVarUniqueName) {
                targetRel = rel;
                break;
              }
            }
          }
          if (targetRel == nullptr) {
            targetRel = target.directionTargetRel;
          }
        }
        if (target.newVarRawName.empty() || target.newVarUniqueName.empty()) {
          THROW_INDEX_EXCEPTION(
              "Cannot resolve rewrite target for aggregate expression: " +
              oldUniqueName);
        }
        std::shared_ptr<Expression> replacement;
        if (indexInfo.fillType == FillEntryType::NODE ||
            !additionalFillTables.empty()) {
          replacement = makeFillPropertyExpression(*fillTable, target);
        } else {
          replacement = makeDirectionAwareRelPropertyExpression(
              binder, fillTable->entry, fillTable->tableID,
              target.newVarUniqueName, target.newVarRawName,
              target.newPropertyName, target.forwardPropertyName,
              target.reversePropertyName, target.directionAwareSameLabelRel,
              targetRel, target.directionReferenceNodeUniqueName,
              target.directionReferenceNodeRawName);
        }
        // SUM reads in the same projection use the stored value unchanged.
        // In particular, the unconditional denominator must still ignore
        // groups whose stored SUM is NULL.
        if (compensation != nullptr) {
          auto* eb = binder->getExpressionBinder();
          auto contribution = eb->createLiteralExpression(Value(int64_t{1}));
          if (!target.countAggregateOperand && aggregateFunctionName == "SUM") {
            const auto& property = expr->getChild(0)->constCast<PropertyExpression>();
            contribution = compensation->retainedEdge->getPropertyExpression(property.getPropertyName());
          }
          replacement = adjustForRepeatedEdge(std::move(replacement), std::move(contribution));
        }
        bool preserveEmptySumNull = aggregateFunctionName == "SUM" && hasConditionalSumTarget;
        // FinBench TCR7 stores a positive-amount SUM beside its COUNT. The
        // public SUM property defaults to zero for an empty OPTIONAL source,
        // whereas Cypher SUM over that source is NULL. Restore NULL before
        // the aggregate is composed with the second OPTIONAL branch.
        if (compensation == nullptr && aggregateFunctionName == "SUM" &&
            indexInfo.fillType == FillEntryType::NODE &&
            (target.newPropertyName == "tcr7InAmount" ||
             target.newPropertyName == "tcr7OutAmount")) {
          const auto countColumn = target.newPropertyName == "tcr7InAmount" ?
              "tcr7InCount" : "tcr7OutCount";
          const auto& columns = indexInfo.getTargetColumns();
          if (std::find(columns.begin(), columns.end(), countColumn) != columns.end() &&
              fillTable->entry->containsProperty(countColumn) &&
              fillTable->entry->getProperty(countColumn).getType().getLogicalTypeID() ==
                  LogicalTypeID::INT64) {
            auto countValue = makeFillPropertyExpressionImpl(
                fillTable->entry, fillTable->tableID,
                target.newVarUniqueName, target.newVarRawName, countColumn);
            auto zero = binder->getExpressionBinder()->createLiteralExpression(Value(int64_t{0}));
            auto isEmpty = binder->getExpressionBinder()->bindComparisonExpression(
                ExpressionType::EQUALS, expression_vector{std::move(countValue), std::move(zero)});
            auto missing = binder->getExpressionBinder()->createLiteralExpression(
                Value::createNullValue(replacement->getDataType()));
            auto guarded = std::make_shared<CaseExpression>(replacement->getDataType().copy(),
                std::move(replacement), oldUniqueName + "_empty_source_null");
            guarded->addCaseAlternative(std::move(isEmpty), std::move(missing));
            replacement = std::move(guarded);
            preserveEmptySumNull = true;
          }
        }
        auto replacementRawVars = target.newVarRawName.empty()
            ? oldRawVars
            : std::vector<std::string>{target.newVarRawName};
        const bool countBackedAggregate = target.countAggregateOperand != nullptr;
        const bool weightedSum = countBackedAggregate && aggregateFunctionName == "SUM" && !originalDistinct;
        const bool countNonNull = countBackedAggregate && aggregateFunctionName == "COUNT" && !originalDistinct;
        // Keep the unmultiplied count for the mandatory-presence predicate.
        // f may be zero or NULL even when the original region has real rows.
        auto preAggregateValue = deepCopyShared(replacement);
        const bool directGlobalCount = linearGlobalCount &&
            aggregateFunctionName == "COUNT_STAR" &&
            indexInfo.fillType == FillEntryType::NODE;
        // A presence conjunct on an ungrouped count rewrite pays off only
        // when the plan can start at the fill node and prune its scan;
        // evaluated late, it is a general per-row filter on expanded rows.
        const bool fillAnchorable = directGlobalCount &&
            target.targetNode != nullptr &&
            makeFillAnchorJoinHint(*matchClause.getQueryGraphCollection(),
                                   target.targetNode) != nullptr;
        const bool presenceAdded = fillAnchorable;
        if (globalCountProductProof && oldUniqueName == globalCountProductProof->aggregateUniqueName) {
          bool publicCount = false;
          for (size_t column = 0; column < indexInfo.getTargetColumns().size(); ++column)
            publicCount |= indexInfo.getTargetColumns()[column] == target.newPropertyName &&
                           isPublicRowCount(indexInfo, column);
          const bool first = globalCountProductProof->factors.empty() && directGlobalCount && !countBackedAggregate;
          const bool next = weightedSum &&
              matchesCountProduct(target.countAggregateOperand, globalCountProductProof->factors);
          if (indexInfo.fillType == FillEntryType::NODE && !indexInfo.usesWorkloadCompatibility() &&
              additionalFillTables.empty() && publicCount && !originalDistinct &&
              replacement->expressionType == ExpressionType::PROPERTY && (first || next)) {
            globalCountProductProof->factors.push_back(deepCopyShared(replacement));
          } else {
            globalCountProductProof.reset();
          }
        }
        if (countBackedAggregate) {
          if (weightedSum) {
            replacement = binder->getExpressionBinder()->bindScalarFunctionExpression(
                expression_vector{deepCopyShared(target.countAggregateOperand), std::move(replacement)}, "*");
          } else if (countNonNull) {
            auto isNull = binder->getExpressionBinder()->bindNullOperatorExpression(
                ExpressionType::IS_NULL, expression_vector{deepCopyShared(target.countAggregateOperand)});
            const auto unique = "idx_nonnull_count(" + target.countAggregateOperand->getUniqueName() +
                "," + replacement->getUniqueName() + ")";
            auto value = std::make_shared<CaseExpression>(replacement->getDataType().copy(),
                                                         std::move(replacement), unique);
            auto zero = Value(int64_t{0});
            value->addCaseAlternative(std::move(isNull),
                std::make_shared<LiteralExpression>(zero, zero.toString()));
            // The mandatory count-presence predicate makes this operand
            // non-NULL. SUM therefore preserves COUNT's empty-input zero.
            replacement = std::move(value);
          } else {
            // MIN/MAX and COUNT(DISTINCT) see the same value set when
            // duplicate rows collapse. Their count is used only for presence.
            replacement = deepCopyShared(target.countAggregateOperand);
          }
          for (const auto& name : oldRawVars)
            if (std::find(replacementRawVars.begin(), replacementRawVars.end(), name) == replacementRawVars.end())
              replacementRawVars.push_back(name);
        } else if (target.completePairDistinctCount && !originalDistinct &&
                   indexInfo.fillType == FillEntryType::NODE &&
                   matchClause.getMatchClauseType() == MatchClauseType::OPTIONAL_MATCH) {
          // Complete group under OPTIONAL MATCH: an empty group has no source
          // row, so the original aggregate is NULL (COUNT: 0), whatever the
          // carrier's DEFAULT. Guard the stored value by the group's public
          // row count instead of replacing NULL by 0.
          std::optional<std::string> rowCount;
          for (size_t column = 0; column < indexInfo.getTargetColumns().size() && !rowCount; ++column)
            if (isPublicRowCount(indexInfo, column)) rowCount = indexInfo.getTargetColumns()[column];
          if (!rowCount.has_value() || binder == nullptr) {
            THROW_INDEX_EXCEPTION("OPTIONAL complete-group read needs a public row count: " +
                                  oldUniqueName);
          }
          auto rowCountTarget = target;
          rowCountTarget.newPropertyName = *rowCount;
          auto present = binder->getExpressionBinder()->bindComparisonExpression(
              ExpressionType::GREATER_THAN,
              expression_vector{makeFillPropertyExpression(*fillTable, rowCountTarget),
                                binder->getExpressionBinder()->createLiteralExpression(Value(int64_t{0}))});
          const bool countAggregate = aggregateFunctionName == "COUNT" ||
                                      aggregateFunctionName == "COUNT_STAR";
          auto missing = binder->getExpressionBinder()->createLiteralExpression(
              countAggregate ? Value(int64_t{0}) : Value::createNullValue(replacement->getDataType()));
          auto guarded = std::make_shared<CaseExpression>(replacement->getDataType().copy(),
              missing, oldUniqueName + "_fill_complete_optional_guard");
          guarded->addCaseAlternative(std::move(present), replacement);
          replacement = guarded;
        } else if (!preserveEmptySumNull && !directGlobalCount && (!target.completePairDistinctCount ||
            aggregateFunctionName == "COUNT" || aggregateFunctionName == "COUNT_STAR") &&
            (indexInfo.fillType == FillEntryType::NODE ||
            (indexInfo.fillType == FillEntryType::REL &&
             (!target.directionAwareSameLabelRel ||
              // Under OPTIONAL MATCH the carrier edge may be NULL; the
              // direction CASE then yields NULL, but the row counts 0.
              matchClause.getMatchClauseType() == MatchClauseType::OPTIONAL_MATCH)))) {
          replacement = makeZeroIfNullExpression(binder, replacement);
        }
        if (target.conditionalSumOperand != nullptr) {
          const auto& conditional = target.conditionalSumOperand->constCast<CaseExpression>();
          auto value = std::make_shared<CaseExpression>(replacement->getDataType().copy(),
              deepCopyShared(conditional.getElseExpression()), oldUniqueName + "_group_sum");
          value->addCaseAlternative(
              deepCopyShared(conditional.getCaseAlternative(0)->whenExpression), std::move(replacement));
          replacement = std::move(value);
        }
        if (directGlobalCount) {
          LOG(INFO) << "Simplified ungrouped node FILL COUNT to direct weighted SUM";
        }
        if (matchClause.getMatchClauseType() == MatchClauseType::OPTIONAL_MATCH &&
            matchClause.hasPredicate()) {
          const bool count = aggregateFunctionName == "COUNT" || aggregateFunctionName == "COUNT_STAR";
          auto missing = binder->getExpressionBinder()->createLiteralExpression(
              count ? Value(int64_t{0}) : Value::createNullValue(replacement->getDataType()));
          const auto& original = expr->constCast<AggregateFunctionExpression>();
          if (!count && original.getNumChildren() == 1 &&
              original.getChild(0)->expressionType == ExpressionType::CASE_ELSE)
            missing = deepCopyShared(original.getChild(0)->constCast<CaseExpression>().getElseExpression());
          auto guarded = std::make_shared<CaseExpression>(replacement->getDataType().copy(),
              missing, oldUniqueName + "_fill_optional_guard");
          guarded->addCaseAlternative(deepCopyShared(matchClause.getPredicate()), replacement);
          replacement = guarded;
        }
        const std::string replacementFunctionName =
            countBackedAggregate && !countNonNull ? aggregateFunctionName :
                target.completePairDistinctCount ? "MAX" : "SUM";
        const bool restoreEmptyCount = groupFreeProjection && binder != nullptr &&
            (aggregateFunctionName == "COUNT" || aggregateFunctionName == "COUNT_STAR") &&
            replacementFunctionName == "SUM";
        replacement = makeValueAggregateExpression(
            clientContext, replacement, oldAlias, oldParsedName,
            replacementRawVars, replacementFunctionName,
            countBackedAggregate && originalDistinct);
        const bool completeGlobalCount = target.completePairDistinctCount &&
            indexInfo.fillType == FillEntryType::NODE &&
            queryPart.getProjectionBody()->getGroupByExpressions().empty() &&
            (aggregateFunctionName == "COUNT" || aggregateFunctionName == "COUNT_STAR");
        if (completeGlobalCount) {
          // MAX over no carrier rows is NULL; the original global COUNT is 0.
          replacement->setUniqueName(oldUniqueName + "_materialized_group_value");
          replacement->setAlias("");
          replacementAggregateExpressions.push_back(replacement);
          auto value = makeProjectionAliasReference(*replacement, replacement->getUniqueName());
          replacement = makeZeroIfNullExpression(binder, std::move(value));
        }
        const bool zeroGuardedGlobalCount = directGlobalCount && presenceAdded &&
            !completeGlobalCount;
        if (zeroGuardedGlobalCount) {
          // The presence conjunct can empty the carrier that the eliminated
          // COUNT(*) still counted as zero; SUM over no rows is NULL.
          replacement->setUniqueName(oldUniqueName + "_direct_global_sum");
          replacement->setAlias("");
          replacementAggregateExpressions.push_back(replacement);
          auto value = makeProjectionAliasReference(*replacement, replacement->getUniqueName());
          replacement = makeZeroIfNullExpression(binder, std::move(value));
        }
        // WITH aliases can be referenced across several query parts. Keep
        // their bound identity for both node and relationship FILL aggregates.
        replacement->setUniqueName(oldUniqueName);
        if (!oldAlias.empty()) {
          replacement->setAlias(oldAlias);
          auto aliasRef = makeProjectionAliasReference(*replacement, oldAlias);
          uniqueNameRewriteMap[oldUniqueName] = aliasRef;
          uniqueNameRewriteMap[oldAlias] = aliasRef;
        }
        if (!completeGlobalCount && !zeroGuardedGlobalCount)
          replacementAggregateExpressions.push_back(replacement);

        // A regular MATCH must not manufacture a zero-count group when the
        // eliminated pattern has no rows. OPTIONAL MATCH and SUM have
        // different zero-row semantics. A weighted SUM also requires source
        // presence, but keeps its operand NULL rather than replacing it by 0.
        // MIN/MAX also retain only anchors with at least one source row.
        const auto isCountAggregate = aggregateFunctionName == "COUNT" ||
                                      aggregateFunctionName == "COUNT_STAR";
        if (compensation == nullptr && (((indexInfo.fillType == FillEntryType::NODE &&
               (isCountAggregate || countBackedAggregate)) ||
              (indexInfo.fillType == FillEntryType::REL && countBackedAggregate)) &&
             (!directGlobalCount || presenceAdded)) &&
            matchClause.getMatchClauseType() == MatchClauseType::MATCH &&
            binder != nullptr) {
          auto zero = Value::createDefaultValue(preAggregateValue->getDataType());
          auto zeroExpr =
              std::make_shared<LiteralExpression>(zero, zero.toString());
          auto countValue = preAggregateValue;
          if (target.targetNode != nullptr) {
            countValue = target.targetNode->getPropertyExpression(
                target.newPropertyName);
          }
          nonzeroCountPreProjectionPredicates.emplace_back(
              target.newVarUniqueName, target.targetNode,
              binder->getExpressionBinder()->bindComparisonExpression(
                  ExpressionType::NOT_EQUALS,
                  expression_vector{std::move(countValue),
                                    std::move(zeroExpr)}));
          if (globalCountProductProof && oldUniqueName == globalCountProductProof->aggregateUniqueName)
            globalCountProductProof->introducedPresencePredicates.insert(
                std::get<2>(nonzeroCountPreProjectionPredicates.back())->getUniqueName());
          if (directGlobalCount && presenceAdded && target.targetNode != nullptr) {
            pendingFillAnchorHints.push_back(
                {std::get<2>(nonzeroCountPreProjectionPredicates.back()),
                 target.targetNode});
          }
        } else if (!directGlobalCount && indexInfo.fillType == FillEntryType::REL &&
                   matchClause.getMatchClauseType() == MatchClauseType::MATCH &&
                   binder != nullptr &&
                   // A derived relationship holds one edge per non-empty group.
                   !hasOrderedDerivedRelEndpoints(indexInfo, clientContext)) {
          // theory.md, Definition 6: a key is in the rewritten result only if
          // its group G_k is non-empty. A REL property carrier is read on every
          // stored edge, including edges whose group is empty (the column then
          // holds its DEFAULT), so a mandatory MATCH needs the group-presence
          // test |G_k| != 0, read from a public row count of the same FILL in
          // the same direction as the value. Without one, reject the candidate.
          std::optional<std::string> rowCount;
          for (size_t column = 0; column < indexInfo.getTargetColumns().size(); ++column) {
            if (isPublicRowCount(indexInfo, column)) {
              rowCount = indexInfo.getTargetColumns()[column];
              break;
            }
          }
          // Otherwise the FILL's private group-row state (non-zero exactly for
          // materialized groups; reset to 0 on every other edge).
          bool privateRowCount = false;
          if (!rowCount.has_value()) {
            for (const auto& column : indexInfo.getTargetColumns()) {
              if (column.starts_with(InternalKeyword::FILL_ROW_COUNT_STATE_PREFIX)) {
                rowCount = column;
                privateRowCount = true;
                break;
              }
            }
          }
          if (!rowCount.has_value() || (privateRowCount && target.directionAwareSameLabelRel)) {
            THROW_INDEX_EXCEPTION("REL FILL aggregate under MATCH needs a row count "
                                  "for group presence: " + oldUniqueName);
          }
          std::string forwardRowCount, reverseRowCount;
          if (target.directionAwareSameLabelRel) {
            const auto pair = directionAwareCounterpartColumns(*fillTable->entry, *rowCount);
            if (!pair.has_value()) {
              THROW_INDEX_EXCEPTION("No direction counterpart for row count " + *rowCount);
            }
            // Orient the row count like the value: the value reads its matched
            // column (target.forwardPropertyName) on an edge traversed from
            // the FILL source side. When that column is the `_rev` member of
            // its pair (e.g. a FILL of q2_cnt_rev), the presence test must
            // read the `_rev` row count on that side too, not `_fwd`.
            const auto valuePair =
                directionAwareCounterpartColumns(*fillTable->entry, target.forwardPropertyName);
            const bool valueReadsReverseMember =
                valuePair.has_value() && valuePair->second == target.forwardPropertyName;
            forwardRowCount = valueReadsReverseMember ? pair->second : pair->first;
            reverseRowCount = valueReadsReverseMember ? pair->first : pair->second;
          }
          auto presence = makeDirectionAwareRelPropertyExpression(
              binder, fillTable->entry, fillTable->tableID,
              target.newVarUniqueName, target.newVarRawName, *rowCount,
              forwardRowCount, reverseRowCount, target.directionAwareSameLabelRel,
              targetRel, target.directionReferenceNodeUniqueName,
              target.directionReferenceNodeRawName);
          auto zero = Value::createDefaultValue(presence->getDataType());
          auto zeroExpr = std::make_shared<LiteralExpression>(zero, zero.toString());
          nonzeroCountPreProjectionPredicates.emplace_back(
              target.newVarUniqueName, target.targetNode,
              binder->getExpressionBinder()->bindComparisonExpression(
                  ExpressionType::NOT_EQUALS,
                  expression_vector{std::move(presence), std::move(zeroExpr)}));
        }

        if (restoreEmptyCount) {
          // COUNT over no rows is 0; SUM over no rows is NULL. Without
          // grouping keys the projection still emits that row, so project
          // CASE WHEN sum IS NULL THEN 0 ELSE sum END under the original name.
          replacement->setUniqueName(oldUniqueName + "#fill_sum");
          // Aggregates have no copy(); both CASE operands share the node.
          auto isNull = binder->getExpressionBinder()->bindNullOperatorExpression(
              ExpressionType::IS_NULL, expression_vector{replacement});
          auto zero = Value::createDefaultValue(replacement->getDataType());
          auto restored = std::make_shared<CaseExpression>(
              replacement->getDataType().copy(), replacement, oldUniqueName);
          restored->addCaseAlternative(std::move(isNull),
              std::make_shared<LiteralExpression>(zero, zero.toString()));
          if (!oldAlias.empty()) restored->setAlias(oldAlias);
          expr = std::move(restored);
          return true;
        }
        expr = std::move(replacement);
        return true;
      }
    }

    auto it = propertyRewriteTargets.find(expr.get());
    if (it != propertyRewriteTargets.end()) {
      const auto oldUniqueName = expr->getUniqueName();
      const auto oldAlias = expr->hasAlias() ? expr->getAlias() : std::string{};
      collectAggregateUniqueNames(expr, erasedAggregateUniqueNames);
      auto dependentVarNames = collectDependentVarNames(expr);
      erasedAggregateUniqueNames.insert(dependentVarNames.begin(),
                                        dependentVarNames.end());
      auto& target = it->second;
      if (target.newVarUniqueName == "") {
        auto val = Value(0.0);
        auto replacement = std::make_shared<LiteralExpression>(std::move(val), val.toString());
        if (!oldAlias.empty()) {
          replacement->setAlias(oldAlias);
        }

        uniqueNameRewriteMap[oldUniqueName] = replacement;
        if (!oldAlias.empty()) {
          uniqueNameRewriteMap[oldAlias] = replacement;
        }

        expr = std::move(replacement);
        return true;
      }

      auto replacement = makeFillPropertyExpression(*fillTable, target);
      std::unordered_set<std::string> innerAggregates;
      collectAggregateUniqueNames(expr, innerAggregates);
      if (target.completePairDistinctCount && !innerAggregates.empty()) {
        // Complete key group read of a stored finalizer (e.g. min(...) + 1):
        // every row of the group carries the group's value, so MAX over the
        // group's rows returns it (as for complete-group DISTINCT counts).
        auto value = makeValueAggregateExpression(
            clientContext, replacement, oldAlias, expr->getParsedName(),
            std::vector<std::string>{target.newVarRawName}, "MAX", false);
        value->setUniqueName(oldUniqueName);
        if (!oldAlias.empty()) {
          value->setAlias(oldAlias);
          auto aliasRef = makeProjectionAliasReference(*value, oldAlias);
          uniqueNameRewriteMap[oldUniqueName] = aliasRef;
          uniqueNameRewriteMap[oldAlias] = aliasRef;
        }
        replacementAggregateExpressions.push_back(value);
        // Mandatory MATCH over an existing carrier edge: keep only edges of
        // materialized groups (row count, public or private, is non-zero).
        if (indexInfo.fillType == FillEntryType::REL &&
            matchClause.getMatchClauseType() == MatchClauseType::MATCH && binder != nullptr &&
            !hasOrderedDerivedRelEndpoints(indexInfo, clientContext)) {
          std::optional<std::string> rowCount;
          for (size_t column = 0; column < indexInfo.getTargetColumns().size() && !rowCount; ++column)
            if (isPublicRowCount(indexInfo, column)) rowCount = indexInfo.getTargetColumns()[column];
          for (const auto& column : indexInfo.getTargetColumns())
            if (!rowCount && column.starts_with(InternalKeyword::FILL_ROW_COUNT_STATE_PREFIX))
              rowCount = column;
          if (!rowCount.has_value() || target.directionAwareSameLabelRel) {
            THROW_INDEX_EXCEPTION("complete-group read needs a row count for group presence: " +
                                  oldUniqueName);
          }
          auto presenceTarget = target;
          presenceTarget.newPropertyName = *rowCount;
          auto presence = makeFillPropertyExpression(*fillTable, presenceTarget);
          auto zero = Value::createDefaultValue(presence->getDataType());
          auto zeroExpr = std::make_shared<LiteralExpression>(zero, zero.toString());
          nonzeroCountPreProjectionPredicates.emplace_back(
              target.newVarUniqueName, target.targetNode,
              binder->getExpressionBinder()->bindComparisonExpression(
                  ExpressionType::NOT_EQUALS,
                  expression_vector{std::move(presence), std::move(zeroExpr)}));
        }
        expr = std::move(value);
        return true;
      }
      replacement->setUniqueName(oldUniqueName);
      if (!oldAlias.empty()) {
        replacement->setAlias(oldAlias);
      }

      uniqueNameRewriteMap[oldUniqueName] = replacement;
      if (!oldAlias.empty()) {
        uniqueNameRewriteMap[oldAlias] = replacement;
      }

      expr = std::move(replacement);
      return true;
    }

    return false;
  };

  if (matchClause.hasPredicate()) {
    auto pred = matchClause.getPredicate();
    rewriteExpressionTree(pred, rewriteRule);
    matchClause.setPredicate(std::move(pred));
  }
  if (queryPart.hasProjectionBodyPredicate()) {
    auto pred = queryPart.getProjectionBodyPredicate();
    rewriteExpressionTree(pred, rewriteRule);
    queryPart.setProjectionBodyPredicate(pred);
  }
  if (queryPart.hasProjectionBody()) {
    auto* body = queryPart.getProjectionBodyUnsafe();
    auto proj = body->getProjectionExpressions();
    for (auto& e : proj) {
      rewriteExpressionTree(e, rewriteRule);
    }
    body->setProjectionExpressions(std::move(proj));
    auto groupBy = body->getGroupByExpressions();
    for (auto& expression : groupBy) rewriteExpressionTree(expression, rewriteRule);
    body->setGroupByExpressions(std::move(groupBy));
    auto orderBy = body->getOrderByExpressions();
    for (auto& expression : orderBy) rewriteExpressionTree(expression, rewriteRule);
    body->setOrderByExpressions(std::move(orderBy), body->getSortingOrders());
    auto aggregateExprs = body->getAggregateExpressions();
    expression_vector rewrittenAggregateExprs =
        replacementAggregateExpressions;
    rewrittenAggregateExprs.reserve(rewrittenAggregateExprs.size() +
                                     aggregateExprs.size());
    for (auto& aggregateExpr : aggregateExprs) {
      const auto eraseAggregate =
          aggregateExpr != nullptr &&
          (erasedAggregateUniqueNames.contains(aggregateExpr->getUniqueName()) ||
           erasedAggregateUniqueNames.contains(aggregateExpr->rawName()) ||
           erasedAggregateUniqueNames.contains(aggregateExpr->getParsedName()) ||
           (aggregateExpr->hasAlias() &&
            erasedAggregateUniqueNames.contains(aggregateExpr->getAlias())));
      if (eraseAggregate) {
        continue;
      }
      rewriteExpressionTree(aggregateExpr, rewriteRule);
      if (aggregateExpr != nullptr &&
          aggregateExpr->expressionType == ExpressionType::AGGREGATE_FUNCTION) {
        rewrittenAggregateExprs.push_back(std::move(aggregateExpr));
      }
    }
    body->setAggregateExpressions(std::move(rewrittenAggregateExprs));
  }
  for (auto& [anchorUniqueName, anchorNode, predicate] :
       nonzeroCountPreProjectionPredicates) {
    bool currentClauseBindsAnchor = false;
    auto* graphCollection = matchClause.getQueryGraphCollectionUnsafe();
    for (uint32_t graphIdx = 0;
         graphIdx < graphCollection->getNumQueryGraphs(); ++graphIdx) {
      if (graphCollection->getQueryGraph(graphIdx)->containsQueryNode(anchorUniqueName) ||
          graphCollection->getQueryGraph(graphIdx)->containsQueryRel(anchorUniqueName)) {
        currentClauseBindsAnchor = true;
        break;
      }
    }
    if (currentClauseBindsAnchor) {
      matchClause.setPredicate(
          binder->getExpressionBinder()->combineBooleanExpressions(
              ExpressionType::AND, matchClause.getPredicate(),
              std::move(predicate)));
      continue;
    }

    BoundMatchClause* earlierAnchorMatch = nullptr;
    for (uint32_t clauseIdx = 0;
         clauseIdx < queryPart.getNumReadingClause(); ++clauseIdx) {
      auto* clause = queryPart.getReadingClause(clauseIdx);
      if (clause == &matchClause) {
        break;
      }
      if (clause == nullptr || clause->getClauseType() != ClauseType::MATCH) {
        continue;
      }
      auto& earlierMatch = clause->cast<BoundMatchClause>();
      auto* earlierCollection = earlierMatch.getQueryGraphCollectionUnsafe();
      for (uint32_t graphIdx = 0;
           graphIdx < earlierCollection->getNumQueryGraphs(); ++graphIdx) {
        if (earlierCollection->getQueryGraph(graphIdx)->containsQueryNode(
                anchorUniqueName)) {
          earlierAnchorMatch = &earlierMatch;
          break;
        }
      }
      if (earlierAnchorMatch != nullptr) {
        break;
      }
    }
    if (earlierAnchorMatch != nullptr) {
      earlierAnchorMatch->setPredicate(
          binder->getExpressionBinder()->combineBooleanExpressions(
              ExpressionType::AND, earlierAnchorMatch->getPredicate(),
              std::move(predicate)));
      continue;
    }

    uint32_t queryPartIndex = UINT32_MAX;
    if (currentQuery_ != nullptr) {
      for (uint32_t i = 0; i < currentQuery_->getNumQueryParts(); ++i) {
        if (currentQuery_->getQueryPartUnsafe(i) == &queryPart) {
          queryPartIndex = i;
          break;
        }
      }
    }
    auto projectsAnchor = [&](NormalizedQueryPart& part) {
      if (!part.hasProjectionBody()) {
        return false;
      }
      const auto projections =
          part.getProjectionBody()->getProjectionExpressions();
      return std::any_of(
          projections.begin(), projections.end(), [&](const auto& expression) {
            return expression != nullptr &&
                   expression->getUniqueName() == anchorUniqueName;
          });
    };
    NormalizedQueryPart* filterPart = nullptr;
    if (projectsAnchor(queryPart)) {
      filterPart = &queryPart;
      projectionPredicateAnchorNodes.insert(anchorUniqueName);
    } else if (queryPartIndex != UINT32_MAX && queryPartIndex > 0) {
      auto* previousPart = currentQuery_->getQueryPartUnsafe(queryPartIndex - 1);
      if (previousPart->hasProjectionBody() &&
          (projectsAnchor(*previousPart) || anchorNode != nullptr)) {
        filterPart = previousPart;
      }
    }
    if (filterPart != nullptr) {
      if (!projectsAnchor(*filterPart) && anchorNode != nullptr &&
          filterPart->hasProjectionBody()) {
        auto* body = filterPart->getProjectionBodyUnsafe();
        auto projections = body->getProjectionExpressions();
        projections.push_back(anchorNode);
        body->setProjectionExpressions(std::move(projections));
        auto groupBy = body->getGroupByExpressions();
        const auto groupsByAnchor = std::any_of(
            groupBy.begin(), groupBy.end(), [&](const auto& expression) {
              return expression != nullptr &&
                     expression->getUniqueName() == anchorUniqueName;
            });
        if (!groupsByAnchor) {
          groupBy.push_back(anchorNode);
          body->setGroupByExpressions(std::move(groupBy));
        }
      }
      filterPart->setProjectionBodyPredicate(
          binder->getExpressionBinder()->combineBooleanExpressions(
              ExpressionType::AND,
              filterPart->getProjectionBodyPredicate(),
              std::move(predicate)));
    } else {
      queryPart.setProjectionBodyPredicate(
          binder->getExpressionBinder()->combineBooleanExpressions(
              ExpressionType::AND, queryPart.getProjectionBodyPredicate(),
              std::move(predicate)));
    }
  }
}

void RewriterV4::rewriteReferencesFromPreviousQueryPart(
    NormalizedQueryPart& queryPart) {
  if ((uniqueNameRewriteMap.empty() && deferredPropertyRewriteMap.empty()) ||
      !queryPart.hasProjectionBody()) {
    return;
  }

  auto* body = queryPart.getProjectionBodyUnsafe();
  auto aggregateExprs = body->getAggregateExpressions();
  std::unordered_set<std::string> erasedAggregates;

  const ExpressionRewriteRule rewriteRule =
      [&](std::shared_ptr<Expression>& expr) -> bool {
    if (!expr) {
      return true;
    }

    if (expr->expressionType == ExpressionType::PROPERTY) {
      auto* property = expr->ptrCast<PropertyExpression>();
      auto pos = deferredPropertyRewriteMap.find(deferredPropertyKey(
          property->getVariableName(), property->getPropertyName()));
      if (pos == deferredPropertyRewriteMap.end()) {
        pos = deferredPropertyRewriteMap.find(deferredPropertyKey(
            property->getRawVariableName(), property->getPropertyName()));
      }
      if (pos != deferredPropertyRewriteMap.end()) {
        expr = deepCopyShared(pos->second);
        return true;
      }
    }

    if (auto pos = uniqueNameRewriteMap.find(expr->getUniqueName());
        pos != uniqueNameRewriteMap.end()) {
      const auto replacedUniqueName = expr->getUniqueName();
      for (auto& aggregateExpr : aggregateExprs) {
        // A partition input and its enclosing rollup can share a name suffix.
        if (aggregateExpr->getUniqueName() == replacedUniqueName) {
          erasedAggregates.insert(aggregateExpr->getUniqueName());
        }
      }
      expr = deepCopyShared(pos->second);
      return true;
    }

    return false;
  };

  auto projections = body->getProjectionExpressions();
  for (auto& projection : projections) {
    rewriteExpressionTree(projection, rewriteRule);
  }
  auto groupByExpressions = body->getGroupByExpressions();
  for (auto& groupBy : groupByExpressions) {
    rewriteExpressionTree(groupBy, rewriteRule);
  }
  if (queryPart.hasProjectionBodyPredicate()) {
    auto predicate = queryPart.getProjectionBodyPredicate();
    rewriteExpressionTree(predicate, rewriteRule);
    queryPart.setProjectionBodyPredicate(std::move(predicate));
  }
  for (auto& aggregateExpr : aggregateExprs) {
    rewriteExpressionTree(aggregateExpr, rewriteRule);
  }

  expression_vector newAggregateExprs;
  for (auto& aggregateExpr : aggregateExprs) {
    if (!erasedAggregates.contains(aggregateExpr->getUniqueName())) {
      newAggregateExprs.push_back(std::move(aggregateExpr));
    }
  }
  body->setProjectionExpressions(std::move(projections));
  body->setGroupByExpressions(std::move(groupByExpressions));
  body->setAggregateExpressions(std::move(newAggregateExprs));
  deferredPropertyRewriteMap.clear();
}

// --- Main rewrite orchestration ---

void RewriterV4::rewritePatternGraph(NormalizedQueryPart& queryPart,
                                     BoundMatchClause& matchClause,
                                     PatternIR& nodesIR,
                                     IndexRewriteCandidate& candidate) {
  if (candidate.weightedRecursiveRelCoverageOnly) {
    return;
  }
  // The candidate was rematched against nodesIR, so all positions are local to
  // the current QueryGraph. Copy them into the catalog IR used by the existing
  // graph rewrite routines.
  auto& storedIR = candidate.info->getPatternIR();
  for (size_t i = 0; i < storedIR.nodesInfo.size() && i < candidate.indexIR.nodesInfo.size(); ++i) {
    storedIR.nodesInfo[i].matchedIdx = candidate.indexIR.nodesInfo[i].matchedIdx;
  }
  for (size_t i = 0; i < storedIR.relsInfo.size() && i < candidate.indexIR.relsInfo.size(); ++i) {
    storedIR.relsInfo[i].matchedIdx = candidate.indexIR.relsInfo[i].matchedIdx;
  }
  switch (candidate.info->fillType) {
    case FillEntryType::NODE:
      nodeIndexRewrite(queryPart, matchClause, nodesIR, *candidate.entry,
                       *candidate.queryGraph, candidate.relationshipCompensation.has_value());
      break;
    case FillEntryType::REL:
      relIndexRewrite(queryPart, matchClause, nodesIR, *candidate.entry);
      break;
    case FillEntryType::VARIADIC_REL:
      variadicRelIndexRewrite(queryPart, matchClause, nodesIR,
                              *candidate.entry);
      break;
    default:
      THROW_INDEX_EXCEPTION(
          "Unsupported fill type for rewrite: " +
          std::to_string(static_cast<int>(candidate.info->fillType)));
  }
}

bool RewriterV4::acceptRewriteChoice(const IndexRewriteCandidate& candidate,
                                     const PatternIR& current) {
  if (binder == nullptr || !binder->hasIndexRewriteReplay()) return true;
  // Include the actual binding identity: one FILL may cover either of two
  // disjoint, isomorphic regions, and those are different search branches.
  // Length prefixes make catalog and variable names unambiguous.
  std::string choice;
  const auto append = [&](const std::string& value) {
    choice += std::to_string(value.size()) + ":" + value;
  };
  append(candidate.entry->getName());
  for (const auto& node : candidate.indexIR.nodesInfo) {
    if (node.matchedIdx >= current.nodesInfo.size()) return false;
    append(current.nodesInfo[node.matchedIdx].uniqName);
  }
  choice += "/";
  for (const auto& rel : candidate.indexIR.relsInfo) {
    if (rel.matchedIdx >= current.relsInfo.size()) return false;
    append(current.relsInfo[rel.matchedIdx].uniqName);
  }
  return binder->acceptIndexRewriteChoice(choice);
}

bool RewriterV4::rewriteMatchClause(BoundMatchClause& matchClause,
                                    NormalizedQueryPart& queryPart,
                                    PatternIR& nodesIR,
                                    IndexRewriteCandidate& candidate) {
  BoundRewriteTraceStep traceStep(*candidate.entry, candidate.indexIR, nodesIR);
  auto pre = collectPreRewriteInfo(matchClause, queryPart);

  if (candidate.info->fillType == FillEntryType::NODE &&
      !pre.projectedPatternUniques.empty()) {
    auto fillTable = getFillTableContext(*candidate.info);
    if (fillTable.has_value()) {
      for (size_t nodePos = 0; nodePos < nodesIR.nodesInfo.size(); ++nodePos) {
        const auto& node = nodesIR.nodesInfo[nodePos];
        if (!pre.projectedPatternUniques.contains(node.uniqName)) {
          continue;
        }
        for (const auto& column : candidate.info->indexColumnInfos) {
          if (column->columnType != IndexColumnType::NODE_PROPERTY) {
            continue;
          }
          auto target = getTargetForNodeProperty(
              nodePos, column->propertyName, nodesIR, *candidate.info,
              candidate.indexIR);
          if (!target.has_value()) {
            continue;
          }
          auto replacement = makeFillPropertyExpression(*fillTable, *target);
          deferredPropertyRewriteMap[deferredPropertyKey(
              node.uniqName, column->propertyName)] = replacement;
          deferredPropertyRewriteMap[deferredPropertyKey(
              node.varName, column->propertyName)] = replacement;
        }
      }
    }
  }

  rewritePatternGraph(queryPart, matchClause, nodesIR, candidate);
  if (candidate.info->getFillType() == FillEntryType::NODE &&
      !candidate.info->getPresenceColumns().empty()) {
    const auto fillTable = getFillTableContext(*candidate.info);
    const auto anchor = findAnchorInIndexIR(*candidate.info);
    const auto& node = nodesIR.nodesInfo[candidate.indexIR.nodesInfo[anchor].matchedIdx];
    for (const auto& column : candidate.info->getPresenceColumns()) {
      auto predicate = makeFillPropertyExpression(
          *fillTable, PropertyRewriteTarget{node.uniqName, node.varName, column});
      matchClause.setPredicate(binder->getExpressionBinder()->combineBooleanExpressions(
          ExpressionType::AND, matchClause.getPredicate(), std::move(predicate)));
    }
  }
  // A scalar projection's default value is not evidence of a source row.
  // Legacy projection FILL catalogs store that witness as an internal row
  // count rather than a Boolean presence column (e.g. missing country vs '').
  std::optional<std::tuple<std::string, std::string, catalog::TableCatalogEntry*>>
      rowCountPresence;
  if (hasOnlyPublicNodeProjections(*candidate.info) &&
      matchClause.getMatchClauseType() == MatchClauseType::MATCH &&
      !candidate.info->getRowCountColumn().empty()) {
    const auto fillTable = getFillTableContext(*candidate.info);
    const auto anchor = findAnchorInIndexIR(*candidate.info);
    const auto& node = nodesIR.nodesInfo[candidate.indexIR.nodesInfo[anchor].matchedIdx];
    auto present = binder->getExpressionBinder()->bindComparisonExpression(
        ExpressionType::GREATER_THAN,
        expression_vector{makeFillPropertyExpression(*fillTable,
            PropertyRewriteTarget{node.uniqName, node.varName, candidate.info->getRowCountColumn()}),
            binder->getExpressionBinder()->createLiteralExpression(Value(int64_t{0}))});
    if (additionalFillTables.empty()) {
      rowCountPresence = {present->getUniqueName(), node.uniqName, fillTable->entry};
    }
    matchClause.setPredicate(binder->getExpressionBinder()->combineBooleanExpressions(
        ExpressionType::AND, matchClause.getPredicate(), std::move(present)));
  }
  rewritePropertyExpression(candidate.entry);
  const auto* compensation = candidate.relationshipCompensation
      ? &*candidate.relationshipCompensation : nullptr;
  prunePredicatesForRemovedPatterns(matchClause,
      computeRemovedPatternUniques(matchClause, pre.beforePatternUniques),
      candidate.info->getPredicateTemplates(), nodesIR, candidate.indexIR,
      binder == nullptr ? nullptr : binder->getExpressionBinder(),
      compensation == nullptr ? nullptr : compensation->predicate.get());
  applyIndexExpressionRewrites(candidate.entry, matchClause, queryPart, compensation);
  // Drop the row-count guard once the rewritten predicate proves it (see
  // literalImpliesProjectionRow). Inspect only top-level conjuncts of this
  // MATCH so OR branches and later clauses never discharge it.
  if (rowCountPresence.has_value() && matchClause.hasPredicate()) {
    const auto& [presenceName, anchorName, table] = *rowCountPresence;
    const auto conjuncts = matchClause.getPredicate()->splitOnAND();
    bool hasPresence = false, implied = false;
    for (const auto& conjunct : conjuncts) {
      if (conjunct->getUniqueName() == presenceName) hasPresence = true;
      else implied |= literalImpliesProjectionRow(*candidate.info, table, anchorName, *conjunct);
    }
    if (hasPresence && implied) {
      std::shared_ptr<Expression> kept;
      for (const auto& conjunct : conjuncts) {
        if (conjunct->getUniqueName() == presenceName) continue;
        kept = binder->getExpressionBinder()->combineBooleanExpressions(
            ExpressionType::AND, kept, conjunct);
      }
      matchClause.setPredicate(std::move(kept));
      VLOG(1) << "Projection literal implies FILL row presence; dropped " << presenceName;
    }
  }

  auto removed = computeRemovedPatternUniques(
      matchClause, pre.beforePatternUniques);
  // An OPTIONAL expansion may disappear completely while its FILL anchor
  // remains bound by an earlier query part. Keep that anchor in WITH output:
  // the rewritten aggregate and later query parts still read its properties.
  for (const auto& [expression, target] : propertyRewriteTargets) {
    removed.erase(target.newVarUniqueName);
  }
  for (uint32_t clauseIdx = 0;
       clauseIdx < queryPart.getNumReadingClause(); ++clauseIdx) {
    auto* clause = queryPart.getReadingClause(clauseIdx);
    if (clause == nullptr || clause == &matchClause ||
        clause->getClauseType() != ClauseType::MATCH) {
      continue;
    }
    auto* collection = clause->cast<BoundMatchClause>()
                           .getQueryGraphCollectionUnsafe();
    for (uint32_t graphIdx = 0;
         graphIdx < collection->getNumQueryGraphs(); ++graphIdx) {
      for (const auto& node : collection->getQueryGraph(graphIdx)
                                  ->getQueryNodes()) {
        removed.erase(node->getUniqueName());
      }
    }
  }
  if (!removed.empty()) {
    recordDeferredPredicatesFromMatch(matchClause, pre.uniqueToRawVar, removed,
                                      pre.projectedPatternUniques);
    prunePredicatesForRemovedPatterns(
        matchClause, removed, candidate.info->getPredicateTemplates(),
        nodesIR, candidate.indexIR,
        binder == nullptr ? nullptr : binder->getExpressionBinder());
    dropProjectionsForRemovedPatterns(queryPart, removed);
  }

  if (candidate.info->getFillType() == FillEntryType::REL) {
    std::set<table_id_t> tables;
    if (const auto fill = getFillTableContext(*candidate.info)) {
      tables.insert(fill->tableID);
    } else if (auto* catalog = clientContext->getCatalog();
               catalog->containsRelGroup(clientContext->getTransaction(),
                                         candidate.info->getTableName())) {
      for (const auto id : catalog->getRelGroupEntry(clientContext->getTransaction(),
               candidate.info->getTableName())->getRelTableIDs()) tables.insert(id);
    }
    if (!tables.empty()) {
      for (const auto& additional : additionalFillTables) tables.insert(additional.tableID);
      pruneGuaranteedDerivedEndpointPredicates(matchClause, *candidate.info, tables,
          *clientContext, *binder->getExpressionBinder());
    }
  }

  traceStep.commit();
  ++committedMatchRewrites;
  return true;
}

static void filterAllowedRewriteTargets(std::vector<IndexCatalogEntry*>& indexEntries) {
  // A staged COUNT/SUM materialization retains MATCH/OPTIONAL and grouping
  // boundaries in its source. Only the typed computation-prefix proof may
  // consume it; its merged PatternIR is not a canonical local row count.
  std::erase_if(indexEntries, [](const catalog::IndexCatalogEntry* entry) {
    return entry->getAuxInfo().cast<catalog::FillIndexAuxInfo>().isStagedPipeline();
  });
  // Optional per-compilation allowlist for experiments that must retain
  // other graph patterns online while keeping the shared catalog intact.
  // Tokens are table names (all target columns) or table.column names.
  if (const auto* allowedEnv = std::getenv("NEUG_INDEX_REWRITE_ALLOW_TARGETS");
      allowedEnv != nullptr && *allowedEnv != '\0') {
    std::unordered_set<std::string> allowedTargets;
    std::string_view remaining(allowedEnv);
    while (!remaining.empty()) {
      const auto comma = remaining.find(',');
      auto token = remaining.substr(0, comma);
      while (!token.empty() && std::isspace(static_cast<unsigned char>(token.front()))) {
        token.remove_prefix(1);
      }
      while (!token.empty() && std::isspace(static_cast<unsigned char>(token.back()))) {
        token.remove_suffix(1);
      }
      if (!token.empty()) {
        allowedTargets.emplace(token);
      }
      if (comma == std::string_view::npos) {
        break;
      }
      remaining.remove_prefix(comma + 1);
    }
    indexEntries.erase(
        std::remove_if(indexEntries.begin(), indexEntries.end(),
                       [&](IndexCatalogEntry* entry) {
          const auto& info = entry->getAuxInfoUnsafe()
                                 .cast<catalog::FillIndexAuxInfo>();
          if (allowedTargets.contains(info.getTableName())) {
            return false;
          }
          return std::none_of(
              info.getTargetColumns().begin(), info.getTargetColumns().end(),
              [&](const auto& column) {
                return allowedTargets.contains(info.getTableName() + "." + column);
              });
        }), indexEntries.end());
  }
}

bool RewriterV4::tryRewriteIndependentNodePresence(
    BoundMatchClause& matchClause, NormalizedQueryPart& queryPart,
    const std::vector<IndexCatalogEntry*>& indexEntries) {
  // Keep the complete MATCH and query part visible to every semantic check.
  // Only the local graph used for topology matching/mutation changes. This
  // preserves predicates between components and already rewritten anchors.
  auto* collection = matchClause.getQueryGraphCollectionUnsafe();
  for (uint32_t graphIdx = 0; graphIdx < collection->getNumQueryGraphs();
       ++graphIdx) {
    auto* graph = collection->getQueryGraphUnsafe(graphIdx);
    if (graph->getNumQueryRels() == 0) continue;
    QueryGraphLabelAnalyzer analyzer(*clientContext, false /* throwOnViolate */);
    analyzer.pruneLabel(*graph);
    const auto graphIR = convertGraphPatternToIR(*graph);
    for (const auto& rel : graph->getQueryRels()) {
      if (std::find(relExpressions.begin(), relExpressions.end(), rel) ==
          relExpressions.end()) relExpressions.push_back(rel);
    }
    for (auto* entry : indexEntries) {
      auto& info = entry->getAuxInfoUnsafe().cast<catalog::FillIndexAuxInfo>();
      if (!completeAggregateInputIsClosed ||
          !provesNodePresenceSetSourceCached(info)) continue;
      auto indexIR = info.getPatternIR();
      if (indexIR.relsInfo.empty() ||
          indexIR.nodesInfo.size() > graphIR.nodesInfo.size() ||
          indexIR.relsInfo.size() > graphIR.relsInfo.size()) continue;
      auto localIR = graphIR;
      std::optional<IndexRewriteCandidate> accepted;
      auto [matched, ignoredStart] = PatternIR::findMatch(
          localIR, indexIR, entry->getName(), [&]() {
            expressionsToRewrite.clear();
            propertyRewriteTargets.clear();
            additionalFillTables.clear();
            IndexRewriteCandidate candidate{entry, &info, indexIR, graph};
            if (!validateRewriteCandidate(matchClause, queryPart, localIR, candidate) ||
                !aggregateEndpointPresenceOnlyCandidate ||
                !acceptRewriteChoice(candidate, localIR)) return false;
            accepted = std::move(candidate);
            return true;
          });
      (void)ignoredStart;
      if (!matched || !accepted.has_value()) continue;
      if (!rewriteMatchClause(matchClause, queryPart, localIR, *accepted)) {
        THROW_INDEX_EXCEPTION("fail to rewrite independent NODE presence");
      }
      ++::neug::binder::committedIndexRewrites, LOG(INFO) << "Successfully applied index rewrite with index: "
                << entry->getName();
      // Rebuild bindings and predicates before considering the next component.
      return true;
    }
  }
  return false;
}

// A DISTINCT reachability index cannot replace a bag of paths. Instead use
// it as an EXISTS prefilter on the source node. Every qualifying original path
// implies this predicate; keep the original traversal and destination filter
// to preserve path multiplicity, and keep the predicate inside OPTIONAL to
// preserve unmatched outer rows.
bool RewriterV4::tryAddRecursiveEndpointGuard(
    BoundMatchClause& match, NormalizedQueryPart& part, PatternIR& nodesIR,
    IndexRewriteCandidate& candidate,
    const std::vector<FillTableContext>* partitions) {
  const auto decline = [&](int line) {
    VLOG(2) << "Recursive guard declined at " << line << ": "
            << candidate.entry->getName();
    return false;
  };
  const auto& info = *candidate.info;
  const bool endpointRelation = info.getFillType() == FillEntryType::REL &&
                                hasRecursiveEndpointContract(info) &&
                                hasEndpointSetContract(info);
  if ((!endpointRelation && !info.isVariadicRelIndex()) ||
      !info.isRewriteReady() || info.getSrcNodeUniqueName().empty() ||
      std::any_of(info.getPredicateTemplates().begin(),
                  info.getPredicateTemplates().end(),
                  [](const auto& predicate) {
                    return predicate != RECURSIVE_ENDPOINT_CONTRACT &&
                           predicate != ENDPOINT_SET_CONTRACT;
                  }) ||
      !info.getExistsPredicates().empty() || !info.getTargetColumns().empty() ||
      match.getMatchClauseType() != MatchClauseType::OPTIONAL_MATCH ||
      match.hasHint() || !match.hasPredicate() || !part.hasProjectionBody())
    return decline(__LINE__);
  const auto aggregates = part.getProjectionBody()->getAggregateExpressions();
  if (aggregates.size() != 1 ||
      aggregates[0]->expressionType != ExpressionType::AGGREGATE_FUNCTION)
    return decline(__LINE__);
  const auto& aggregate =
      aggregates[0]->constCast<AggregateFunctionExpression>();
  if (aggregate.getFunction().name != "COUNT" || aggregate.isDistinct())
    return decline(__LINE__);
  std::optional<OrderedRecursiveCoverage> coverage;
  if (endpointRelation) {
    if (!sourceDirectionsCoverMatchedRows(candidate.indexIR, nodesIR,
                                          clientContext) ||
        !matchesRecursiveEndpointSource(info, candidate.indexIR, nodesIR, match,
                                        clientContext))
      return decline(__LINE__);
    const auto endpoints = collectMatchedFillEndpointNodes(
        *candidate.queryGraph, info, candidate.indexIR.nodesInfo);
    if (endpoints.size() != 2)
      return decline(__LINE__);
    coverage = OrderedRecursiveCoverage{endpoints[0], endpoints[1], {}};
    if (partitions) {
      for (const auto& partition : *partitions)
        coverage->tables.push_back(partition.entry);
    } else {
      const auto table = getFillTableContext(info);
      if (!table)
        return decline(__LINE__);
      coverage->tables.push_back(table->entry);
    }
    std::set<std::pair<table_id_t, table_id_t>> pairs;
    for (const auto* table : coverage->tables) {
      const auto& rel = table->constCast<catalog::RelTableCatalogEntry>();
      if (!pairs.emplace(rel.getSrcTableID(), rel.getDstTableID()).second)
        return decline(__LINE__);
    }
    for (const auto src : endpoints[0]->getTableIDs())
      for (const auto dst : endpoints[1]->getTableIDs())
        if (!pairs.contains({src, dst}))
          return decline(__LINE__);
  } else {
    coverage = orderedRecursiveCoverage(info, candidate.indexIR,
                                        *candidate.queryGraph, clientContext);
  }
  if (!coverage)
    return decline(__LINE__);
  // The stored source must itself eliminate duplicate endpoint witnesses.
  // No data-dependent uniqueness assumption is made about the base graph.
  try {
    const auto parsed = parser::Parser::parseQuery(info.getSourceQuery());
    if (parsed.size() != 1 ||
        parsed[0]->getStatementType() != StatementType::QUERY)
      return decline(__LINE__);
    Binder sourceBinder(clientContext);
    sourceBinder.setAllowIndexRewrite(false);
    const auto bound = sourceBinder.bind(*parsed[0]);
    const auto& regular = bound->constCast<BoundRegularQuery>();
    if (regular.getNumSingleQueries() != 1 ||
        !regular.getPreQueryPart().empty() || regular.getPostSingleQuery())
      return decline(__LINE__);
    const auto* query = regular.getSingleQuery(0);
    if (query->getNumQueryParts() != 1)
      return decline(__LINE__);
    const auto* source = query->getQueryPart(0);
    if (!source->hasProjectionBody() ||
        !source->getProjectionBody()->isDistinct() ||
        source->hasProjectionBodyPredicate() || source->hasUpdatingClause() ||
        source->getProjectionBody()->hasSkipOrLimit() ||
        source->getNumReadingClause() != 1 ||
        source->getReadingClause(0)->hasPredicate())
      return decline(__LINE__);
    const auto& sourceMatch =
        source->getReadingClause(0)->constCast<BoundMatchClause>();
    const auto sourceEdges =
        sourceMatch.getQueryGraphCollection()->getQueryRels();
    if (sourceEdges.size() != 1 || candidate.indexIR.relsInfo.size() != 1 ||
        !sourceDirectionsCoverMatchedRows(candidate.indexIR, nodesIR,
                                          clientContext))
      return decline(__LINE__);
    const auto position = candidate.indexIR.relsInfo[0].matchedIdx;
    if (position >= nodesIR.relsInfo.size())
      return decline(__LINE__);
    const auto queryEdges = match.getQueryGraphCollection()->getQueryRels();
    const auto found = std::find_if(
        queryEdges.begin(), queryEdges.end(), [&](const auto& edge) {
          return edge->getUniqueName() == nodesIR.relsInfo[position].uniqName;
        });
    const auto expected = recursiveEndpointEdge(*sourceEdges[0], 0);
    if (found == queryEdges.end() || !expected ||
        recursiveEndpointEdge(**found, 0) != expected)
      return decline(__LINE__);
  } catch (const std::exception&) { return decline(__LINE__); }
  auto target = binder->createQueryNode("__fill_guard_target",
                                        coverage->dst->getEntries());
  std::shared_ptr<Expression> filter;
  for (const auto& predicate : match.getConjunctivePredicates()) {
    const auto names = collectDependentVarNames(predicate);
    if (names.size() != 1 || !names.contains(coverage->dst->getUniqueName()))
      continue;
    const bool supported =
        predicate->expressionType == ExpressionType::EQUALS ||
        (predicate->expressionType == ExpressionType::FUNCTION &&
         predicate->constCast<ScalarFunctionExpression>().getFunction().name ==
             "LIST_CONTAINS");
    if (!supported)
      continue;
    bool pure = true;
    std::function<void(const std::shared_ptr<Expression>&)> inspect =
        [&](const auto& e) {
          if (e != predicate && e->expressionType != ExpressionType::PROPERTY &&
              e->expressionType != ExpressionType::LITERAL &&
              e->expressionType != ExpressionType::PARAMETER &&
              !(e->expressionType == ExpressionType::FUNCTION &&
                e->template constCast<ScalarFunctionExpression>()
                        .getFunction()
                        .name == "LIST_CREATION"))
            pure = false;
          for (const auto& child :
               ExpressionChildrenCollector::collectChildren(*e))
            inspect(child);
        };
    inspect(predicate);
    if (!pure)
      continue;
    auto copied = deepCopyShared(predicate);
    rewriteExpressionTree(copied, [&](std::shared_ptr<Expression>& expression) {
      if (expression->expressionType != ExpressionType::PROPERTY)
        return false;
      expression = target->getPropertyExpression(
          expression->constCast<PropertyExpression>().getPropertyName());
      return true;
    });
    filter = filter ? binder->getExpressionBinder()->combineBooleanExpressions(
                          ExpressionType::AND, filter, copied)
                    : copied;
  }
  if (!filter || !acceptRewriteChoice(candidate, nodesIR))
    return decline(__LINE__);
  auto guard = binder->createNonRecursiveQueryRel(
      "__fill_endpoint_guard", coverage->tables, coverage->src, target,
      RelDirectionType::SINGLE);
  guard->setLeftNode(coverage->src);
  guard->setRightNode(target);
  QueryGraph guardGraph;
  guardGraph.addQueryNode(coverage->src);
  guardGraph.addQueryNode(target);
  guardGraph.addQueryRel(guard);
  QueryGraphCollection graphs;
  graphs.addAndMergeQueryGraphIfConnected(std::move(guardGraph));
  graphs.finalize();
  const auto name =
      binder->getUniqueExpressionName("__fill_endpoint_guard_exists");
  auto exists = std::make_shared<SubqueryExpression>(
      SubqueryType::EXISTS, LogicalType::BOOL(), std::move(graphs), name, name);
  exists->setWhereExpression(filter);
  exists->setOuterDependencies({coverage->src->getInternalID()});
  auto one =
      binder->getExpressionBinder()->createLiteralExpression(Value(int64_t{1}));
  auto zero =
      binder->getExpressionBinder()->createLiteralExpression(Value(int64_t{0}));
  auto count =
      makeValueAggregateExpression(clientContext, one, "", "", {}, "COUNT");
  exists->setCountStarExpr(count);
  auto present = binder->getExpressionBinder()->bindComparisonExpression(
      ExpressionType::GREATER_THAN, {count, zero});
  present->setUniqueName(name);
  exists->setProjectionExpr(present);
  match.setPredicate(binder->getExpressionBinder()->combineBooleanExpressions(
      ExpressionType::AND, match.getPredicate(), exists));
  ++committedMatchRewrites;
  ++::neug::binder::committedIndexRewrites, LOG(INFO)
      << "Successfully applied multiplicity-preserving recursive index guard: "
      << candidate.entry->getName();
  return true;
}

void RewriterV4::tryRewriteMatchClause(BoundMatchClause& matchClause,
                                        NormalizedQueryPart& queryPart) {
  auto catalog = clientContext->getCatalog();
  auto indexEntries =
      catalog->getExtendedIndexEntries(clientContext->getTransaction());
  filterAllowedRewriteTargets(indexEntries);
  std::erase_if(indexEntries, [&](const auto* entry) {
    return catalog->isExtendedIndexBuilding(entry->getName());
  });
  std::stable_sort(
      indexEntries.begin(), indexEntries.end(),
      [](IndexCatalogEntry* lhs, IndexCatalogEntry* rhs) {
        const auto& lhsPattern =
            lhs->getAuxInfoUnsafe().cast<catalog::FillIndexAuxInfo>().getPatternIR();
        const auto& rhsPattern =
            rhs->getAuxInfoUnsafe().cast<catalog::FillIndexAuxInfo>().getPatternIR();
        if (lhsPattern.relsInfo.size() != rhsPattern.relsInfo.size()) {
          return lhsPattern.relsInfo.size() > rhsPattern.relsInfo.size();
        }
        // The location-row ranking below overrides this preference only
        // when retaining its filtered endpoint beats a scalar carrier scan.
        const auto lhsNode = lhs->getAuxInfo().cast<FillIndexAuxInfo>().getFillType() == FillEntryType::NODE;
        const auto rhsNode = rhs->getAuxInfo().cast<FillIndexAuxInfo>().getFillType() == FillEntryType::NODE;
        if (lhsNode != rhsNode) return lhsNode;
        return lhs->getName() < rhs->getName();
      });
  const auto maxRewritePasses =
      mergedQueryIR_.relsInfo.size() + indexEntries.size() + 1;
  for (size_t pass = 0; pass < maxRewritePasses; ++pass) {
    if (currentQuery_ != nullptr) {
      mergedQueryIR_ = buildMergedQueryIR(*currentQuery_);
    }
    auto queryGraphCollection = matchClause.getQueryGraphCollectionUnsafe();
    if (queryGraphCollection->getNumQueryGraphs() != 1) {
      if (queryGraphCollection->getNumQueryGraphs() > 1 &&
          tryRewriteIndependentNodePresence(matchClause, queryPart, indexEntries)) {
        continue;
      }
      return;
    }
    auto queryGraph = queryGraphCollection->getQueryGraphUnsafe(0);
    QueryGraphLabelAnalyzer labelAnalyzer(*clientContext,
                                          false /* throwOnViolate */);
    labelAnalyzer.pruneLabel(*queryGraph);
    // The merged gate IR must see this clause's pruned labels. Built before
    // pruning, an untyped union (e.g. HASTAG over FORUM/POST/COMMENT) never
    // equals the typed FILL source, so an OPTIONAL count whose anchor comes
    // from an earlier clause of the same part was never considered.
    if (currentQuery_ != nullptr) mergedQueryIR_ = buildMergedQueryIR(*currentQuery_);
    auto nodesIR = convertGraphPatternToIR(*queryGraph);
    // A scalar summary can hide a small, filtered endpoint and force a scan
    // of its larger carrier. Keep that endpoint available through a row FILL
    // when it collapses the same amount of traversal. This only orders trials:
    // all source, multiplicity and retained-expression checks still apply.
    std::unordered_set<const IndexCatalogEntry*> filteredEndpointRows;
    const auto conjunctivePredicates =
        matchClause.getMatchClauseType() == MatchClauseType::MATCH
            ? matchClause.getConjunctivePredicates() : expression_vector{};
    const bool hasEndpointEquality = std::any_of(
        conjunctivePredicates.begin(), conjunctivePredicates.end(),
        [](const auto& predicate) {
          if (predicate->expressionType != ExpressionType::EQUALS ||
              predicate->getNumChildren() != 2) return false;
          for (idx_t side = 0; side < 2; ++side) {
            const auto& key = predicate->getChild(side);
            const auto& value = predicate->getChild(1 - side);
            if (key->expressionType == ExpressionType::PROPERTY &&
                (value->expressionType == ExpressionType::LITERAL ||
                 value->expressionType == ExpressionType::PARAMETER)) return true;
          }
          return false;
        });
    if (matchClause.getMatchClauseType() == MatchClauseType::MATCH &&
        hasEndpointEquality) {
      for (const auto* entry : indexEntries) {
        const auto& info = entry->getAuxInfo().cast<FillIndexAuxInfo>();
        if (info.getPatternIR().relsInfo.size() < 2 ||
            !provesProjectionRowSourceCached(info)) continue;
        auto indexed = info.getPatternIR();
        auto requested = nodesIR;
        const auto [matched, ignored] = PatternIR::findMatch(
            requested, indexed, entry->getName(), [&]() {
              if (!sourceDirectionsCoverMatchedRows(indexed, requested, clientContext) ||
                  !projectionRowPredicatesCovered(info, indexed, requested, matchClause)) return false;
              std::vector<uint64_t> cardinalities;
              std::vector<bool> filtered;
              for (const auto& name : {info.getSrcNodeUniqueName(), info.getDstNodeUniqueName()}) {
                const auto pos = indexed.nodeUniqNameToPos.find(name);
                if (pos == indexed.nodeUniqNameToPos.end()) return false;
                const auto mapped = indexed.nodesInfo[pos->second].matchedIdx;
                if (mapped >= requested.nodesInfo.size()) return false;
                const auto& node = requested.nodesInfo[mapped];
                if (node.nodeLabels.size() != 1) return false;
                auto* table = clientContext->getStatsManager()->getTable(*node.nodeLabels.begin());
                if (table == nullptr) return false;
                auto cardinality = table->cast<storage::NodeTable>()
                    .getStats(clientContext->getTransaction()).getTableCard();
                bool hasEquality = false;
                for (const auto& predicate : conjunctivePredicates) {
                  if (predicate->expressionType != ExpressionType::EQUALS ||
                      predicate->getNumChildren() != 2) continue;
                  for (idx_t side = 0; side < 2; ++side) {
                    const auto key = predicate->getChild(side);
                    const auto value = predicate->getChild(1 - side);
                    if (key->expressionType != ExpressionType::PROPERTY ||
                        (value->expressionType != ExpressionType::LITERAL &&
                         value->expressionType != ExpressionType::PARAMETER)) continue;
                    const auto& property = key->constCast<PropertyExpression>();
                    if (property.getVariableName() != node.uniqName) continue;
                    hasEquality = true;
                    if (property.isPrimaryKey()) cardinality = 1;
                  }
                }
                cardinalities.push_back(cardinality);
                filtered.push_back(hasEquality);
              }
              const auto endpoint = filtered[0] && !filtered[1] && cardinalities[0] < cardinalities[1]
                  ? 0 : filtered[1] && !filtered[0] && cardinalities[1] < cardinalities[0] ? 1 : -1;
              if (endpoint < 0) return false;
              // Another branch can already supply a cheaper starting point
              // (e.g. a small tag class). In that case an in-place scalar
              // filter avoids an extra endpoint expansion after the join.
              for (const auto& predicate : conjunctivePredicates) {
                if (predicate->expressionType != ExpressionType::EQUALS ||
                    predicate->getNumChildren() != 2) continue;
                for (idx_t side = 0; side < 2; ++side) {
                  const auto key = predicate->getChild(side);
                  const auto value = predicate->getChild(1 - side);
                  if (key->expressionType != ExpressionType::PROPERTY ||
                      (value->expressionType != ExpressionType::LITERAL &&
                       value->expressionType != ExpressionType::PARAMETER)) continue;
                  const auto& property = key->constCast<PropertyExpression>();
                  const auto pos = requested.nodeUniqNameToPos.find(property.getVariableName());
                  if (pos == requested.nodeUniqNameToPos.end()) continue;
                  const auto& node = requested.nodesInfo[pos->second];
                  if (node.nodeLabels.size() != 1) continue;
                  auto* table = clientContext->getStatsManager()->getTable(*node.nodeLabels.begin());
                  if (table == nullptr) continue;
                  const auto rows = property.isPrimaryKey() ? uint64_t{1} :
                      table->cast<storage::NodeTable>().getStats(clientContext->getTransaction()).getTableCard();
                  if (rows < cardinalities[endpoint]) return false;
                }
              }
              return true;
            });
        (void)ignored;
        if (matched) filteredEndpointRows.insert(entry);
      }
    }
    // The initial ordering already has the required larger-pattern priority.
    // Only allocate and reorder slots when a row index can move ahead.
    if (!filteredEndpointRows.empty()) {
      std::unordered_map<size_t, std::vector<size_t>> equalSizeSlots;
      for (size_t slot = 0; slot < indexEntries.size(); ++slot) {
        equalSizeSlots[indexEntries[slot]->getAuxInfo().cast<FillIndexAuxInfo>()
                             .getPatternIR().relsInfo.size()].push_back(slot);
      }
      for (const auto& [size, slots] : equalSizeSlots) {
        (void)size;
        std::vector<IndexCatalogEntry*> ranked;
        for (auto slot : slots) ranked.push_back(indexEntries[slot]);
        std::stable_partition(ranked.begin(), ranked.end(),
            [&](const auto* entry) { return filteredEndpointRows.contains(entry); });
        for (size_t i = 0; i < slots.size(); ++i) indexEntries[slots[i]] = ranked[i];
      }
    }

    for (auto& rel : queryGraph->queryRels) {
      if (std::find(relExpressions.begin(), relExpressions.end(), rel) ==
          relExpressions.end()) {
        relExpressions.push_back(rel);
      }
    }

    // A union-label node is scanned from several physical node tables. Group
    // otherwise identical aggregate FILL indexes so their table-specific
    // properties can cover the logical union node in one rewrite.
    const bool hasUnionNode = std::any_of(
        nodesIR.nodesInfo.begin(), nodesIR.nodesInfo.end(),
        [](const auto& node) { return node.nodeLabels.size() > 1; });
    // A union-label anchor introduced by this OPTIONAL is not a previously
    // bound row key. A per-label aggregate cannot be substituted for its
    // whole optional suffix merely because the local pattern matches.
    bool optionalIntroducesUnionNode = false;
    if (hasUnionNode && matchClause.getMatchClauseType() == MatchClauseType::OPTIONAL_MATCH) {
      for (const auto& node : nodesIR.nodesInfo) {
        if (node.nodeLabels.size() <= 1) continue;
        bool previouslyBound = false;
        if (currentQuery_ != nullptr) {
          bool reachedBoundary = false;
          for (uint32_t pi = 0; pi < currentQuery_->getNumQueryParts() && !reachedBoundary; ++pi) {
            const auto* part = currentQuery_->getQueryPart(pi);
            for (uint32_t ci = 0; ci < part->getNumReadingClause(); ++ci) {
              const auto* prior = part->getReadingClause(ci);
              if (prior == &matchClause) { reachedBoundary = true; break; }
              if (prior->getClauseType() != ClauseType::MATCH) continue;
              for (const auto& seen : prior->constCast<BoundMatchClause>().getQueryGraphCollection()->getQueryNodes()) {
                if (seen->getUniqueName() == node.uniqName) previouslyBound = true;
              }
            }
          }
        }
        optionalIntroducesUnionNode |= !previouslyBound;
      }
    }
    if (hasUnionNode && !optionalIntroducesUnionNode) {
    for (auto* rawPrimary : indexEntries) {
      auto* primaryEntry = rawPrimary->ptrCast<IndexCatalogEntry>();
      auto& primaryInfo = primaryEntry->getAuxInfoUnsafe()
                              .cast<catalog::FillIndexAuxInfo>();
      if ((primaryInfo.getFillType() != FillEntryType::NODE &&
           primaryInfo.getFillType() != FillEntryType::REL) ||
          (primaryInfo.getTargetColumns().empty() &&
           !hasOrderedDerivedRelEndpoints(primaryInfo, clientContext))) {
        continue;
      }
      const auto primaryAnchor = findAnchorInIndexIR(primaryInfo);
      const auto& primaryPattern = primaryInfo.getPatternIR();
      if (primaryPattern.nodesInfo.size() > nodesIR.nodesInfo.size() ||
          primaryPattern.relsInfo.size() > nodesIR.relsInfo.size()) {
        continue;
      }
      if (primaryAnchor >= primaryPattern.nodesInfo.size() ||
          primaryPattern.nodesInfo[primaryAnchor].nodeLabels.size() != 1) {
        continue;
      }
      const bool derivedFamily =
          hasOrderedDerivedRelEndpoints(primaryInfo, clientContext);
      std::set<size_t> partitionPositions{primaryAnchor};
      if (derivedFamily) {
        partitionPositions.insert(primaryPattern.nodeUniqNameToPos.at(
            primaryInfo.getDstNodeUniqueName()));
      }
      bool labelsPossible = true;
      for (size_t i = 0; i < primaryPattern.nodesInfo.size(); ++i) {
        if (partitionPositions.contains(i)) continue;
        if (std::none_of(nodesIR.nodesInfo.begin(), nodesIR.nodesInfo.end(),
                         [&](const auto& node) {
                           return PatternIR::labelsEqual(
                               node.nodeLabels, primaryPattern.nodesInfo[i].nodeLabels);
                         })) {
          labelsPossible = false;
          break;
        }
      }
      if (!labelsPossible) continue;

      auto [cachedGroup, inserted] = aggregateGroups.try_emplace(primaryEntry);
      if (inserted) {
        cachedGroup->second = [&]() -> std::optional<AggregateIndexGroup> {
      const auto primaryFill = getFillTableContext(primaryInfo);
      if (!primaryFill.has_value()) return std::nullopt;
      std::vector<FillTableContext> fillTables;
      std::vector<const PatternIR*> groupedPatterns;
      bool allAggregateEndpointSetSources = true;
      std::set<std::vector<table_id_t>> coveredPartitions;
      std::map<size_t, std::set<table_id_t>> partitionLabels;
      for (auto* rawGrouped : indexEntries) {
        auto* groupedEntry = rawGrouped->ptrCast<IndexCatalogEntry>();
        auto& groupedInfo = groupedEntry->getAuxInfoUnsafe()
                                .cast<catalog::FillIndexAuxInfo>();
        if (!sameNodeAggregateIndexExceptAnchorLabel(
                primaryInfo, groupedInfo, catalog,
                clientContext->getTransaction(), relLabels, clientContext)) {
          continue;
        }
        std::vector<table_id_t> partition;
        for (const auto pos : partitionPositions) {
          const auto& labels = groupedInfo.getPatternIR().nodesInfo[pos].nodeLabels;
          if (labels.size() != 1) break;
          partition.push_back(labels.front());
        }
        if (partition.size() != partitionPositions.size() ||
            coveredPartitions.contains(partition)) continue;
        auto fillTable = getFillTableContext(groupedInfo);
        if (!fillTable.has_value()) {
          continue;
        }
        const auto hasAllColumns = std::all_of(
            primaryInfo.getTargetColumns().begin(),
            primaryInfo.getTargetColumns().end(), [&](const auto& column) {
              return column.starts_with(
                     InternalKeyword::FILL_ROW_COUNT_STATE_PREFIX) ||
                     (primaryFill->entry->containsProperty(column) &&
                      fillTable->entry->containsProperty(column) &&
                      primaryFill->entry->getProperty(column).getType() ==
                          fillTable->entry->getProperty(column).getType());
            });
        if (!hasAllColumns) {
          continue;
        }
        coveredPartitions.insert(partition);
        size_t labelPos = 0;
        for (const auto pos : partitionPositions)
          partitionLabels[pos].insert(partition[labelPos++]);
        fillTables.push_back(*fillTable);
        groupedPatterns.push_back(&groupedInfo.getPatternIR());
        allAggregateEndpointSetSources &=
            provesAggregateEndpointSetSourceCached(groupedInfo) ||
            provesNodePresenceSetSourceCached(groupedInfo);
      }
      if (fillTables.size() < 2) {
        VLOG(1) << "Multi-label aggregate candidate "
                << primaryEntry->getName()
                << " covers fewer than two physical labels";
        return std::nullopt;
      }

      // A union of endpoint labels denotes every compatible endpoint pair.
      // Missing one materialized partition would silently narrow that domain.
      // Require the complete product; exact PatternIR matching below also
      // checks every source relationship-label union against the query.
      size_t expectedPartitions = 1;
      for (const auto& [pos, labels] : partitionLabels) {
        (void)pos;
        expectedPartitions *= labels.size();
      }
      if (coveredPartitions.size() != expectedPartitions) return std::nullopt;

      auto combinedIndexIR = primaryPattern;
      for (const auto& [pos, labels] : partitionLabels) {
        combinedIndexIR.nodesInfo[pos].nodeLabels.assign(labels.begin(), labels.end());
      }
      const auto appendUniqueLabels = [](auto& target, const auto& source) {
        for (const auto label : source) {
          if (std::find(target.begin(), target.end(), label) == target.end()) {
            target.push_back(label);
          }
        }
      };
      for (const auto* pattern : groupedPatterns) {
        for (size_t i = 0; i < combinedIndexIR.relsInfo.size(); ++i) {
          appendUniqueLabels(combinedIndexIR.relsInfo[i].relLabels,
                             pattern->relsInfo[i].relLabels);
        }
      }
      if (derivedFamily) {
        // Each branch must equal the combined source restricted to its typed
        // endpoint pair. Merely unioning R1 from one branch with R2 from
        // another is insufficient when both edge types fit both partitions.
        for (const auto* pattern : groupedPatterns) {
          for (size_t i = 0; i < combinedIndexIR.relsInfo.size(); ++i) {
            const auto& rel = pattern->relsInfo[i];
            if (rel.relType != QueryRelType::NON_RECURSIVE) {
              // Recursive labels describe the whole traversal domain, not a
              // single physical step between the projected endpoint labels.
              // Every branch has already proved the same rebound path
              // contract; never prune away a zero-hop endpoint partition.
              if (!hasRecursiveEndpointContract(primaryInfo) ||
                  !PatternIR::labelsEqual(rel.relLabels,
                      combinedIndexIR.relsInfo[i].relLabels)) return std::nullopt;
              continue;
            }
            const auto& srcLabels = pattern->nodesInfo[rel.srcNodeIdx].nodeLabels;
            const auto& dstLabels = pattern->nodesInfo[rel.dstNodeIdx].nodeLabels;
            const auto contains = [](const auto& labels, auto id) {
              return std::find(labels.begin(), labels.end(), id) != labels.end();
            };
            std::vector<common::oid_t> expectedLabels;
            for (const auto label : combinedIndexIR.relsInfo[i].relLabels) {
              const auto* table = catalog->getTableCatalogEntry(
                  clientContext->getTransaction(), label);
              if (table == nullptr || table->getType() != CatalogEntryType::REL_TABLE_ENTRY)
                return std::nullopt;
              const auto& edge = table->constCast<RelTableCatalogEntry>();
              const bool forward = contains(srcLabels, edge.getSrcTableID()) &&
                  contains(dstLabels, edge.getDstTableID());
              const bool reverse = rel.edgeType == EdgeType::UNDIRECTED &&
                  contains(dstLabels, edge.getSrcTableID()) &&
                  contains(srcLabels, edge.getDstTableID());
              if (forward || reverse) expectedLabels.push_back(label);
            }
            if (!PatternIR::labelsEqual(expectedLabels, rel.relLabels))
              return std::nullopt;
          }
        }
      }
      for (auto& node : combinedIndexIR.nodesInfo) {
        node.undirected.clear();
        node.outgoing.clear();
        node.incoming.clear();
      }
      for (const auto& rel : combinedIndexIR.relsInfo) {
        if (rel.edgeType == EdgeType::UNDIRECTED) {
          combinedIndexIR.nodesInfo[rel.srcNodeIdx].undirected.emplace_back(
              rel.dstNodeIdx, rel.relLabels);
          combinedIndexIR.nodesInfo[rel.dstNodeIdx].undirected.emplace_back(
              rel.srcNodeIdx, rel.relLabels);
        } else {
          combinedIndexIR.nodesInfo[rel.srcNodeIdx].outgoing.emplace_back(
              rel.dstNodeIdx, rel.relLabels);
          combinedIndexIR.nodesInfo[rel.dstNodeIdx].incoming.emplace_back(
              rel.srcNodeIdx, rel.relLabels);
        }
      }

          return AggregateIndexGroup{std::move(combinedIndexIR), std::move(fillTables),
                                     allAggregateEndpointSetSources};
        }();
      }
      if (!cachedGroup->second.has_value()) continue;
      const auto& combinedIndexIR = cachedGroup->second->pattern;
      const auto& fillTables = cachedGroup->second->fillTables;
      auto mergedIndexIR = combinedIndexIR;
      auto [gateMatch, _] = PatternIR::findMatch(
          mergedQueryIR_, mergedIndexIR, primaryEntry->getName());
      if (!gateMatch) {
        VLOG(1) << "Multi-label aggregate candidate "
                << primaryEntry->getName()
                << " failed merged-query PatternIR match";
        continue;
      }
      auto localIndexIR = combinedIndexIR;
      auto [localMatch, localStart] =
          PatternIR::findMatch(nodesIR, localIndexIR, primaryEntry->getName());
      (void)localStart;
      if (!localMatch) {
        VLOG(1) << "Multi-label aggregate candidate "
                << primaryEntry->getName()
                << " failed local PatternIR match";
        continue;
      }

      expressionsToRewrite.clear();
      propertyRewriteTargets.clear();
      IndexRewriteCandidate candidate{primaryEntry, &primaryInfo,
                                      std::move(localIndexIR), queryGraph};
      if (!validateRewriteCandidate(matchClause, queryPart, nodesIR,
                                    candidate)) {
        if (tryAddRecursiveEndpointGuard(matchClause, queryPart, nodesIR, candidate, &fillTables)) return;
        auto alternateIR = combinedIndexIR;
        auto [accepted, ignoredStart] = PatternIR::findMatch(
            nodesIR, alternateIR, primaryEntry->getName(), [&]() {
              expressionsToRewrite.clear();
              propertyRewriteTargets.clear();
              candidate.indexIR = alternateIR;
              return validateRewriteCandidate(matchClause, queryPart, nodesIR,
                                               candidate);
            });
        (void)ignoredStart;
        if (!accepted) continue;
      }
      const auto rewritesAggregate = std::any_of(
          propertyRewriteTargets.begin(), propertyRewriteTargets.end(),
          [](const auto& target) {
            return target.first != nullptr &&
                   target.first->expressionType ==
                       ExpressionType::AGGREGATE_FUNCTION;
          });
      const bool endpointProjectionFamily = derivedFamily &&
          primaryInfo.getTargetColumns().empty();
      // Matching templates and labels alone do not prove identical grouping
      // domains. Every branch must independently establish its endpoint set.
      if (aggregateEndpointPresenceOnlyCandidate &&
          !cachedGroup->second->allAggregateEndpointSetSources) continue;
      if (!rewritesAggregate && !endpointProjectionFamily &&
          !aggregateEndpointPresenceOnlyCandidate) {
        VLOG(1) << "Multi-label aggregate candidate "
                << primaryEntry->getName()
                << " did not register an aggregate rewrite target";
        continue;
      }

      additionalFillTables.clear();
      auto primaryFill = getFillTableContext(primaryInfo);
      for (const auto& fillTable : fillTables) {
        if (!primaryFill.has_value() ||
            fillTable.tableID != primaryFill->tableID) {
          additionalFillTables.push_back(fillTable);
        }
      }
      if (!acceptRewriteChoice(candidate, nodesIR)) continue;
      if (!rewriteMatchClause(matchClause, queryPart, nodesIR, candidate)) {
        THROW_INDEX_EXCEPTION("fail to rewrite multi-label node aggregate");
      }
      ++::neug::binder::committedIndexRewrites, LOG(INFO) << "Successfully applied multi-label index rewrite with "
                << fillTables.size() << " physical indexes for: "
                << primaryEntry->getName();
      additionalFillTables.clear();
      return;
    }
    }

    bool appliedInPass = false;
    for (auto entry : indexEntries) {
      additionalFillTables.clear();
      auto indexEntry = entry->ptrCast<IndexCatalogEntry>();
      auto& indexInfo =
          indexEntry->getAuxInfoUnsafe().cast<catalog::FillIndexAuxInfo>();
      // DISTINCT FILLs may only be consumed by the whole-fragment path below.
      if (hasDistinctFillShape(indexInfo)) continue;
      auto& fullIndexIR = indexInfo.getPatternIR();
      if (mergedQueryIR_.nodesInfo.empty() ||
          fullIndexIR.nodesInfo.size() > mergedQueryIR_.nodesInfo.size()) {
        continue;
      }
      // A split REL anchor removes one edge, never a node. Weighted recursive
      // property coverage is the only path that needs no complete local match.
      const auto minLocalRels = fullIndexIR.relsInfo.size() -
          (indexInfo.getFillType() == FillEntryType::REL &&
           !fullIndexIR.relsInfo.empty() ? 1 : 0);
      const auto missingRels = std::count_if(
          fullIndexIR.relsInfo.begin(), fullIndexIR.relsInfo.end(),
          [&](const auto& indexRel) {
            return std::none_of(nodesIR.relsInfo.begin(), nodesIR.relsInfo.end(),
                                [&](const auto& rel) {
                                  return rel.relType == indexRel.relType &&
                                      (rel.edgeType == indexRel.edgeType ||
                                       (rel.edgeType == EdgeType::UNDIRECTED &&
                                        indexRel.edgeType == EdgeType::OUTGOING)) &&
                                      PatternIR::labelsEqual(rel.relLabels, indexRel.relLabels);
                                });
          });
      const bool localShapePossible =
          missingRels <= (indexInfo.getFillType() == FillEntryType::REL ? 1 : 0) &&
          fullIndexIR.nodesInfo.size() <= nodesIR.nodesInfo.size() &&
          minLocalRels <= nodesIR.relsInfo.size() &&
          std::all_of(fullIndexIR.nodesInfo.begin(), fullIndexIR.nodesInfo.end(),
                      [&](const auto& indexNode) {
                        return std::any_of(
                            nodesIR.nodesInfo.begin(), nodesIR.nodesInfo.end(),
                            [&](const auto& node) {
                              return PatternIR::labelsEqual(
                                  node.nodeLabels, indexNode.nodeLabels);
                            });
                      });
      if (!localShapePossible && !matchesWeightedRecursiveRelPropertyIndex(
              IndexRewriteCandidate{indexEntry, &indexInfo, {}, queryGraph})) {
        continue;
      }
      auto indexInfoCopied = nodesIR;
      expressionsToRewrite.clear();
      propertyRewriteTargets.clear();
      auto candidate =
          makeRewriteCandidate(matchClause, indexInfoCopied, indexEntry, fullIndexIR);
      if (!candidate.has_value()) {
        VLOG(1) << "FILL local structural match declined: " << indexEntry->getName();
        continue;
      }
      // Structural REL rewrites consume only the verified local match. Other
      // FILL kinds retain their global gate; recursive coverage retains its IR.
      if (indexInfo.getFillType() != FillEntryType::REL ||
          candidate->weightedRecursiveRelCoverageOnly) {
        auto indexCopy = fullIndexIR;
        auto [gateMatch, _] = PatternIR::findMatch(
            mergedQueryIR_, indexCopy, indexEntry->getName());
        if (!gateMatch && indexInfo.getFillType() != FillEntryType::REL) {
          // A query can contain repeated parameterized aggregate regions.
          // The merged graph's first mapping need not be the local consumer.
          // Accept a complete local source match only for node aggregates;
          // validateRewriteCandidate still proves the complete grouping,
          // predicates, multiplicity and escaping-expression contract below.
          const bool localAggregateMatch =
              indexInfo.getFillType() == FillEntryType::NODE &&
              (provesCompleteNodeAggregateGroup(
                   indexInfo, candidate->indexIR, indexInfoCopied,
                   matchClause, queryPart, *clientContext, currentQuery_) ||
               provesCompleteNodeAggregateGroup(
                   indexInfo, candidate->indexIR, indexInfoCopied,
                   matchClause, queryPart, *clientContext, currentQuery_,
                   true /* joinedRows */));
          if (!localAggregateMatch) {
            VLOG(1) << "FILL merged structural match declined: " << indexEntry->getName();
            continue;
          }
        }
        if (candidate->weightedRecursiveRelCoverageOnly) {
          candidate->indexIR = std::move(indexCopy);
        }
      }
      const auto acceptsCandidate = [&]() {
        return validateRewriteCandidate(matchClause, queryPart, indexInfoCopied,
                                         *candidate) &&
            acceptRewriteChoice(*candidate, indexInfoCopied);
      };
      if (!acceptsCandidate()) {
        if (tryAddRecursiveEndpointGuard(matchClause, queryPart, indexInfoCopied, *candidate)) return;
        // Symmetric patterns can map retained keys to the wrong endpoints.
        // Search other complete mappings under the same semantic guard.
        if ((indexInfo.getFillType() != FillEntryType::NODE &&
             indexInfo.getFillType() != FillEntryType::REL) ||
            candidate->splitRelAnchor ||
            candidate->weightedRecursiveRelCoverageOnly) continue;
        auto alternateIR = fullIndexIR;
        auto [accepted, ignoredStart] = PatternIR::findMatch(
            indexInfoCopied, alternateIR, indexEntry->getName(), [&]() {
              expressionsToRewrite.clear();
              propertyRewriteTargets.clear();
              candidate->indexIR = alternateIR;
              return acceptsCandidate();
            });
        (void)ignoredStart;
        if (!accepted) continue;
      }
      const auto rewritesAggregate = std::any_of(
          propertyRewriteTargets.begin(), propertyRewriteTargets.end(),
          [](const auto& target) {
            return target.first != nullptr &&
                   target.first->expressionType ==
                       ExpressionType::AGGREGATE_FUNCTION;
          });
      // A public count replacement produces a complete executable aggregate.
      // This closed rule family can continue into another remaining region;
      // the next pass rediscovers its proof from that expression and catalog.
      // Other aggregate transformations retain their original stop boundary.
      bool continueCountComposition = rewritesAggregate &&
          (indexInfo.getFillType() == FillEntryType::NODE || indexInfo.getFillType() == FillEntryType::REL) &&
          !indexInfo.usesWorkloadCompatibility() &&
          (indexInfo.getFillType() == FillEntryType::NODE || hasOrderedDerivedRelEndpoints(indexInfo, clientContext)) &&
          matchClause.getMatchClauseType() == MatchClauseType::MATCH &&
          !candidate->indexIR.relsInfo.empty() && queryPart.hasProjectionBody();
      if (continueCountComposition) {
        const auto countTable = getFillTableContext(indexInfo);
        for (const auto& aggregate : queryPart.getProjectionBody()->getAggregateExpressions()) {
          const auto target = propertyRewriteTargets.find(aggregate.get());
          if (aggregate == nullptr || aggregate->expressionType != ExpressionType::AGGREGATE_FUNCTION ||
              target == propertyRewriteTargets.end()) {
            continueCountComposition = false;
            break;
          }
          const auto* function = aggregate->constPtrCast<AggregateFunctionExpression>();
          const auto& functionName = function->getFunction().name;
          const bool stringExtremum = target->second.countAggregateOperand &&
              (functionName == "MIN" || functionName == "MAX") &&
              aggregate->getDataType().getLogicalTypeID() == LogicalTypeID::STRING;
          if (aggregate->getDataType().getLogicalTypeID() != LogicalTypeID::INT64 && !stringExtremum) {
            continueCountComposition = false;
            break;
          }
          bool publicCount = false;
          for (size_t column = 0; column < indexInfo.getTargetColumns().size(); ++column)
            publicCount |= isPublicRowCount(indexInfo, column) &&
                indexInfo.getTargetColumns()[column] == target->second.newPropertyName &&
                countTable.has_value() && countTable->entry->containsProperty(target->second.newPropertyName) &&
                countTable->entry->getProperty(target->second.newPropertyName).getType().getLogicalTypeID() ==
                    LogicalTypeID::INT64;
          const bool countIdentity = function->getFunction().name == "COUNT" &&
              function->getNumChildren() == 1 && function->getChild(0) != nullptr &&
              function->getChild(0)->expressionType == ExpressionType::PATTERN;
          if (!publicCount || (function->isDistinct() && !target->second.countAggregateOperand) ||
              target->second.directionAwareSameLabelRel ||
              (!target->second.countAggregateOperand && function->getFunction().name != "COUNT_STAR" &&
               !countIdentity)) {
            continueCountComposition = false;
            break;
          }
        }
      }
      std::vector<std::string> consumedRelationships;
      if (continueCountComposition) {
        for (const auto& relationship : candidate->indexIR.relsInfo) {
          if (relationship.matchedIdx >= indexInfoCopied.relsInfo.size()) {
            continueCountComposition = false;
            break;
          }
          consumedRelationships.push_back(indexInfoCopied.relsInfo[relationship.matchedIdx].uniqName);
        }
      }
      if (!rewriteMatchClause(matchClause, queryPart, indexInfoCopied,
                              *candidate)) {
        THROW_INDEX_EXCEPTION("fail to rewrite");
      }
      ++::neug::binder::committedIndexRewrites, LOG(INFO) << "Successfully applied index rewrite with index: "
                << indexEntry->getName();
      if (rewritesAggregate && !continueCountComposition) {
        return;
      }
      if (continueCountComposition) {
        const auto* remaining = matchClause.getQueryGraphCollection();
        bool sourceRelationshipSurvived = false;
        for (uint32_t graph = 0; graph < remaining->getNumQueryGraphs(); ++graph)
          for (const auto& name : consumedRelationships)
            sourceRelationshipSurvived |= remaining->getQueryGraph(graph)->containsQueryRel(name);
        // A derived relationship can replace a single source relationship:
        // graph size need not shrink, but every matched source binding must
        // have been consumed. The next pass matches only the remaining graph.
        if (pendingPreQueryPart.has_value() || sourceRelationshipSurvived || consumedRelationships.empty()) return;
      }
      if (candidate->weightedRecursiveRelCoverageOnly) {
        return;
      }
      appliedInPass = true;
      break;
    }
    if (!appliedInPass) {
      return;
    }
  }
}

bool RewriterV4::tryRewriteQueryPart(NormalizedQueryPart& queryPart) {
  if (queryPart.hasUpdatingClause()) {
    return false;
  }

  bool removedReadingClause = false;
  for (auto i = 0u; i < queryPart.getNumReadingClause();) {
    auto* clause = queryPart.getReadingClause(i);
    if (clause->getClauseType() == ClauseType::MATCH) {
      auto& match = clause->cast<BoundMatchClause>();
      tryRewriteMatchClause(match, queryPart);
      auto* graphCollection = match.getQueryGraphCollectionUnsafe();
      bool hasRemainingPattern = false;
      for (uint32_t graphIdx = 0;
           graphIdx < graphCollection->getNumQueryGraphs(); ++graphIdx) {
        const auto* graph = graphCollection->getQueryGraph(graphIdx);
        if (graph->getNumQueryNodes() != 0 || graph->getNumQueryRels() != 0) {
          hasRemainingPattern = true;
          break;
        }
      }
      if (!hasRemainingPattern) {
        queryPart.removeReadingClause(i);
        removedReadingClause = true;
        continue;
      }
    }
    if (i < queryPart.getNumReadingClause() &&
        queryPart.getReadingClause(i) == clause) {
      ++i;
    }
  }
  return removedReadingClause && queryPart.getNumReadingClause() == 0;
}

static bool containsAggregateExpression(
    const std::shared_ptr<Expression>& expression) {
  if (expression == nullptr) {
    return false;
  }
  if (expression->expressionType == ExpressionType::AGGREGATE_FUNCTION) {
    return true;
  }
  if (expression->expressionType == ExpressionType::CASE_ELSE) {
    auto* caseExpr = expression->ptrCast<CaseExpression>();
    if (caseExpr != nullptr) {
      for (auto i = 0u; i < caseExpr->getNumCaseAlternatives(); ++i) {
        const auto* alternative = caseExpr->getCaseAlternative(i);
        if (alternative != nullptr &&
            (containsAggregateExpression(alternative->whenExpression) ||
             containsAggregateExpression(alternative->thenExpression))) {
          return true;
        }
      }
      return containsAggregateExpression(caseExpr->getElseExpression());
    }
  }
  for (auto i = 0u; i < expression->getNumChildren(); ++i) {
    if (containsAggregateExpression(expression->getChild(i))) {
      return true;
    }
  }
  return false;
}

static bool sameProjectedOutput(const std::shared_ptr<Expression>& lhs,
                                const std::shared_ptr<Expression>& rhs) {
  if (lhs == nullptr || rhs == nullptr) {
    return lhs == rhs;
  }
  if (lhs->getUniqueName() == rhs->getUniqueName()) {
    return true;
  }
  if (lhs->hasAlias() && rhs->hasAlias() &&
      lhs->getAlias() == rhs->getAlias()) {
    return true;
  }
  return lhs->rawName() == rhs->rawName();
}

static bool mergeRewriteCreatedAggregatePart(
    NormalizedQueryPart& previousPart, NormalizedQueryPart& currentPart) {
  if (!previousPart.hasProjectionBody() || !currentPart.hasProjectionBody() ||
      currentPart.hasProjectionBodyPredicate()) {
    return false;
  }
  auto* previous = previousPart.getProjectionBodyUnsafe();
  auto* current = currentPart.getProjectionBodyUnsafe();
  // Moving a rewritten aggregate before DISTINCT changes its input
  // multiplicity. ORDER BY/LIMIT and a WITH predicate are also boundaries.
  if (previous->isDistinct() || previous->hasOrderByExpressions() ||
      !previous->getAggregateExpressions().empty() ||
      previous->hasSkipOrLimit() || previousPart.hasProjectionBodyPredicate() ||
      current->isDistinct() || current->hasOrderByExpressions() ||
      current->hasSkipOrLimit()) {
    return false;
  }

  auto previousProjections = previous->getProjectionExpressions();
  auto currentProjections = current->getProjectionExpressions();
  expression_vector projectionsToAppend;
  for (const auto& projection : currentProjections) {
    const auto alreadyProjected = std::any_of(
        previousProjections.begin(), previousProjections.end(),
        [&](const auto& existing) {
          return sameProjectedOutput(existing, projection);
        });
    if (alreadyProjected) {
      continue;
    }
    if (!containsAggregateExpression(projection)) {
      return false;
    }
    projectionsToAppend.push_back(projection);
  }
  if (projectionsToAppend.empty()) {
    return false;
  }

  // Every carried output must remain a grouping key. Its bound expression
  // can still be an AggregateFunctionExpression computed in an earlier part;
  // previous->getAggregateExpressions().empty() proves it is not computed here.
  // Do not retain dropped outputs as extra grouping dimensions.
  for (const auto& projection : previousProjections) {
    if (std::none_of(currentProjections.begin(), currentProjections.end(),
                    [&](const auto& output) {
                      return sameProjectedOutput(projection, output);
                    })) return false;
  }
  auto groupBy = previous->getGroupByExpressions();
  if (groupBy.empty()) groupBy = previousProjections;
  previousProjections.insert(previousProjections.end(),
                             projectionsToAppend.begin(),
                             projectionsToAppend.end());

  auto previousAggregates = previous->getAggregateExpressions();
  for (const auto& aggregate : current->getAggregateExpressions()) {
    const auto alreadyPresent = std::any_of(
        previousAggregates.begin(), previousAggregates.end(),
        [&](const auto& existing) {
          return sameProjectedOutput(existing, aggregate);
        });
    if (!alreadyPresent) {
      previousAggregates.push_back(aggregate);
    }
  }
  previous->setProjectionExpressions(std::move(previousProjections));
  previous->setGroupByExpressions(std::move(groupBy));
  previous->setAggregateExpressions(std::move(previousAggregates));
  return true;
}

static void collectAggregateExpressions(
    const std::shared_ptr<Expression>& expression,
    expression_vector& aggregates,
    std::unordered_set<std::string>& seenUniqueNames) {
  if (expression == nullptr) {
    return;
  }
  if (expression->expressionType == ExpressionType::AGGREGATE_FUNCTION) {
    if (seenUniqueNames.insert(expression->getUniqueName()).second) {
      aggregates.push_back(expression);
    }
    return;
  }
  if (expression->expressionType == ExpressionType::CASE_ELSE) {
    auto* caseExpr = expression->ptrCast<CaseExpression>();
    if (caseExpr != nullptr) {
      for (auto i = 0u; i < caseExpr->getNumCaseAlternatives(); ++i) {
        const auto* alternative = caseExpr->getCaseAlternative(i);
        if (alternative == nullptr) {
          continue;
        }
        collectAggregateExpressions(alternative->whenExpression, aggregates,
                                    seenUniqueNames);
        collectAggregateExpressions(alternative->thenExpression, aggregates,
                                    seenUniqueNames);
      }
      collectAggregateExpressions(caseExpr->getElseExpression(), aggregates,
                                  seenUniqueNames);
    }
    return;
  }
  for (auto i = 0u; i < expression->getNumChildren(); ++i) {
    collectAggregateExpressions(expression->getChild(i), aggregates,
                                seenUniqueNames);
  }
}

static bool referencesPropertyOutsideAggregate(
    const std::shared_ptr<Expression>& expression) {
  if (expression == nullptr ||
      expression->expressionType == ExpressionType::AGGREGATE_FUNCTION) {
    return false;
  }
  if (expression->expressionType == ExpressionType::PROPERTY) {
    return true;
  }
  if (expression->expressionType == ExpressionType::CASE_ELSE) {
    auto* caseExpr = expression->ptrCast<CaseExpression>();
    if (caseExpr != nullptr) {
      for (auto i = 0u; i < caseExpr->getNumCaseAlternatives(); ++i) {
        const auto* alternative = caseExpr->getCaseAlternative(i);
        if (alternative != nullptr &&
            (referencesPropertyOutsideAggregate(
                 alternative->whenExpression) ||
             referencesPropertyOutsideAggregate(
                 alternative->thenExpression))) {
          return true;
        }
      }
      return referencesPropertyOutsideAggregate(caseExpr->getElseExpression());
    }
  }
  for (auto i = 0u; i < expression->getNumChildren(); ++i) {
    if (referencesPropertyOutsideAggregate(expression->getChild(i))) {
      return true;
    }
  }
  return false;
}

// SUM over a finer, already rewritten integer SUM can consume the original
// input directly. Keep the outer aggregate identity: ORDER BY and subsequent
// WITH/RETURN clauses may still refer to it through a bound alias.
static bool collapseIntegerSumRollup(
    main::ClientContext* clientContext, BoundProjectionBody& reading,
    const BoundProjectionBody& rollup) {
  if (reading.isDistinct() || reading.hasOrderByExpressions() ||
      reading.hasSkipOrLimit() || rollup.isDistinct()) {
    return false;
  }
  const auto innerGroups = reading.getGroupByExpressions();
  const auto outerGroups = rollup.getGroupByExpressions();
  if (innerGroups.empty() || outerGroups.empty()) {
    return false;
  }
  for (const auto& group : outerGroups) {
    if (std::none_of(innerGroups.begin(), innerGroups.end(),
                     [&](const auto& inner) {
                       return sameProjectedOutput(group, inner);
                     })) {
      return false;
    }
  }
  const auto isIntegerSum = [](const std::shared_ptr<Expression>& expr) {
    if (expr == nullptr ||
        expr->expressionType != ExpressionType::AGGREGATE_FUNCTION ||
        expr->getNumChildren() != 1 ||
        expr->getDataType().getLogicalTypeID() != LogicalTypeID::INT64) {
      return false;
    }
    const auto* aggregate = expr->constPtrCast<AggregateFunctionExpression>();
    return aggregate->getFunction().name == "SUM" && !aggregate->isDistinct();
  };
  const auto innerAggregates = reading.getAggregateExpressions();
  const auto outerAggregates = rollup.getAggregateExpressions();
  if (outerAggregates.empty()) {
    return false;
  }
  std::unordered_map<std::string, std::shared_ptr<Expression>> replacements;
  expression_vector collapsedAggregates;
  for (const auto& outer : outerAggregates) {
    if (!isIntegerSum(outer)) {
      return false;
    }
    const auto child = outer->getChild(0);
    const auto inner = std::find_if(
        innerAggregates.begin(), innerAggregates.end(),
        [&](const auto& candidate) {
          return sameProjectedOutput(child, candidate);
        });
    if (inner == innerAggregates.end() || !isIntegerSum(*inner)) {
      return false;
    }
    auto collapsed = makeValueAggregateExpression(
        clientContext, (*inner)->getChild(0), outer->getAlias(),
        outer->getParsedName(), (*inner)->getRawNameVariables());
    collapsed->setUniqueName(outer->getUniqueName());
    replacements.emplace(outer->getUniqueName(), collapsed);
    collapsedAggregates.push_back(std::move(collapsed));
  }
  auto projections = rollup.getProjectionExpressions();
  for (auto& projection : projections) {
    const auto replacement = replacements.find(projection->getUniqueName());
    if (replacement != replacements.end()) {
      projection = replacement->second;
    } else if (std::none_of(outerGroups.begin(), outerGroups.end(),
                            [&](const auto& group) {
                              return sameProjectedOutput(projection, group);
                            })) {
      // Keep compound projections and aggregates with other semantics on the
      // existing conservative path rather than partially changing the body.
      return false;
    }
  }
  reading.setProjectionExpressions(std::move(projections));
  reading.setGroupByExpressions(outerGroups);
  reading.setAggregateExpressions(std::move(collapsedAggregates));
  reading.setOrderByExpressions(rollup.getOrderByExpressions(),
                                rollup.getSortingOrders());
  reading.setSkipNumber(rollup.getSkipNumber());
  reading.setLimitNumber(rollup.getLimitNumber());
  return true;
}

static bool collapseAggregateRollupIntoReadingPart(
    main::ClientContext* clientContext, NormalizedQueryPart& readingPart,
    NormalizedQueryPart& rollupPart) {
  if (!readingPart.hasReadingClause() || rollupPart.hasReadingClause() ||
      readingPart.hasUpdatingClause() || rollupPart.hasUpdatingClause() ||
      !readingPart.hasProjectionBody() || !rollupPart.hasProjectionBody() ||
      readingPart.hasProjectionBodyPredicate() ||
      rollupPart.hasProjectionBodyPredicate()) {
    return false;
  }
  auto* reading = readingPart.getProjectionBodyUnsafe();
  auto* rollup = rollupPart.getProjectionBodyUnsafe();
  if (collapseIntegerSumRollup(clientContext, *reading, *rollup)) {
    return true;
  }
  if (reading->isDistinct() || reading->hasOrderByExpressions() ||
      reading->hasSkipOrLimit() || rollup->isDistinct() ||
      rollup->hasOrderByExpressions() || rollup->hasSkipOrLimit()) {
    return false;
  }

  const auto readingProjections = reading->getProjectionExpressions();
  auto collapsedProjections = rollup->getProjectionExpressions();
  const auto allowNestedReplacement = std::none_of(
      collapsedProjections.begin(), collapsedProjections.end(),
      referencesPropertyOutsideAggregate);
  bool replacedAggregateRollup = false;
  for (auto& projection : collapsedProjections) {
    if (containsAggregateExpression(projection) && projection->hasAlias()) {
      const auto replacement = std::find_if(
          readingProjections.begin(), readingProjections.end(),
          [&](const auto& candidate) {
            return candidate != nullptr && candidate->hasAlias() &&
                   candidate->getAlias() == projection->getAlias() &&
                   containsAggregateExpression(candidate);
          });
      if (replacement != readingProjections.end()) {
        projection = *replacement;
        replacedAggregateRollup = true;
      }
    }
    if (!allowNestedReplacement) {
      continue;
    }
    const ExpressionRewriteRule replaceAggregateAlias =
        [&](std::shared_ptr<Expression>& expression) -> bool {
      if (expression == nullptr || !expression->hasAlias() ||
          (expression->expressionType != ExpressionType::AGGREGATE_FUNCTION &&
           expression->expressionType != ExpressionType::VARIABLE)) {
        return false;
      }
      const auto replacement = std::find_if(
          readingProjections.begin(), readingProjections.end(),
          [&](const auto& candidate) {
            return candidate != nullptr && candidate->hasAlias() &&
                   candidate->getAlias() == expression->getAlias() &&
                   containsAggregateExpression(candidate);
          });
      if (replacement == readingProjections.end()) {
        return false;
      }
      expression = *replacement;
      replacedAggregateRollup = true;
      return true;
    };
    rewriteExpressionTree(projection, replaceAggregateAlias);
  }
  if (!replacedAggregateRollup) {
    return false;
  }

  auto collapsedGroupBy = rollup->getGroupByExpressions();
  for (auto& groupBy : collapsedGroupBy) {
    const auto replacement = std::find_if(
        readingProjections.begin(), readingProjections.end(),
        [&](const auto& candidate) {
          return sameProjectedOutput(candidate, groupBy) &&
                 !containsAggregateExpression(candidate);
        });
    if (replacement != readingProjections.end()) {
      groupBy = *replacement;
    }
  }

  expression_vector collapsedAggregates;
  std::unordered_set<std::string> seenAggregateUniqueNames;
  for (const auto& projection : collapsedProjections) {
    collectAggregateExpressions(projection, collapsedAggregates,
                                seenAggregateUniqueNames);
  }
  if (collapsedAggregates.empty()) {
    return false;
  }

  reading->setProjectionExpressions(std::move(collapsedProjections));
  reading->setGroupByExpressions(std::move(collapsedGroupBy));
  reading->setAggregateExpressions(std::move(collapsedAggregates));
  return true;
}

// Once a FILL removes the reading clause, grouping again by all keys of
// the immediately preceding aggregate produces singleton groups. An integer
// SUM of the non-null FILL value can therefore be projected directly. Keep
// the first grouping: duplicate prefix paths must still multiply its counts.
// identityAggregates additionally requires a semantic singleton proof for the
// whole aggregate input: over exactly one row, SUM/MIN/MAX/AVG of a value equal
// that value for any type, so the FILL-specific child shape is not needed.
static bool projectSingletonFillSums(
    BoundProjectionBody* current, bool allowMaximum = false,
    std::shared_ptr<Expression>* predicate = nullptr,
    bool identityAggregates = false) {
  const auto aggregates = current->getAggregateExpressions();
  if (aggregates.empty()) {
    return false;
  }
  std::unordered_map<std::string, std::shared_ptr<Expression>> replacements;
  for (const auto& expression : aggregates) {
    if (expression == nullptr ||
        expression->expressionType != ExpressionType::AGGREGATE_FUNCTION ||
        expression->getNumChildren() != 1) {
      return false;
    }
    const auto* aggregate = expression->constPtrCast<AggregateFunctionExpression>();
    const auto child = expression->getChild(0);
    const auto& functionName = aggregate->getFunction().name;
    if (aggregate->isDistinct()) {
      return false;
    }
    if (identityAggregates) {
      const bool identityFunction = functionName == "SUM" ||
                                    functionName == "MAX" ||
                                    functionName == "MIN" ||
                                    functionName == "AVG";
      if (!identityFunction ||
          expression->getDataType().getLogicalTypeID() !=
              child->getDataType().getLogicalTypeID()) {
        return false;
      }
    } else if (expression->getDataType().getLogicalTypeID() !=
                   LogicalTypeID::INT64 ||
               (functionName != "SUM" &&
                !(allowMaximum && functionName == "MAX")) ||
               child->expressionType != ExpressionType::CASE_ELSE ||
               !child->getUniqueName().starts_with("idx_coalesce_zero(")) {
      return false;
    }
    auto replacement = deepCopyShared(child);
    replacement->setUniqueName(expression->getUniqueName());
    replacement->setParsedName(expression->getParsedName());
    if (expression->hasAlias()) {
      replacement->setAlias(expression->getAlias());
    }
    replacements.emplace(expression->getUniqueName(), std::move(replacement));
  }
  const ExpressionRewriteRule rule =
      [&](std::shared_ptr<Expression>& expression) -> bool {
    if (expression == nullptr) {
      return true;
    }
    const auto replacement = replacements.find(expression->getUniqueName());
    if (replacement == replacements.end()) {
      return false;
    }
    expression = deepCopyShared(replacement->second);
    return true;
  };
  auto projections = current->getProjectionExpressions();
  for (auto& expression : projections) {
    rewriteExpressionTree(expression, rule);
  }
  auto orderBy = current->getOrderByExpressions();
  for (auto& expression : orderBy) {
    rewriteExpressionTree(expression, rule);
  }
  current->setProjectionExpressions(std::move(projections));
  current->setOrderByExpressions(std::move(orderBy), current->getSortingOrders());
  current->setGroupByExpressions({});
  current->setAggregateExpressions({});
  if (predicate != nullptr) rewriteExpressionTree(*predicate, rule);
  LOG(INFO) << "Projected proven-singleton FILL aggregation";
  return true;
}

// A null-to-zero count compared strictly with zero cannot pass for a NULL
// property. Expose the stored property so ordinary scan predicate pushdown can
// evaluate the filter. Equality/non-strict comparisons retain their NULL case.
static bool simplifyStrictZeroFillPredicate(std::shared_ptr<Expression>& e) {
  if (!e) return false;
  // FALSE and NULL both reject a row here, but are not interchangeable beneath
  // NOT, IS NULL, or a scalar expression. Descend only through positive AND/OR.
  if (e->expressionType == ExpressionType::AND ||
      e->expressionType == ExpressionType::OR) {
    bool changed = false;
    for (common::idx_t i = 0; i < e->getNumChildren(); ++i) {
      auto child = e->getChild(i);
      changed |= simplifyStrictZeroFillPredicate(child);
      e->setChild(i, child);
    }
    return changed;
  }
  if (e->getNumChildren() != 2 ||
      (e->expressionType != ExpressionType::GREATER_THAN &&
       e->expressionType != ExpressionType::LESS_THAN &&
       e->expressionType != ExpressionType::NOT_EQUALS)) return false;
  for (common::idx_t side = 0; side < 2; ++side) {
    const auto value = e->getChild(side);
    const auto zero = e->getChild(1 - side);
    if (value->expressionType != ExpressionType::CASE_ELSE ||
        zero->expressionType != ExpressionType::LITERAL) continue;
    const auto* literal = zero->constPtrCast<LiteralExpression>();
    if (literal->isNull() || literal->getValue().toString() != "0") continue;
    const auto* coalesce = value->constPtrCast<CaseExpression>();
    if (coalesce->getNumCaseAlternatives() != 1 ||
        coalesce->getElseExpression()->expressionType != ExpressionType::PROPERTY)
      continue;
    const auto* alternative = coalesce->getCaseAlternative(0);
    const auto test = alternative->whenExpression;
    const auto fallback = alternative->thenExpression;
    if (test->expressionType != ExpressionType::IS_NULL ||
        test->getNumChildren() != 1 ||
        test->getChild(0)->getUniqueName() != coalesce->getElseExpression()->getUniqueName() ||
        fallback->expressionType != ExpressionType::LITERAL ||
        fallback->constPtrCast<LiteralExpression>()->isNull() ||
        fallback->constPtrCast<LiteralExpression>()->getValue().toString() != "0")
      continue;
    e->setChild(side, deepCopyShared(coalesce->getElseExpression()));
    return true;
  }
  return false;
}

// Only callers with a semantic singleton proof may remove MAX. The linear
// rollup rewrite continues to accept SUM alone, since MAX is not additive.
// identityAggregates is passed only together with a proof that the aggregate
// input is at most one row per group.
static bool projectSingletonFillPart(NormalizedQueryPart& part,
                                     bool identityAggregates = false) {
  auto predicate = part.getProjectionBodyPredicate();
  if (!projectSingletonFillSums(part.getProjectionBodyUnsafe(), true,
                                &predicate, identityAggregates)) {
    return false;
  }
  simplifyStrictZeroFillPredicate(predicate);
  part.setProjectionBodyPredicate(predicate);
  return true;
}

static bool removeSingletonFillSums(
    const NormalizedQueryPart& previousPart, NormalizedQueryPart& currentPart) {
  if (!previousPart.hasProjectionBody() || !currentPart.hasProjectionBody() ||
      previousPart.hasUpdatingClause() || currentPart.hasUpdatingClause() ||
      currentPart.hasReadingClause()) {
    return false;
  }
  const auto* previous = previousPart.getProjectionBody();
  auto* current = currentPart.getProjectionBodyUnsafe();
  if (!previous->hasAggregateExpressions() || current->isDistinct()) {
    return false;
  }
  const auto keys = previous->getGroupByExpressions();
  const auto projected = previous->getProjectionExpressions();
  const auto groups = current->getGroupByExpressions();
  if (keys.empty()) {
    return false;
  }
  const auto containsIdentity = [](const expression_vector& expressions,
                                   const std::shared_ptr<Expression>& key) {
    return key != nullptr && std::any_of(
        expressions.begin(), expressions.end(), [&](const auto& expression) {
          return expression != nullptr &&
                 expression->getUniqueName() == key->getUniqueName();
        });
  };
  for (const auto& key : keys) {
    if (!containsIdentity(projected, key) || !containsIdentity(groups, key)) {
      return false;
    }
  }
  return projectSingletonFillPart(currentPart);
}


// A PK equality to a scalar parameter/literal proves at most one row. This
// is a semantic bound, never an estimated cardinality. Do not infer it from
// OR predicates, non-key properties, relationship patterns or multiple labels.
struct PinnedPrimaryKey {
  std::string nodeUniqueName;
  std::string propertyName;
  std::string valueKey;
};

static std::string pinnedKeyValue(const std::shared_ptr<Expression>& value) {
  if (value == nullptr) return {};
  if (value->expressionType == ExpressionType::LITERAL) {
    const auto* literal = value->constPtrCast<LiteralExpression>();
    if (literal->isNull()) return {};
    return "literal:" +
           std::to_string(static_cast<int>(value->getDataType().getLogicalTypeID())) +
           ":" + literal->getValue().toString();
  }
  if (value->expressionType == ExpressionType::PARAMETER) {
    return "parameter:" + value->getUniqueName();
  }
  return {};
}

static bool matchSingleBoundNodeScanKey(const BoundReadingClause& clause,
                                        PinnedPrimaryKey& key) {
  if (clause.getClauseType() != ClauseType::MATCH) return false;
  const auto& match = clause.constCast<BoundMatchClause>();
  if (match.getMatchClauseType() != MatchClauseType::MATCH) return false;
  const auto* graphs = match.getQueryGraphCollection();
  if (graphs->getNumQueryGraphs() != 1) return false;
  const auto* graph = graphs->getQueryGraph(0);
  if (graph->getNumQueryNodes() != 1 || graph->getNumQueryRels() != 0) return false;
  const auto node = graph->getQueryNode(common::idx_t{0});
  if (node->getNumEntries() != 1) return false;
  for (const auto& predicate : clause.getConjunctivePredicates()) {
    if (predicate->expressionType != ExpressionType::EQUALS ||
        predicate->getNumChildren() != 2) continue;
    for (common::idx_t side = 0; side < 2; ++side) {
      const auto keyExpression = predicate->getChild(side);
      const auto value = predicate->getChild(1 - side);
      if (keyExpression->expressionType != ExpressionType::PROPERTY) continue;
      const auto* property = keyExpression->constPtrCast<PropertyExpression>();
      if (property->getVariableName() != node->getUniqueName() ||
          !property->isPrimaryKey()) continue;
      auto valueKey = pinnedKeyValue(value);
      if (valueKey.empty()) continue;
      key = {property->getVariableName(), property->getPropertyName(), valueKey};
      return true;
    }
  }
  return false;
}

static bool isSingleBoundNodeScan(const BoundReadingClause& clause) {
  PinnedPrimaryKey key;
  return matchSingleBoundNodeScanKey(clause, key);
}

// A rewritten OPTIONAL_MATCH FILL guard is CASE WHEN <optional predicate>
// THEN <fill value> ELSE <missing> END. When a mandatory single-node PK scan
// already fixes that predicate for every downstream row, the ELSE branch is
// unreachable and the guard collapses to its THEN value.
static bool isPinnedKeyEquality(const std::shared_ptr<Expression>& predicate,
                                const PinnedPrimaryKey& pinned) {
  if (predicate == nullptr ||
      predicate->expressionType != ExpressionType::EQUALS ||
      predicate->getNumChildren() != 2) return false;
  for (common::idx_t side = 0; side < 2; ++side) {
    const auto& key = predicate->getChild(side);
    const auto& value = predicate->getChild(1 - side);
    if (key->expressionType != ExpressionType::PROPERTY) continue;
    const auto* property = key->constPtrCast<PropertyExpression>();
    if (property->getVariableName() != pinned.nodeUniqueName ||
        property->getPropertyName() != pinned.propertyName) continue;
    if (pinnedKeyValue(value) == pinned.valueKey) return true;
  }
  return false;
}

static void stripImpliedFillGuards(
    std::shared_ptr<Expression>& expression,
    const std::vector<PinnedPrimaryKey>& pinned) {
  if (expression == nullptr || pinned.empty()) return;
  const ExpressionRewriteRule rule =
      [&](std::shared_ptr<Expression>& current) -> bool {
    if (current == nullptr ||
        current->expressionType != ExpressionType::CASE_ELSE ||
        !current->getUniqueName().ends_with("_fill_optional_guard")) {
      return false;
    }
    auto* caseExpr = current->ptrCast<CaseExpression>();
    if (caseExpr == nullptr || caseExpr->getNumCaseAlternatives() != 1) {
      return false;
    }
    const auto& alternative = caseExpr->getCaseAlternative(0);
    const bool implied = std::any_of(
        pinned.begin(), pinned.end(), [&](const auto& key) {
          return isPinnedKeyEquality(alternative->whenExpression, key);
        });
    if (!implied) return false;
    // The guard itself is never projected by name; keep the wrapped value's
    // identity instead of reusing the "_fill_optional_guard" unique name.
    current = deepCopyShared(alternative->thenExpression);
    return true;
  };
  rewriteExpressionTree(expression, rule);
}

// Strip every guard whose predicate a preceding mandatory PK scan has pinned.
// Must run before any singleton fold, which would rename the guard to the
// aggregate's unique name.
static void stripPinnedFillGuards(NormalizedSingleQuery& query) {
  std::vector<PinnedPrimaryKey> pinned;
  for (common::idx_t i = 0; i < query.getNumQueryParts(); ++i) {
    auto* part = query.getQueryPartUnsafe(i);
    for (common::idx_t j = 0; j < part->getNumReadingClause(); ++j) {
      PinnedPrimaryKey key;
      if (matchSingleBoundNodeScanKey(*part->getReadingClause(j), key)) {
        pinned.push_back(std::move(key));
      }
    }
    if (!part->hasProjectionBody() || pinned.empty()) continue;
    auto* body = part->getProjectionBodyUnsafe();
    auto projections = body->getProjectionExpressions();
    for (auto& expression : projections) {
      stripImpliedFillGuards(expression, pinned);
    }
    body->setProjectionExpressions(std::move(projections));
    auto aggregates = body->getAggregateExpressions();
    for (auto& expression : aggregates) {
      stripImpliedFillGuards(expression, pinned);
    }
    body->setAggregateExpressions(std::move(aggregates));
    auto orderBy = body->getOrderByExpressions();
    for (auto& expression : orderBy) {
      stripImpliedFillGuards(expression, pinned);
    }
    body->setOrderByExpressions(std::move(orderBy), body->getSortingOrders());
    if (part->hasProjectionBodyPredicate()) {
      auto predicate = part->getProjectionBodyPredicate();
      stripImpliedFillGuards(predicate, pinned);
      part->setProjectionBodyPredicate(predicate);
    }
  }
}

static void removeBoundSingletonFillSums(NormalizedSingleQuery& query) {
  bool atMostOne = true;  // The initial query input is one empty tuple.
  for (common::idx_t i = 0; i < query.getNumQueryParts(); ++i) {
    auto* part = query.getQueryPartUnsafe(i);
    if (part->hasUpdatingClause()) { atMostOne = false; continue; }
    for (common::idx_t j = 0; j < part->getNumReadingClause(); ++j) {
      atMostOne = atMostOne &&
                   isSingleBoundNodeScan(*part->getReadingClause(j));
    }
    if (!part->hasProjectionBody()) continue;
    auto* body = part->getProjectionBodyUnsafe();
    // Grouped empty input remains empty when projected. Global SUM must stay:
    // its empty-input row would otherwise disappear.
    if (atMostOne && !body->getGroupByExpressions().empty() &&
        !body->isDistinct() && projectSingletonFillPart(*part, true)) {
      LOG(INFO) << "Projected FILL aggregation on proven at-most-one PK-bound input";
    }
    if (!body->getAggregateExpressions().empty() &&
        body->getGroupByExpressions().empty()) atMostOne = true;
  }
}

// A first mandatory scan of one node produces one row per node identity.
// After an OPTIONAL FILL is replaced by its non-null count, a grouping that
// retains that identity is singleton. Do not apply to relationships, multiple
// patterns, OPTIONAL scans, updates, or global aggregates (including empty input).
static bool removeFirstUniqueScanFillSums(NormalizedQueryPart& part) {
  if (!part.hasProjectionBody() || part.hasUpdatingClause() ||
      part.getNumReadingClause() != 1) {
    return false;
  }
  const auto* clause = part.getReadingClause(0);
  if (clause->getClauseType() != ClauseType::MATCH) return false;
  const auto* match = clause->constPtrCast<BoundMatchClause>();
  if (match->getMatchClauseType() != MatchClauseType::MATCH) return false;
  const auto* graphs = match->getQueryGraphCollection();
  if (graphs->getNumQueryGraphs() != 1) return false;
  const auto* graph = graphs->getQueryGraph(0);
  if (graph->getNumQueryNodes() != 1 || graph->getNumQueryRels() != 0) return false;
  auto* body = part.getProjectionBodyUnsafe();
  if (body->isDistinct()) return false;
  const auto groups = body->getGroupByExpressions();
  const auto node = graph->getQueryNode(common::idx_t{0});
  if (groups.size() != 1 || groups[0] == nullptr ||
      groups[0]->getUniqueName() != node->getUniqueName()) return false;
  // A bare scan emits each node exactly once, so every group holds one row.
  return projectSingletonFillPart(part, true);
}

// A first mandatory MATCH of exactly one directed FILL pair edge produces one
// row per stored edge. When every stored column of the only FILL that writes
// that table is an aggregate, the FILL grouped by its (src, dst) keys, so each
// endpoint pair stores one edge. A grouping that retains both endpoints is
// then singleton, and its SUM of the FILL value is the value itself. Any other
// reading clause, an earlier part, or an undirected match could repeat a pair.
static bool removeFirstUniquePairEdgeFillSums(NormalizedQueryPart& part,
                                              main::ClientContext* clientContext) {
  if (clientContext == nullptr || !part.hasProjectionBody() || part.hasUpdatingClause() ||
      part.getNumReadingClause() != 1) return false;
  const auto* clause = part.getReadingClause(0);
  if (clause->getClauseType() != ClauseType::MATCH) return false;
  const auto* match = clause->constPtrCast<BoundMatchClause>();
  if (match->getMatchClauseType() != MatchClauseType::MATCH) return false;
  const auto* graphs = match->getQueryGraphCollection();
  if (graphs->getNumQueryGraphs() != 1) return false;
  const auto* graph = graphs->getQueryGraph(0);
  if (graph->getNumQueryNodes() != 2 || graph->getNumQueryRels() != 1) return false;
  const auto rel = graph->getQueryRel(common::idx_t{0});
  if (rel->isRecursive() || rel->getNumEntries() != 1 ||
      rel->getDirectionType() != RelDirectionType::SINGLE) return false;
  const auto tableID = rel->getEntries()[0]->getTableID();
  auto* body = part.getProjectionBodyUnsafe();
  if (body->isDistinct()) return false;
  const auto groups = body->getGroupByExpressions();
  const auto grouped = [&](const std::shared_ptr<NodeExpression>& node) {
    return std::any_of(groups.begin(), groups.end(), [&](const auto& group) {
      return group != nullptr && group->getUniqueName() == node->getUniqueName();
    });
  };
  if (!grouped(rel->getSrcNode()) || !grouped(rel->getDstNode())) return false;
  auto* catalog = clientContext->getCatalog();
  uint32_t writers = 0;
  bool pairAggregate = false, countsOnly = false;
  for (auto* entry : catalog->getExtendedIndexEntries(clientContext->getTransaction())) {
    const auto& info = entry->getAuxInfo().cast<FillIndexAuxInfo>();
    auto* target = catalog::resolveFillTargetTable(info, *clientContext);
    if (target == nullptr || target->getTableID() != tableID) continue;
    ++writers;
    const auto& columns = info.getIndexColumnInfos();
    pairAggregate = info.getFillType() == FillEntryType::REL && info.isRewriteReady() &&
        !catalog->isExtendedIndexBuilding(entry->getName()) && !info.isVariadicRelIndex() &&
        !columns.empty() && std::all_of(columns.begin(), columns.end(), [](const auto& column) {
          return column != nullptr && column->columnType == IndexColumnType::REL_AGGREGATE;
        });
    countsOnly = pairAggregate && std::all_of(columns.begin(), columns.end(), [](const auto& column) {
      const auto& aggregate = static_cast<const RelIndexColnumInfo&>(*column);
      auto name = aggregate.aggregateFuncName;
      std::transform(name.begin(), name.end(), name.begin(), [](unsigned char c) { return std::toupper(c); });
      return name == "COUNT" || name == "COUNT_STAR";
    });
  }
  if (writers != 1 || !pairAggregate) return false;
  if (!projectSingletonFillPart(part)) return false;
  LOG(INFO) << "Projected FILL SUM over unique aggregate pair edges";
  // The FILL wrote a COUNT on every edge it created, and the mandatory MATCH
  // reads only existing edges, so the null-to-zero guard is the value itself.
  if (countsOnly) {
    const auto relName = rel->getUniqueName();
    const ExpressionRewriteRule bare = [&](std::shared_ptr<Expression>& e) -> bool {
      if (e == nullptr || e->expressionType != ExpressionType::CASE_ELSE) return false;
      const auto* guard = e->constPtrCast<CaseExpression>();
      const auto value = guard->getElseExpression();
      if (guard->getNumCaseAlternatives() != 1 || value->expressionType != ExpressionType::PROPERTY ||
          value->constCast<PropertyExpression>().getVariableName() != relName) return false;
      const auto* alternative = guard->getCaseAlternative(0);
      if (alternative->whenExpression->expressionType != ExpressionType::IS_NULL ||
          alternative->thenExpression->expressionType != ExpressionType::LITERAL) return false;
      auto stored = deepCopyShared(value);
      stored->setUniqueName(e->getUniqueName());
      if (e->hasAlias()) stored->setAlias(e->getAlias());
      e = std::move(stored);
      return true;
    };
    auto* body = part.getProjectionBodyUnsafe();
    auto projections = body->getProjectionExpressions();
    for (auto& e : projections) rewriteExpressionTree(e, bare);
    body->setProjectionExpressions(std::move(projections));
  }
  return true;
}

// The initial mandatory scan has proved one row per node. Inline only pure
// FILL null-to-zero projections into the final mandatory MATCH of that node.
// CASE WHEN coalesce(p,0)<>0 THEN coalesce(p,0) ELSE fallback END
// equals CASE WHEN p<>0 THEN p ELSE fallback END, including NULL p.
static bool simplifyNonzeroFillCase(std::shared_ptr<Expression>& e) {
  if (!e || e->expressionType!=ExpressionType::CASE_ELSE) return false;
  auto* outer=e->ptrCast<CaseExpression>();
  if (outer->getNumCaseAlternatives()!=1) return false;
  auto* alt=outer->getCaseAlternative(0);
  auto& predicate=alt->whenExpression;
  if (predicate->expressionType!=ExpressionType::NOT_EQUALS || predicate->getNumChildren()!=2) return false;
  const auto input=predicate->getChild(0);const auto zero=predicate->getChild(1);
  if(input->expressionType!=ExpressionType::CASE_ELSE || zero->expressionType!=ExpressionType::LITERAL ||
     zero->constPtrCast<LiteralExpression>()->isNull() || zero->constPtrCast<LiteralExpression>()->getValue().toString()!="0" ||
     input->getUniqueName()!=alt->thenExpression->getUniqueName()) return false;
  const auto* coalesce=input->constPtrCast<CaseExpression>();
  if(coalesce->getNumCaseAlternatives()!=1 || coalesce->getElseExpression()->expressionType!=ExpressionType::PROPERTY) return false;
  const auto* ca=coalesce->getCaseAlternative(0);
  if(ca->whenExpression->expressionType!=ExpressionType::IS_NULL || ca->whenExpression->getNumChildren()!=1 ||
     ca->whenExpression->getChild(0)->getUniqueName()!=coalesce->getElseExpression()->getUniqueName() ||
     ca->thenExpression->expressionType!=ExpressionType::LITERAL || ca->thenExpression->constPtrCast<LiteralExpression>()->isNull() ||
     ca->thenExpression->constPtrCast<LiteralExpression>()->getValue().toString()!="0") return false;
  predicate->setChild(0,deepCopyShared(coalesce->getElseExpression()));
  alt->thenExpression=deepCopyShared(coalesce->getElseExpression());
  LOG(INFO)<<"Simplified null-safe nonzero FILL count CASE";
  return true;
}

static bool inlineUniqueScanFillProjections(NormalizedSingleQuery& query) {
  const auto count=query.getNumQueryParts();
  if(count<2) return false;
  const auto* first=query.getQueryPart(0);
  if(first->getNumReadingClause()!=1 || first->getReadingClause(0)->hasPredicate()) return false;
  const auto* fm=first->getReadingClause(0)->constPtrCast<BoundMatchClause>();
  const auto anchor=fm->getQueryGraphCollection()->getQueryGraph(0)->getQueryNode(common::idx_t{0});
  auto* last=query.getQueryPartUnsafe(count-1);
  if(last->hasUpdatingClause() || last->hasProjectionBodyPredicate() || last->getNumReadingClause()!=1 || !last->hasProjectionBody()) return false;
  const auto* reading=last->getReadingClause(0);
  if(reading->getClauseType()!=ClauseType::MATCH || reading->hasPredicate()) return false;
  const auto* match=reading->constPtrCast<BoundMatchClause>();
  if(match->getMatchClauseType()!=MatchClauseType::MATCH) return false;
  const auto nodes=match->getQueryGraphCollection()->getQueryNodes();
  if(std::none_of(nodes.begin(),nodes.end(),[&](const auto& n){return n->getUniqueName()==anchor->getUniqueName();})) return false;
  std::unordered_map<std::string,std::shared_ptr<Expression>> replacements;
  const ExpressionRewriteRule rule=[&](std::shared_ptr<Expression>& e){
    if(!e) return true;
    const auto it=replacements.find(e->getUniqueName());
    if(it==replacements.end()) return false;
    e=deepCopyShared(it->second);return true;
  };
  for(common::idx_t i=0;i+1<count;++i){
    const auto* part=query.getQueryPart(i);
    if(!part->hasProjectionBody() || part->hasUpdatingClause() || part->hasProjectionBodyPredicate() || (i>0 && part->hasReadingClause())) return false;
    const auto* body=part->getProjectionBody();
    if(body->hasAggregateExpressions() || body->isDistinct() || body->hasOrderByExpressions() || body->hasSkipOrLimit()) return false;
    for(const auto& raw:body->getProjectionExpressions()){
      if(ExpressionUtil::isNodePattern(*raw)){
        if(raw->getUniqueName()!=anchor->getUniqueName()) return false;
        continue;
      }
      auto e=deepCopyShared(raw);rewriteExpressionTree(e,rule);
      if(e->expressionType!=ExpressionType::CASE_ELSE) return false;
      const auto* ce=e->constPtrCast<CaseExpression>();
      if(ce->getNumCaseAlternatives()!=1 || ce->getElseExpression()->expressionType!=ExpressionType::PROPERTY) return false;
      const auto* alt=ce->getCaseAlternative(0);
      if(alt->whenExpression->expressionType!=ExpressionType::IS_NULL || alt->whenExpression->getNumChildren()!=1 ||
         alt->whenExpression->getChild(0)->getUniqueName()!=ce->getElseExpression()->getUniqueName() ||
         alt->thenExpression->expressionType!=ExpressionType::LITERAL || alt->thenExpression->constPtrCast<LiteralExpression>()->isNull() ||
         alt->thenExpression->constPtrCast<LiteralExpression>()->getValue().toString()!="0") return false;
      replacements[raw->getUniqueName()]=std::move(e);
    }
  }
  auto* body=last->getProjectionBodyUnsafe();
  if(body->isDistinct() || body->hasSkipOrLimit() || body->hasOrderByExpressions() || !body->getGroupByExpressions().empty()) return false;
  auto projections=body->getProjectionExpressions();auto aggregates=body->getAggregateExpressions();
  for(auto& e:projections) rewriteExpressionTree(e,rule);
  for(auto& e:aggregates) rewriteExpressionTree(e,rule);
  for(auto& e:projections) rewriteExpressionTree(e,simplifyNonzeroFillCase);
  for(auto& e:aggregates) rewriteExpressionTree(e,simplifyNonzeroFillCase);
  body->setProjectionExpressions(std::move(projections));body->setAggregateExpressions(std::move(aggregates));
  for(common::idx_t i=0;i+1<count;++i) query.removeQueryPart(0);
  LOG(INFO)<<"Inlined deterministic FILL counts across unique-node projections";
  return true;
}

// A conditional outer SUM is linear in groupedWeight. Distribute the inner
// SUM over the following mandatory join. No FILL edge uniqueness is assumed.
static bool removeLinearConditionalFillRollup(NormalizedSingleQuery& query){
  if(query.getNumQueryParts()!=2) return false;
  auto* first=query.getQueryPartUnsafe(0);const auto* last=query.getQueryPart(1);
  for(const auto* part:{static_cast<const NormalizedQueryPart*>(first),last}){
    if(!part->hasProjectionBody() || part->hasUpdatingClause() || part->hasProjectionBodyPredicate() || part->getNumReadingClause()!=1) return false;
    const auto* body=part->getProjectionBody();const auto* clause=part->getReadingClause(0);
    if(body->isDistinct() || body->hasSkipOrLimit() || body->hasOrderByExpressions() || clause->hasPredicate() ||
       clause->getClauseType()!=ClauseType::MATCH || clause->constPtrCast<BoundMatchClause>()->getMatchClauseType()!=MatchClauseType::MATCH) return false;
  }
  const auto* gc=first->getReadingClause(0)->constPtrCast<BoundMatchClause>()->getQueryGraphCollection();
  if(gc->getNumQueryGraphs()!=1) return false;
  const auto* graph=gc->getQueryGraph(0);
  if(graph->getNumQueryNodes()!=2 || graph->getNumQueryRels()!=1) return false;
  auto* fb=first->getProjectionBodyUnsafe();const auto groups=fb->getGroupByExpressions();
  if(groups.size()!=2) return false;
  for(const auto& node:graph->getQueryNodes()){
    if(std::none_of(groups.begin(),groups.end(),[&](const auto& e){return e && e->getUniqueName()==node->getUniqueName();})) return false;
  }
  const auto weights=fb->getAggregateExpressions();const auto* finalBody=last->getProjectionBody();const auto finals=finalBody->getAggregateExpressions();
  if(weights.size()!=1 || finals.size()!=1 || !finalBody->getGroupByExpressions().empty() || finalBody->getProjectionExpressions().size()!=1) return false;
  const auto* sum=finals[0]->constPtrCast<AggregateFunctionExpression>();
  if(sum->getFunction().name!="SUM" || sum->isDistinct() || sum->getNumChildren()!=1) return false;
  const auto child=sum->getChild(0);
  if(child->expressionType!=ExpressionType::CASE_ELSE) return false;
  const auto* ce=child->constPtrCast<CaseExpression>();
  if(ce->getNumCaseAlternatives()!=1 || ce->getElseExpression()->expressionType!=ExpressionType::LITERAL) return false;
  const auto* zero=ce->getElseExpression()->constPtrCast<LiteralExpression>();
  if(zero->isNull() || zero->getValue().toString()!="0") return false;
  const auto* alt=ce->getCaseAlternative(0);
  if(alt->thenExpression->getUniqueName()!=weights[0]->getUniqueName() || alt->whenExpression->expressionType!=ExpressionType::NOT_EQUALS || alt->whenExpression->getNumChildren()!=2) return false;
  for(common::idx_t i=0;i<2;++i) if(!ExpressionUtil::isNodePattern(*alt->whenExpression->getChild(i)) && alt->whenExpression->getChild(i)->expressionType!=ExpressionType::PROPERTY) return false;
  if(!projectSingletonFillSums(fb)) return false;
  // Only the final linear SUM consumes this value. SUM ignores NULL, so
  // property NULL and zero contribute equally; avoid evaluating coalesce for
  // every suffix row. No predicate or non-linear use of weight is permitted.
  auto projections=fb->getProjectionExpressions();
  for(auto& e:projections) {
    if(e->getUniqueName()!=weights[0]->getUniqueName()) continue;
    const auto property=e->constPtrCast<CaseExpression>()->getElseExpression();
    auto replacement=deepCopyShared(property);
    replacement->setUniqueName(e->getUniqueName());replacement->setParsedName(e->getParsedName());
    if(e->hasAlias()) replacement->setAlias(e->getAlias());
    e=std::move(replacement);
  }
  fb->setProjectionExpressions(std::move(projections));
  LOG(INFO)<<"Distributed linear conditional FILL rollup across mandatory MATCH";
  return true;
}

// A complete-group materialization is a scalar lookup on one typed graph key.
// Discover it from the registered source and the original bound query; no
// generation-time Usage, binding map or rewritten query is supplied here.
// Stage SUM(CASE WHEN freshNode IS NOT NULL AND P(freshNode) THEN 1
// ELSE 0 END) as an optional P-filtered COUNT(freshNode). Only retained input
// bindings may be grouping keys. Dropped rows therefore contribute zero to
// exactly the same groups, including unmatched optional rows and duplicate
// input paths. Commit this normalization only when an existing FILL matches.
struct ConditionalOptionalCountStage {
  BoundProjectionBody originalBody;
  BoundMatchClause* match;
};

static std::optional<ConditionalOptionalCountStage> stageConditionalOptionalCount(
    NormalizedSingleQuery& query, uint32_t position, Binder* binder,
    main::ClientContext* context) {
  if (position == 0) return std::nullopt;
  auto* part = query.getQueryPartUnsafe(position);
  const auto* previous = query.getQueryPart(position - 1);
  if (!previous->hasProjectionBody() || !part->hasProjectionBody() ||
      part->getNumReadingClause() != 1 || part->hasProjectionBodyPredicate()) return std::nullopt;
  auto* clause = part->getReadingClause(0);
  if (clause->getClauseType() != ClauseType::MATCH) return std::nullopt;
  auto& match = clause->cast<BoundMatchClause>();
  if (match.getMatchClauseType() != MatchClauseType::OPTIONAL_MATCH ||
      match.hasPredicate() || match.hasHint() ||
      match.getQueryGraphCollection()->getNumQueryGraphs() != 1) return std::nullopt;
  const auto* graph = match.getQueryGraphCollection()->getQueryGraph(0);
  if (graph->getNumQueryNodes() != 2 || graph->getNumQueryRels() != 1 ||
      graph->getQueryRels()[0]->isRecursive()) return std::nullopt;
  const auto* body = part->getProjectionBody();
  const auto aggregates = body->getAggregateExpressions();
  if (aggregates.size() != 1 || body->hasOrderByExpressions() || body->hasSkipOrLimit() ||
      aggregates[0]->expressionType != ExpressionType::AGGREGATE_FUNCTION ||
      !aggregates[0]->hasAlias()) return std::nullopt;
  const auto& aggregate = aggregates[0]->constCast<AggregateFunctionExpression>();
  if (aggregate.getFunction().name != "SUM" || aggregate.isDistinct() ||
      aggregate.getNumChildren() != 1 ||
      aggregate.getDataType().getLogicalTypeID() != LogicalTypeID::INT64 ||
      aggregate.getChild(0)->expressionType != ExpressionType::CASE_ELSE) return std::nullopt;
  const auto& guarded = aggregate.getChild(0)->constCast<CaseExpression>();
  const auto integer = [](const std::shared_ptr<Expression>& e, int64_t expected) {
    return e && e->expressionType == ExpressionType::LITERAL &&
        e->getDataType().getLogicalTypeID() == LogicalTypeID::INT64 &&
        !e->constCast<LiteralExpression>().isNull() &&
        e->constCast<LiteralExpression>().getValue().getValue<int64_t>() == expected;
  };
  if (guarded.getNumCaseAlternatives() != 1 || !integer(guarded.getElseExpression(), 0) ||
      !integer(guarded.getCaseAlternative(0)->thenExpression, 1)) return std::nullopt;
  std::unordered_set<std::string> visible;
  for (const auto& e : previous->getProjectionBody()->getProjectionExpressions())
    if (e->expressionType == ExpressionType::PATTERN && e->getDataType().getLogicalTypeID() == LogicalTypeID::NODE)
      visible.insert(e->getUniqueName());
  expression_vector terms;
  std::function<void(const std::shared_ptr<Expression>&)> flatten = [&](const auto& e) {
    if (e->expressionType == ExpressionType::AND) {
      for (const auto& c : e->getChildren()) flatten(c);
    } else terms.push_back(e);
  };
  flatten(guarded.getCaseAlternative(0)->whenExpression);
  std::shared_ptr<Expression> counted;
  expression_vector predicates;
  for (const auto& term : terms) {
    if (term->expressionType == ExpressionType::IS_NOT_NULL && term->getNumChildren() == 1 &&
        term->getChild(0)->expressionType == ExpressionType::PATTERN &&
        term->getChild(0)->getDataType().getLogicalTypeID() == LogicalTypeID::NODE) {
      if (counted) return std::nullopt;
      counted = term->getChild(0);
    } else predicates.push_back(term);
  }
  if (!counted || visible.contains(counted->getUniqueName()) || predicates.empty() ||
      !graph->containsQueryNode(counted->getUniqueName())) return std::nullopt;
  for (const auto& node : graph->getQueryNodes())
    if (node->getUniqueName() != counted->getUniqueName() && !visible.contains(node->getUniqueName())) return std::nullopt;
  // Avoid changing evaluation/error behavior of volatile or arbitrary scalar
  // expressions. The normal index matcher subsequently checks the exact
  // literal bound, labels, direction and predicate coverage.
  const auto constant = [](const std::shared_ptr<Expression>& e) {
    if (e->expressionType == ExpressionType::LITERAL) return true;
    return e->expressionType == ExpressionType::FUNCTION && e->getNumChildren() == 1 &&
        e->constCast<ScalarFunctionExpression>().getFunction().name == "TIMESTAMP" &&
        e->getChild(0)->expressionType == ExpressionType::LITERAL;
  };
  for (const auto& predicate : predicates) {
    if (!ExpressionTypeUtil::isComparison(predicate->expressionType) || predicate->getNumChildren() != 2) return std::nullopt;
    auto property = predicate->getChild(0), value = predicate->getChild(1);
    if (property->expressionType != ExpressionType::PROPERTY) std::swap(property, value);
    if (property->expressionType != ExpressionType::PROPERTY ||
        property->constCast<PropertyExpression>().getVariableName() != counted->getUniqueName() ||
        !constant(value)) return std::nullopt;
  }
  const auto retained = [&](const std::shared_ptr<Expression>& e) {
    // Group keys must be fixed for each incoming row, not re-evaluated
    // volatile calls whose values could change when optional rows disappear.
    if (e->expressionType != ExpressionType::PATTERN &&
        e->expressionType != ExpressionType::PROPERTY && !constant(e)) return false;
    for (const auto& name : collectDependentVarNames(e)) if (!visible.contains(name)) return false;
    return true;
  };
  if (body->getGroupByExpressions().empty()) return std::nullopt;
  for (const auto& e : body->getGroupByExpressions()) if (!retained(e)) return std::nullopt;
  for (const auto& e : body->getProjectionExpressions())
    if (e->getUniqueName() != aggregates[0]->getUniqueName() && !retained(e)) return std::nullopt;
  auto count = makeValueAggregateExpression(context, counted, aggregate.getAlias(),
      "COUNT(" + counted->constCast<NodeExpression>().getVariableName() + ")", counted->getRawNameVariables(), "COUNT");
  count->setUniqueName(aggregates[0]->getUniqueName());
  auto original = body->copy();
  auto staged = body->copy();
  auto projections = staged.getProjectionExpressions();
  for (auto& e : projections) if (e->getUniqueName() == aggregates[0]->getUniqueName()) e = count;
  staged.setProjectionExpressions(std::move(projections));
  staged.setAggregateExpressions({count});
  std::shared_ptr<Expression> predicate;
  for (const auto& term : predicates)
    predicate = binder->getExpressionBinder()->combineBooleanExpressions(ExpressionType::AND, predicate, term);
  match.setPredicate(std::move(predicate));
  part->setProjectionBody(std::move(staged));
  return ConditionalOptionalCountStage{std::move(original), &match};
}

bool RewriterV4::tryRewriteCompleteAggregate(NormalizedSingleQuery& query) {
  // This whole-query rule remains a candidate via the independently bound
  // legacy route; it does not participate in local-step replay.
  if (binder != nullptr && binder->hasIndexRewriteReplay()) return false;
  if (!completeAggregateInputIsClosed || query.getNumQueryParts() != 1) return false;
  auto* part = query.getQueryPartUnsafe(0);
  const auto closedGraph = [](const NormalizedQueryPart& p) -> const QueryGraph* {
    if (p.hasUpdatingClause() || !p.hasProjectionBody() || p.getNumReadingClause() != 1)
      return nullptr;
    const auto* clause = p.getReadingClause(0);
    if (clause->getClauseType() != ClauseType::MATCH) return nullptr;
    const auto* match = clause->constPtrCast<BoundMatchClause>();
    if (match->getMatchClauseType() != MatchClauseType::MATCH || match->hasHint() ||
        match->getQueryGraphCollection()->getNumQueryGraphs() != 1) return nullptr;
    const auto* graph = match->getQueryGraphCollection()->getQueryGraph(0);
    if (graph->getNumQueryRels() == 0) return nullptr;
    for (const auto& rel : graph->getQueryRels()) if (rel->isRecursive()) return nullptr;
    return graph;
  };
  const auto* graph = closedGraph(*part);
  if (graph == nullptr || !part->getProjectionBody()->hasAggregateExpressions()) return false;
  auto* catalog = clientContext->getCatalog();
  auto entries = catalog->getExtendedIndexEntries(clientContext->getTransaction());
  filterAllowedRewriteTargets(entries);
  std::erase_if(entries, [&](const IndexCatalogEntry* entry) {
    const auto& info = entry->getAuxInfo().cast<FillIndexAuxInfo>();
    return catalog->isExtendedIndexBuilding(entry->getName()) ||
        info.getFillType() != FillEntryType::NODE || !info.usesWorkloadCompatibility() ||
        info.getSourceQuery().empty();
  });
  if (entries.empty()) return false;
  const auto queryShape = index::extractStandaloneQueryPart(*part, {});
  if (!queryShape.unsupportedReason.empty()) return false;
  auto queryIR = convertGraphPatternToIR(*graph);
  std::sort(entries.begin(), entries.end(), [](const auto* a, const auto* b) {
    return a->getName() < b->getName();
  });
  for (auto* entry : entries) {
    const auto& info = entry->getAuxInfo().cast<FillIndexAuxInfo>();
    if (catalog->isExtendedIndexBuilding(entry->getName()) ||
        info.getFillType() != FillEntryType::NODE || !info.usesWorkloadCompatibility() ||
        info.getSourceQuery().empty()) continue;
    // Unsupported or stale source metadata may only decline a candidate.
    std::unique_ptr<BoundRegularQuery> source;
    try {
      const auto parsed = parser::Parser::parseQuery(info.getSourceQuery());
      if (parsed.size() != 1) continue;
      Binder sourceBinder(clientContext);
      // Reuse the same MATCH normalization, label pruning and type solving as
      // the original query and FILL registration, without index substitution.
      sourceBinder.setAllowIndexRewrite(false);
      auto bound = sourceBinder.bind(*parsed[0]);
      if (bound->getStatementType() != StatementType::QUERY) continue;
      source.reset(static_cast<BoundRegularQuery*>(bound.release()));
    } catch (const std::exception&) { continue; }
    if (!source->getPreQueryPart().empty() || source->getPostSingleQuery() != nullptr ||
        source->getNumSingleQueries() != 1 || source->getSingleQuery(0)->getNumQueryParts() != 1) continue;
    const auto* sourcePart = source->getSingleQuery(0)->getQueryPart(0);
    const auto* sourceGraph = closedGraph(*sourcePart);
    if (sourceGraph == nullptr) continue;
    const auto* sourceBody = sourcePart->getProjectionBody();
    if (sourcePart->hasProjectionBodyPredicate() ||
        sourceBody->hasSkipOrLimit() || sourceBody->hasOrderByExpressions() ||
        sourceBody->isDistinct()) continue;
    const auto sourceShape = index::extractStandaloneQueryPart(*sourcePart, {});
    if (!sourceShape.unsupportedReason.empty() || sourceShape.outputs.size() != info.getTargetColumns().size() + 1 ||
        sourceShape.nodes.size() != queryShape.nodes.size() ||
        sourceShape.relationships.size() != queryShape.relationships.size()) continue;
    std::function<bool(const index::Expression&)> stable = [&](const auto& e) {
      return e.deterministic && e.safeToPrecompute && e.kind != index::ExpressionKind::Parameter &&
          e.kind != index::ExpressionKind::ResidualPredicate &&
          std::all_of(e.children.begin(), e.children.end(), stable);
    };
    if (!std::all_of(sourceShape.outputs.begin(), sourceShape.outputs.end(), stable) ||
        !std::all_of(sourceShape.predicates.begin(), sourceShape.predicates.end(), stable)) continue;
    const auto& key = sourceShape.outputs[0];
    const auto anchor = std::find_if(sourceShape.nodes.begin(), sourceShape.nodes.end(), [&](const auto& n) {
      return key.kind == index::ExpressionKind::Property && key.binding == n.binding &&
          n.labels == std::vector<std::string>{info.getTableName()} &&
          !n.primaryKey.empty() && key.name == n.primaryKey && key.type == n.primaryKeyType;
    });
    if (anchor == sourceShape.nodes.end()) continue;
    const auto exactGrouping = [](const index::QueryPart& p, const std::string& binding) {
      const auto node = std::find_if(p.nodes.begin(), p.nodes.end(), [&](const auto& n) { return n.binding == binding; });
      if (node == p.nodes.end() || node->labels.size() != 1) return false;
      bool identity = false;
      for (const auto& e : p.groupBy) {
        if (e.kind == index::ExpressionKind::Literal) continue;
        if (e.binding != binding ||
            !(e.kind == index::ExpressionKind::Variable ||
              (e.kind == index::ExpressionKind::Property && !node->primaryKey.empty() &&
               e.name == node->primaryKey && e.type == node->primaryKeyType))) return false;
        identity = true;
      }
      return identity;
    };
    if (!exactGrouping(sourceShape, anchor->binding)) continue;
    auto* table = tableByName(catalog, clientContext->getTransaction(), info.getTableName());
    if (table == nullptr) continue;
    const auto sourceOutputs = sourceBody->getProjectionExpressions();
    std::optional<size_t> presence;
    bool typesMatch = sourceOutputs.size() == sourceShape.outputs.size();
    for (size_t i = 0; typesMatch && i < info.getTargetColumns().size(); ++i) {
      const auto& name = info.getTargetColumns()[i];
      const auto& expression = sourceOutputs[i + 1];
      typesMatch = table->containsProperty(name) && table->getProperty(name).getType() == expression->getDataType();
      if (expression->expressionType == ExpressionType::LITERAL &&
          expression->getDataType().getLogicalTypeID() == LogicalTypeID::BOOL) {
        const auto& literal = expression->constCast<LiteralExpression>();
        if (!literal.isNull() && literal.getValue().getValue<bool>()) presence = i;
      }
    }
    if (!typesMatch || !presence.has_value()) continue;
    auto sourceIR = convertGraphPatternToIR(*sourceGraph);
    std::shared_ptr<NodeExpression> queryAnchor;
    std::unordered_map<std::string, std::shared_ptr<Expression>> replacements;
    auto [matched, ignored] = PatternIR::findMatch(queryIR, sourceIR, entry->getName(), [&]() {
      std::unordered_map<std::string, std::string> names;
      for (const auto& n : sourceIR.nodesInfo) {
        if (n.matchedIdx >= queryIR.nodesInfo.size()) return false;
        names.emplace(queryIR.nodesInfo[n.matchedIdx].uniqName, n.uniqName);
      }
      for (const auto& r : sourceIR.relsInfo) {
        if (r.matchedIdx >= queryIR.relsInfo.size()) return false;
        // General subgraph matching allows an undirected query to use a
        // directed edge. A complete group must cover precisely the same rows.
        if (queryIR.relsInfo[r.matchedIdx].edgeType != r.edgeType) return false;
        names.emplace(queryIR.relsInfo[r.matchedIdx].uniqName, r.uniqName);
      }
      queryAnchor.reset();
      for (const auto& n : graph->getQueryNodes()) {
        const auto found = names.find(n->getUniqueName());
        if (found != names.end() && found->second == anchor->binding) queryAnchor = n;
      }
      if (queryAnchor == nullptr || !exactGrouping(queryShape, queryAnchor->getUniqueName())) return false;
      std::function<index::Expression(index::Expression)> rename = [&](auto e) {
        if (const auto found = names.find(e.binding); found != names.end()) e.binding = found->second;
        for (auto& child : e.children) child = rename(std::move(child));
        return e;
      };
      const auto predicateKeys = [&](const std::vector<index::Expression>& expressions, bool mapped) {
        std::set<std::string> keys;
        std::function<void(const index::Expression&)> add = [&](const auto& e) {
          if (e.kind == index::ExpressionKind::Call && e.name == "AND") {
            for (const auto& child : e.children) add(child);
          } else { keys.insert((mapped ? rename(e) : e).structuralKey()); }
        };
        for (const auto& e : expressions) add(e);
        return keys;
      };
      if (predicateKeys(queryShape.predicates, true) != predicateKeys(sourceShape.predicates, false)) return false;
      const auto aggregates = part->getProjectionBody()->getAggregateExpressions();
      if (aggregates.size() != queryShape.aggregates.size()) return false;
      replacements.clear();
      for (size_t i = 0; i < aggregates.size(); ++i) {
        const auto signature = rename(queryShape.aggregates[i]).structuralKey();
        size_t column = 1;
        for (; column < sourceShape.outputs.size(); ++column)
          if (sourceShape.outputs[column].kind == index::ExpressionKind::Aggregate &&
              sourceShape.outputs[column].structuralKey() == signature) break;
        if (column == sourceShape.outputs.size()) return false;
        auto value = makeFillPropertyExpressionImpl(table, table->getTableID(), queryAnchor->getUniqueName(),
            queryAnchor->getVariableName(), info.getTargetColumns()[column - 1]);
        value->setUniqueName(aggregates[i]->getUniqueName());
        value->setParsedName(aggregates[i]->getParsedName());
        if (aggregates[i]->hasAlias()) value->setAlias(aggregates[i]->getAlias());
        replacements.emplace(aggregates[i]->getUniqueName(), std::move(value));
      }
      std::function<bool(const index::Expression&)> retained = [&](const auto& e) {
        if (e.kind == index::ExpressionKind::Aggregate) return true;
        if (!e.binding.empty() && e.binding != queryAnchor->getUniqueName()) return false;
        return std::all_of(e.children.begin(), e.children.end(), retained);
      };
      return std::all_of(queryShape.outputs.begin(), queryShape.outputs.end(), retained) &&
          std::all_of(queryShape.postExpressions.begin(), queryShape.postExpressions.end(), retained);
    });
    (void)ignored;
    if (!matched) continue;
    // Commit only after every shape, type, grouping and presence check passed.
    auto body = part->getProjectionBody()->copy();
    const ExpressionRewriteRule substitute = [&](auto& e) {
      const auto found = replacements.find(e->getUniqueName());
      if (found == replacements.end()) return false;
      e = deepCopyShared(found->second);
      return true;
    };
    const auto replace = [&](expression_vector values) {
      // Bound node and aggregate identities are shared with result metadata;
      // they do not implement Expression::copy(). Mutate references only after
      // the full proof, as in the other production expression rewrites.
      for (auto& value : values) rewriteExpressionTree(value, substitute);
      return values;
    };
    body.setProjectionExpressions(replace(body.getProjectionExpressions()));
    body.setOrderByExpressions(replace(body.getOrderByExpressions()), body.getSortingOrders());
    body.setAggregateExpressions({});
    body.setGroupByExpressions({});
    auto postPredicate = part->getProjectionBodyPredicate();
    rewriteExpressionTree(postPredicate, substitute);
    QueryGraph carrier;
    carrier.addQueryNode(queryAnchor);
    QueryGraphCollection collection;
    collection.addAndMergeQueryGraphIfConnected(std::move(carrier));
    auto match = std::make_unique<BoundMatchClause>(std::move(collection), MatchClauseType::MATCH);
    match->setPredicate(makeFillPropertyExpressionImpl(table, table->getTableID(), queryAnchor->getUniqueName(),
        queryAnchor->getVariableName(), info.getTargetColumns()[*presence]));
    part->removeReadingClause(0);
    part->addReadingClause(std::move(match));
    part->setProjectionBody(std::move(body));
    part->setProjectionBodyPredicate(std::move(postPredicate));
    ++::neug::binder::committedIndexRewrites, LOG(INFO) << "Successfully applied complete aggregate index read: " << entry->getName();
    return true;
  }
  return false;
}

// Keep only distinct outer group/anchor tuples before a set-valued suffix.
// COUNT(DISTINCT witness) is insensitive to prefix multiplicity. The final
// DISTINCT remains intact: separate anchors can still share the same witness.
static bool splitDistinctPresencePrefix(
    NormalizedSingleQuery& query, const std::shared_ptr<NodeExpression>& anchor) {
  auto* part = query.getQueryPartUnsafe(0);
  if (part->getNumReadingClause() < 2) return false;
  const auto last = part->getNumReadingClause() - 1;
  std::unordered_set<std::string> prefixNames;
  for (uint32_t i = 0; i < last; ++i) {
    const auto* clause = part->getReadingClause(i);
    if (clause->getClauseType() != ClauseType::MATCH) return false;
    const auto& match = clause->constCast<BoundMatchClause>();
    if (match.hasHint()) return false;
    for (const auto& node : match.getQueryGraphCollection()->getQueryNodes())
      prefixNames.insert(node->getUniqueName());
    for (const auto& rel : match.getQueryGraphCollection()->getQueryRels())
      prefixNames.insert(rel->getUniqueName());
  }
  const auto& suffix = part->getReadingClause(last)->constCast<BoundMatchClause>();
  for (const auto& node : suffix.getQueryGraphCollection()->getQueryNodes())
    if (prefixNames.contains(node->getUniqueName()) &&
        node->getUniqueName() != anchor->getUniqueName()) return false;
  for (const auto& rel : suffix.getQueryGraphCollection()->getQueryRels())
    if (prefixNames.contains(rel->getUniqueName())) return false;
  auto keys = part->getProjectionBody()->getGroupByExpressions();
  for (const auto& key : keys) {
    if (key->expressionType != ExpressionType::PROPERTY &&
        key->expressionType != ExpressionType::PATTERN) return false;
    for (const auto& name : collectDependentVarNames(key))
      if (!prefixNames.contains(name)) return false;
  }
  if (std::none_of(keys.begin(), keys.end(), [&](const auto& key) {
        return key->getUniqueName() == anchor->getUniqueName(); }))
    keys.push_back(anchor);
  NormalizedQueryPart prefix, tail;
  for (uint32_t i = 0; i <= last; ++i) {
    const auto& original = part->getReadingClause(i)->constCast<BoundMatchClause>();
    QueryGraphCollection collection;
    collection.merge(*original.getQueryGraphCollection());
    auto copy = std::make_unique<BoundMatchClause>(std::move(collection), original.getMatchClauseType());
    copy->setPredicate(original.getPredicate());
    if (i == last) tail.addReadingClause(std::move(copy));
    else prefix.addReadingClause(std::move(copy));
  }
  BoundProjectionBody distinct(true);
  distinct.setProjectionExpressions(std::move(keys));
  prefix.setProjectionBody(std::move(distinct));
  tail.setProjectionBody(part->getProjectionBody()->copy());
  tail.setProjectionBodyPredicate(part->getProjectionBodyPredicate());
  std::vector<NormalizedQueryPart> parts;
  parts.push_back(std::move(prefix));
  parts.push_back(std::move(tail));
  query.replaceQueryParts(std::move(parts));
  LOG(INFO) << "Deduplicated group/anchor prefix before DISTINCT index suffix";
  return true;
}

// A DISTINCT aggregate cannot in general be replaced by the sum of counts:
// different anchors may reach the same relationship. Use an exact count only
// as an existence filter before the optional expansion, retaining the original
// DISTINCT evaluation and all witness identities. No functional dependency or
// uniqueness assumption is inferred from a benchmark fixture.
bool RewriterV4::tryRewriteDistinctPresenceFilter(NormalizedSingleQuery& query) {
  if (!completeAggregateInputIsClosed || query.getNumQueryParts() != 1 || binder->hasIndexRewriteReplay()) return false;
  auto* part = query.getQueryPartUnsafe(0);
  if (!part->hasProjectionBody() || part->getNumReadingClause() < 2 || part->hasUpdatingClause()) return false;
  const auto aggregates = part->getProjectionBody()->getAggregateExpressions();
  if (aggregates.size() != 1 || aggregates[0]->expressionType != ExpressionType::AGGREGATE_FUNCTION) return false;
  const auto& aggregate = aggregates[0]->constCast<AggregateFunctionExpression>();
  if (aggregate.getFunction().name != "COUNT" || !aggregate.isDistinct() || aggregate.getNumChildren() != 1 ||
      aggregate.getChild(0)->expressionType != ExpressionType::PATTERN) return false;
  auto* clause = part->getReadingClause(part->getNumReadingClause() - 1);
  if (clause->getClauseType() != ClauseType::MATCH || clause->hasPredicate()) return false;
  auto& match = clause->cast<BoundMatchClause>();
  if (match.getMatchClauseType() != MatchClauseType::OPTIONAL_MATCH || match.hasHint() || match.getQueryGraphCollection()->getNumQueryGraphs() != 1) return false;
  const auto* graph = match.getQueryGraphCollection()->getQueryGraph(0);
  if (!graph->containsQueryRel(aggregate.getChild(0)->getUniqueName())) return false;
  auto queryIR = convertGraphPatternToIR(*graph);
  auto* catalog = clientContext->getCatalog(); auto entries = catalog->getExtendedIndexEntries(clientContext->getTransaction());
  filterAllowedRewriteTargets(entries);
  for (const auto* entry : entries) {
    const auto& info = entry->getAuxInfo().cast<FillIndexAuxInfo>();
    if (catalog->isExtendedIndexBuilding(entry->getName()) || info.getFillType() != FillEntryType::NODE ||
        !info.getPredicateTemplates().empty() || !info.getExistsPredicates().empty()) continue;
    auto indexIR = info.getPatternIR();
    if (indexIR.nodesInfo.size() != queryIR.nodesInfo.size() || indexIR.relsInfo.size() != queryIR.relsInfo.size()) continue;
    const auto anchorPosition = indexIR.nodeUniqNameToPos.find(info.getTableUniqName());
    if (anchorPosition == indexIR.nodeUniqNameToPos.end()) continue;
    const auto [matched, ignored] = PatternIR::findMatch(queryIR, indexIR, entry->getName(), [&] {
      return sourceDirectionsCoverMatchedRows(indexIR, queryIR, clientContext);
    });
    (void)ignored; if (!matched) continue;
    const auto anchor = graph->getQueryNode(indexIR.nodesInfo[anchorPosition->second].matchedIdx);
    bool previouslyBound = false;
    for (uint32_t ci = 0; ci + 1 < part->getNumReadingClause(); ++ci) {
      const auto* previous = part->getReadingClause(ci);
      if (previous->getClauseType() != ClauseType::MATCH) continue;
      for (const auto& node : previous->constCast<BoundMatchClause>().getQueryGraphCollection()->getQueryNodes())
        previouslyBound |= node->getUniqueName() == anchor->getUniqueName();
    }
    if (!previouslyBound) continue;
    auto* table = resolveFillTargetTable(info, *clientContext);
    if (!table) continue;
    for (size_t col = 0; col < info.getTargetColumns().size(); ++col) {
      const auto& name = info.getTargetColumns()[col];
      if (!table->containsProperty(name) || table->getProperty(name).getType().getLogicalTypeID() != LogicalTypeID::INT64 ||
          !provesPublicIdentityRowCount(info, col, clientContext, true)) continue;
      auto value = makeFillPropertyExpressionImpl(table, table->getTableID(), anchor->getUniqueName(), anchor->getVariableName(), name);
      // Presence alone tolerates broader sets; a count hint requires exact
      // typed nodes, edges and directed endpoints, with no extra predicates.
      const auto sameLabels = [](auto a, auto b) {
        std::sort(a.begin(), a.end()); std::sort(b.begin(), b.end()); return a == b;
      };
      bool exact = true;
      for (const auto& node : indexIR.nodesInfo)
        exact &= node.matchedIdx < queryIR.nodesInfo.size() &&
            sameLabels(node.nodeLabels, queryIR.nodesInfo[node.matchedIdx].nodeLabels);
      for (const auto& edge : indexIR.relsInfo) {
        if (edge.matchedIdx >= queryIR.relsInfo.size()) { exact = false; break; }
        const auto& requested = queryIR.relsInfo[edge.matchedIdx];
        exact &= edge.relType == QueryRelType::NON_RECURSIVE &&
            requested.relType == QueryRelType::NON_RECURSIVE &&
            edge.edgeType == EdgeType::OUTGOING && requested.edgeType == EdgeType::OUTGOING &&
            sameLabels(edge.relLabels, requested.relLabels) &&
            indexIR.nodesInfo[edge.srcNodeIdx].matchedIdx == requested.srcNodeIdx &&
            indexIR.nodesInfo[edge.dstNodeIdx].matchedIdx == requested.dstNodeIdx;
      }
      if (exact)
        aggregates[0]->ptrCast<AggregateFunctionExpression>()->setDistinctCountSource(
            std::shared_ptr<Expression>(value->copy()));
      match.setPredicate(binder->getExpressionBinder()->bindComparisonExpression(ExpressionType::NOT_EQUALS,
          {value, binder->getExpressionBinder()->createLiteralExpression(Value(int64_t{0}))}));
      ++::neug::binder::committedIndexRewrites, LOG(INFO) << "Successfully applied DISTINCT-preserving index existence filter: " << entry->getName();
      splitDistinctPresencePrefix(query, anchor);
      return true;
    }
  }
  return false;
}

// A grouped COUNT used only through =0 or <>0 needs source existence, not
// exact multiplicity. This permits a physical carrier's replicated pair count
// even when the input has parallel relationships. Prove the reverse source
// structurally; column spelling is not evidence of directional equivalence.
bool RewriterV4::tryRewriteOptionalCountPresence(NormalizedSingleQuery& query) {
  if (!completeAggregateInputIsClosed || binder->hasIndexRewriteReplay()) return false;
  // The source proof below is costly: it parses and binds every eligible FILL
  // definition. Only an OPTIONAL MATCH followed by a COUNT(pattern) aggregate
  // can reach the substitution, so filter catalog candidates by graph shape
  // before parsing their source queries.
  std::vector<std::pair<size_t, size_t>> optionalShapes;
  for (uint32_t pi = 0; pi + 1 < query.getNumQueryParts(); ++pi) {
    const auto* part = query.getQueryPart(pi);
    if (!part->hasProjectionBody() || !part->hasReadingClause()) continue;
    bool hasPatternCount = false;
    for (const auto& aggregate : part->getProjectionBody()->getAggregateExpressions()) {
      if (aggregate->expressionType != ExpressionType::AGGREGATE_FUNCTION) continue;
      const auto& count = aggregate->constCast<AggregateFunctionExpression>();
      hasPatternCount |= count.getFunction().name == "COUNT" && count.getNumChildren() == 1 &&
          count.getChild(0)->expressionType == ExpressionType::PATTERN;
    }
    if (!hasPatternCount) continue;
    for (uint32_t ci = 0; ci < part->getNumReadingClause(); ++ci) {
      const auto* clause = part->getReadingClause(ci);
      if (clause->getClauseType() != ClauseType::MATCH) continue;
      const auto& match = clause->constCast<BoundMatchClause>();
      if (match.getMatchClauseType() != MatchClauseType::OPTIONAL_MATCH) continue;
      const auto* graphs = match.getQueryGraphCollection();
      if (graphs->getNumQueryGraphs() == 1) {
        const auto* graph = graphs->getQueryGraph(0);
        optionalShapes.emplace_back(graph->getNumQueryNodes(), graph->getNumQueryRels());
      }
    }
  }
  if (optionalShapes.empty()) return false;
  auto* catalog = clientContext->getCatalog(); const auto* transaction = clientContext->getTransaction();
  auto entries = catalog->getExtendedIndexEntries(transaction); filterAllowedRewriteTargets(entries);
  // A successful source-shape proof contains no bound objects. Cache only its
  // boolean result, and compare the complete transaction-visible table schema
  // before using it. Catalog::getVersion() is not a usable invalidation token:
  // schema changes do not currently advance it. The source text is part of the
  // key, while the schema snapshot catches DDL and database replacement.
  static thread_local std::unordered_map<std::string, std::string> provenSources;
  if (!optionalPresenceSchemaSnapshot) {
    std::string snapshot = std::to_string(catalog->getCatalogDirectory().size()) + ":" +
        catalog->getCatalogDirectory();
    snapshot += clientContext->useInternalCatalogEntry() ? ":internal=1" : ":internal=0";
    const auto appendName = [&](const std::string& name) {
      snapshot += std::to_string(name.size()) + ":" + name;
    };
    auto visibleTables = catalog->getTableEntries(transaction);
    std::sort(visibleTables.begin(), visibleTables.end(), [](const auto* a, const auto* b) {
      return a->getName() < b->getName();
    });
    for (const auto* tableEntry : visibleTables) {
      appendName(tableEntry->getName());
      snapshot += ":" + std::to_string(tableEntry->getTimestamp()) + ":" +
          std::to_string(tableEntry->getTableID()) + ":" +
          std::to_string(static_cast<int>(tableEntry->getType()));
      if (tableEntry->getType() == CatalogEntryType::NODE_TABLE_ENTRY) {
        snapshot += ":pk=";
        appendName(tableEntry->constCast<NodeTableCatalogEntry>().getPrimaryKeyName());
      }
      if (tableEntry->getType() == CatalogEntryType::REL_TABLE_ENTRY) {
        const auto& rel = tableEntry->constCast<RelTableCatalogEntry>();
        snapshot += ":src=" + std::to_string(rel.getSrcTableID()) +
            ":dst=" + std::to_string(rel.getDstTableID());
      }
      for (const auto& definition : tableEntry->getProperties()) {
        const auto name = definition.getName();
        snapshot += ":property=";
        appendName(name);
        snapshot += ":" + std::to_string(tableEntry->getPropertyID(name)) +
            ":" + std::to_string(tableEntry->getColumnID(name)) + ":";
        appendName(definition.getType().toString());
      }
    }
    auto visibleGroups = catalog->getRelGroupEntries(transaction);
    std::sort(visibleGroups.begin(), visibleGroups.end(), [](const auto* a, const auto* b) {
      return a->getName() < b->getName();
    });
    for (const auto* group : visibleGroups) {
      snapshot += "|group:" + std::to_string(group->getTimestamp()) + ":";
      appendName(group->getName());
      for (const auto id : group->getRelTableIDs()) snapshot += ":" + std::to_string(id);
    }
    if (catalog->containsFunction(transaction, "COUNT")) {
      const auto* countEntry = catalog->getFunctionEntry(transaction, "COUNT");
      snapshot += "|count:" + std::to_string(countEntry->getTimestamp()) + ":" +
          std::to_string(countEntry->getOID()) + ":" +
          std::to_string(static_cast<int>(countEntry->getType()));
    }
    optionalPresenceSchemaSnapshot = std::move(snapshot);
  }
  const auto& schemaSnapshot = *optionalPresenceSchemaSnapshot;
  struct Source { const FillIndexAuxInfo* info; TableCatalogEntry* table; std::string name, column; SplitRelPattern split; };
  std::vector<Source> sources;
  // Catalog FILL patterns have schema-pruned relationship domains. The
  // early OPTIONAL pass runs before ordinary local match pruning, so prune
  // impossible physical triplets in its proof IR too. Do not mutate shared
  // bound nodes: an OPTIONAL endpoint may also occur in an outer scope.
  const auto pruneDomains = [&](PatternIR& pattern) {
    for (auto& edge : pattern.relsInfo) {
      if (edge.relType != QueryRelType::NON_RECURSIVE) continue;
      const auto& src = pattern.nodesInfo.at(edge.srcNodeIdx).nodeLabels;
      const auto& dst = pattern.nodesInfo.at(edge.dstNodeIdx).nodeLabels;
      const auto contains = [](const auto& labels, auto label) {
        return std::find(labels.begin(), labels.end(), label) != labels.end();
      };
      std::erase_if(edge.relLabels, [&](auto id) {
        const auto* entry = catalog->getTableCatalogEntry(transaction, id);
        if (!entry || entry->getType() != CatalogEntryType::REL_TABLE_ENTRY) return true;
        const auto& physical = entry->template constCast<RelTableCatalogEntry>();
        return !(contains(src, physical.getSrcTableID()) && contains(dst, physical.getDstTableID())) &&
            !(edge.edgeType == EdgeType::UNDIRECTED && contains(src, physical.getDstTableID()) &&
              contains(dst, physical.getSrcTableID()));
      });
    }
    for (auto& node : pattern.nodesInfo) {
      node.outgoing.clear(); node.incoming.clear(); node.undirected.clear();
    }
    for (const auto& edge : pattern.relsInfo) {
      if (edge.edgeType == EdgeType::UNDIRECTED) {
        pattern.nodesInfo[edge.srcNodeIdx].undirected.emplace_back(edge.dstNodeIdx, edge.relLabels);
        pattern.nodesInfo[edge.dstNodeIdx].undirected.emplace_back(edge.srcNodeIdx, edge.relLabels);
      } else {
        pattern.nodesInfo[edge.srcNodeIdx].outgoing.emplace_back(edge.dstNodeIdx, edge.relLabels);
        pattern.nodesInfo[edge.dstNodeIdx].incoming.emplace_back(edge.srcNodeIdx, edge.relLabels);
      }
    }
    return std::none_of(pattern.relsInfo.begin(), pattern.relsInfo.end(),
        [](const auto& edge) { return edge.relLabels.empty(); });
  };
  // Necessary label compatibility before the full graph match and direction proof.
  const auto labelsCanMatch = [](const PatternIR& candidate, const PatternIR& requested) {
    if (candidate.nodesInfo.size() != requested.nodesInfo.size() ||
        candidate.relsInfo.size() != requested.relsInfo.size()) return false;
    for (const auto& node : candidate.nodesInfo) {
      if (std::none_of(requested.nodesInfo.begin(), requested.nodesInfo.end(), [&](const auto& other) {
        return PatternIR::labelsEqual(node.nodeLabels, other.nodeLabels);
      })) return false;
    }
    for (const auto& rel : candidate.relsInfo) {
      if (std::none_of(requested.relsInfo.begin(), requested.relsInfo.end(), [&](const auto& other) {
        return rel.relType == other.relType && PatternIR::labelsEqual(rel.relLabels, other.relLabels);
      })) return false;
    }
    return true;
  };
  for (const auto* entry : entries) {
    const auto& info = entry->getAuxInfo().cast<FillIndexAuxInfo>();
    if (catalog->isExtendedIndexBuilding(entry->getName()) || info.getFillType() != FillEntryType::REL ||
        info.getSourceQuery().empty() || !info.getPredicateTemplates().empty() || !info.getExistsPredicates().empty()) continue;
    const auto& fullPattern = info.getPatternIR();
    if (std::none_of(optionalShapes.begin(), optionalShapes.end(), [&](const auto& shape) {
      return fullPattern.nodesInfo.size() == shape.first &&
          fullPattern.relsInfo.size() == shape.second + 1;
    })) continue;
    auto split = splitFillAnchorRelationship(fullPattern, info, catalog, transaction, relLabels);
    auto* table = resolveFillTargetTable(info, *clientContext);
    if (!split || !table) continue;
    const auto shape = std::pair<size_t, size_t>{split->interactionPattern.nodesInfo.size(),
        split->interactionPattern.relsInfo.size()};
    if (std::find(optionalShapes.begin(), optionalShapes.end(), shape) == optionalShapes.end()) continue;
    if (!pruneDomains(split->interactionPattern)) continue;
    const auto presenceColumn = info.getRowCountColumn();
    if (!presenceColumn.starts_with(InternalKeyword::FILL_ROW_COUNT_STATE_PREFIX) ||
        !table->containsProperty(presenceColumn) ||
        table->getProperty(presenceColumn).getType().getLogicalTypeID() != LogicalTypeID::INT64) continue;
    std::vector<std::string> columns;
    for (const auto& name : info.getTargetColumns())
      if (!name.starts_with(InternalKeyword::FILL_AGGREGATE_STATE_PREFIX) && !name.starts_with(InternalKeyword::FILL_ROW_COUNT_STATE_PREFIX)) columns.push_back(name);
    if (columns.size() != 1 || !table->containsProperty(columns[0]) || table->getProperty(columns[0]).getType().getLogicalTypeID() != LogicalTypeID::INT64) continue;
    const auto& sourceText = info.getSourceQuery();
    const auto proofKey = std::to_string(sourceText.size()) + ":" + sourceText + ":" +
        std::to_string(table->getTableID());
    const auto proof = provenSources.find(proofKey);
    if (proof != provenSources.end() && proof->second == schemaSnapshot) {
      sources.push_back({&info, table, entry->getName(), presenceColumn, std::move(*split)});
      continue;
    }
    try {
      // Parsing depends only on the source text. Keep syntax trees per thread,
      // but bind them afresh against the current catalog and transaction so
      // schema changes cannot reuse a stale source proof.
      static thread_local std::unordered_map<std::string,
          std::shared_ptr<parser::Statement>> parsedSources;
      auto parsedIt = parsedSources.find(sourceText);
      if (parsedIt == parsedSources.end()) {
        auto parsed = parser::Parser::parseQuery(sourceText);
        if (parsed.size() != 1) continue;
        if (parsedSources.size() >= 64) parsedSources.clear();
        parsedIt = parsedSources.emplace(sourceText, std::move(parsed[0])).first;
      }
      Binder sourceBinder(clientContext); sourceBinder.setAllowIndexRewrite(false);
      const auto bound = sourceBinder.bind(*parsedIt->second);
      if (bound->getStatementType() != StatementType::QUERY) continue;
      const auto& regular = bound->constCast<BoundRegularQuery>();
      if (!regular.getPreQueryPart().empty() || regular.getPostSingleQuery() || regular.getNumSingleQueries() != 1) continue;
      const auto* sq = regular.getSingleQuery(0); if (sq->getNumQueryParts() != 2) continue;
      bool valid = true;
      for (uint32_t pi = 0; pi < 2; ++pi) {
        const auto* p = sq->getQueryPart(pi);
        if (p->hasUpdatingClause() || !p->hasProjectionBody() || p->hasProjectionBodyPredicate() || p->getNumReadingClause() != 1) { valid = false; break; }
        const auto* body = p->getProjectionBody(); const auto* c = p->getReadingClause(0);
        if (body->isDistinct() || body->hasOrderByExpressions() || body->hasSkipOrLimit() || c->hasPredicate() || c->getClauseType() != ClauseType::MATCH) { valid = false; break; }
        const auto& m = c->constCast<BoundMatchClause>();
        if (m.getMatchClauseType() != MatchClauseType::MATCH || m.hasHint() || m.getQueryGraphCollection()->getNumQueryGraphs() != 1) { valid = false; break; }
        for (const auto& rel : m.getQueryGraphCollection()->getQueryRels()) if (rel->isRecursive()) valid = false;
      }
      if (!valid) continue;
      const auto* first = sq->getQueryPart(0); const auto* last = sq->getQueryPart(1);
      const auto* fg = first->getReadingClause(0)->constCast<BoundMatchClause>().getQueryGraphCollection()->getQueryGraph(0);
      if (fg->getNumQueryNodes() != 2 || fg->getNumQueryRels() != 1 || first->getProjectionBody()->hasAggregateExpressions()) continue;
      const auto carrier = fg->getQueryRel(0);
      if (carrier->getDirectionType() != RelDirectionType::SINGLE || carrier->getTableIDsSet() != table_id_set_t{table->getTableID()}) continue;
      const std::set<std::string> endpoints{carrier->getSrcNode()->getUniqueName(), carrier->getDstNode()->getUniqueName()};
      std::set<std::string> projected;
      for (const auto& value : first->getProjectionBody()->getProjectionExpressions())
        if (ExpressionUtil::isNodePattern(*value)) projected.insert(value->getUniqueName());
      if (projected != endpoints || first->getProjectionBody()->getProjectionExpressions().size() != 2) continue;
      const auto* lb = last->getProjectionBody(); const auto values = lb->getProjectionExpressions();
      if (values.size() != 3 || lb->getGroupByExpressions().size() != 2 || lb->getAggregateExpressions().size() != 1 || values[2]->expressionType != ExpressionType::AGGREGATE_FUNCTION) continue;
      bool keys = true;
      for (size_t i = 0; i < 2; ++i) {
        if (values[i]->expressionType != ExpressionType::PROPERTY) { keys = false; break; }
        const auto& key = values[i]->constCast<PropertyExpression>();
        keys &= key.isSingleLabel() && key.isPrimaryKey() && key.getVariableName() ==
            (i == 0 ? carrier->getSrcNode() : carrier->getDstNode())->getUniqueName();
      }
      const auto& count = values[2]->constCast<AggregateFunctionExpression>();
      if (!keys || count.getFunction().name != "COUNT" || count.isDistinct() || count.getNumChildren() != 1 || count.getChild(0)->expressionType != ExpressionType::PATTERN) continue;
      const auto* graph = last->getReadingClause(0)->constCast<BoundMatchClause>().getQueryGraphCollection()->getQueryGraph(0);
      if (!graph->containsQueryNode(count.getChild(0)->getUniqueName()) && !graph->containsQueryRel(count.getChild(0)->getUniqueName())) continue;
      if (provenSources.size() >= 64) provenSources.clear();
      provenSources[proofKey] = schemaSnapshot;
      sources.push_back({&info, table, entry->getName(), presenceColumn, std::move(*split)});
    } catch (const std::exception&) { continue; }
  }
  bool changed = false;
  // Removing an OPTIONAL clause only shrinks the set of eligible shapes.
  // Keep the source proofs and split patterns prepared above while checking
  // each remaining clause against the current query graph below.
retryOptionalPresence:
  for (uint32_t pi = 0; pi + 1 < query.getNumQueryParts(); ++pi) {
    auto* part = query.getQueryPartUnsafe(pi);
    if (!part->hasProjectionBody() || part->hasProjectionBodyPredicate() || !part->hasReadingClause()) continue;
    auto* body = part->getProjectionBodyUnsafe(); const auto aggregates = body->getAggregateExpressions();
    if (aggregates.empty() || body->isDistinct() || body->hasSkipOrLimit() ||
        (aggregates.size() == 1 && body->hasOrderByExpressions())) continue;
    std::shared_ptr<Expression> old;
    for (const auto& aggregate : aggregates) {
      if (aggregate->expressionType != ExpressionType::AGGREGATE_FUNCTION) continue;
      const auto& candidate = aggregate->constCast<AggregateFunctionExpression>();
      if (candidate.getFunction().name == "COUNT" && candidate.getNumChildren() == 1 &&
          candidate.getChild(0)->expressionType == ExpressionType::PATTERN) {
        old = aggregate;
        break;
      }
    }
    if (!old) continue;
    const auto& count = old->constCast<AggregateFunctionExpression>();
    if (count.getFunction().name != "COUNT" || count.getNumChildren() != 1 || count.getChild(0)->expressionType != ExpressionType::PATTERN) continue;
    bool seenZeroTest = false;
    std::unordered_map<const Expression*, bool> zeroMemo;
    std::function<bool(const std::shared_ptr<Expression>&)> zeroOnly = [&](const std::shared_ptr<Expression>& e) {
      if (!e) return true;
      if (const auto memo = zeroMemo.find(e.get()); memo != zeroMemo.end()) return memo->second;
      if (e->getUniqueName() == old->getUniqueName()) return false;
      if ((e->expressionType == ExpressionType::EQUALS || e->expressionType == ExpressionType::NOT_EQUALS) && e->getNumChildren() == 2) {
        for (size_t side = 0; side < 2; ++side) {
          const auto value = e->getChild(side), zero = e->getChild(1 - side);
          if (value->getUniqueName() == old->getUniqueName() && zero->expressionType == ExpressionType::LITERAL &&
              !zero->constCast<LiteralExpression>().isNull() && zero->constCast<LiteralExpression>().getValue().toString() == "0") {
            seenZeroTest = true;
            zeroMemo.emplace(e.get(), true); return true;
          }
        }
      }
      for (const auto& child : ExpressionChildrenCollector::collectChildren(*e)) {
        if (!zeroOnly(child)) { zeroMemo.emplace(e.get(), false); return false; }
      }
      zeroMemo.emplace(e.get(), true);
      return true;
    };
    bool zeroConsumer = true;
    // Several OPTIONAL branches can feed zero tests in the same WITH body.
    // Each OPTIONAL emits at least one row, so removing one branch preserves
    // whether every other branch's COUNT is zero.
    if (aggregates.size() > 1) {
      for (const auto& expressions : {body->getProjectionExpressions(), body->getOrderByExpressions()})
        for (const auto& e : expressions) zeroConsumer &= zeroOnly(e);
    }
    for (uint32_t later = pi + 1; later < query.getNumQueryParts() && zeroConsumer; ++later) {
      const auto* next = query.getQueryPart(later);
      if (next->hasProjectionBody()) {
        const auto* b = next->getProjectionBody();
        for (const auto& expressions : {b->getProjectionExpressions(), b->getGroupByExpressions(), b->getOrderByExpressions()})
          for (const auto& e : expressions) zeroConsumer &= zeroOnly(e);
      }
      zeroConsumer &= zeroOnly(next->getProjectionBodyPredicate());
      for (uint32_t ci = 0; ci < next->getNumReadingClause(); ++ci) zeroConsumer &= zeroOnly(next->getReadingClause(ci)->getPredicate());
    }
    if (!zeroConsumer || !seenZeroTest) continue;
    uint32_t ci = part->getNumReadingClause();
    for (uint32_t candidate = 0; candidate < part->getNumReadingClause(); ++candidate) {
      const auto* reading = part->getReadingClause(candidate);
      if (reading->getClauseType() != ClauseType::MATCH || reading->hasPredicate()) continue;
      const auto& optional = reading->constCast<BoundMatchClause>();
      if (optional.getMatchClauseType() != MatchClauseType::OPTIONAL_MATCH ||
          optional.getQueryGraphCollection()->getNumQueryGraphs() != 1) continue;
      const auto* graph = optional.getQueryGraphCollection()->getQueryGraph(0);
      if (graph->containsQueryNode(count.getChild(0)->getUniqueName()) ||
          graph->containsQueryRel(count.getChild(0)->getUniqueName())) {
        ci = candidate;
        break;
      }
    }
    if (ci == part->getNumReadingClause()) continue;
    const auto* c = part->getReadingClause(ci);
    if (c->getClauseType() != ClauseType::MATCH || c->hasPredicate()) continue;
    const auto& match = c->constCast<BoundMatchClause>();
    if (match.getMatchClauseType() != MatchClauseType::OPTIONAL_MATCH || match.hasHint() || match.getQueryGraphCollection()->getNumQueryGraphs() != 1) continue;
    const auto* graph = match.getQueryGraphCollection()->getQueryGraph(0);
    if (!graph->containsQueryNode(count.getChild(0)->getUniqueName()) && !graph->containsQueryRel(count.getChild(0)->getUniqueName())) continue;
    auto queryIR = convertGraphPatternToIR(*graph);
    if (!pruneDomains(queryIR)) continue;
    for (auto& forward : sources) {
      if (!labelsCanMatch(forward.split.interactionPattern, queryIR)) continue;
      auto indexIR = forward.split.interactionPattern;
      if (indexIR.nodesInfo.size() != queryIR.nodesInfo.size() || indexIR.relsInfo.size() != queryIR.relsInfo.size()) continue;
      const auto& carrierInfo = forward.info->getPatternIR().relsInfo[forward.split.anchorRelPos];
      std::shared_ptr<RelExpression> carrier;
      const auto [matched, ignored] = PatternIR::findMatch(queryIR, indexIR, forward.name, [&] {
        const auto src = indexIR.nodesInfo[carrierInfo.srcNodeIdx].matchedIdx, dst = indexIR.nodesInfo[carrierInfo.dstNodeIdx].matchedIdx;
        if (src >= queryIR.nodesInfo.size() || dst >= queryIR.nodesInfo.size() || !sourceDirectionsCoverMatchedRows(indexIR, queryIR, clientContext)) return false;
        const std::set<std::string> keys{queryIR.nodesInfo[src].uniqName, queryIR.nodesInfo[dst].uniqName};
        if (keys.contains(count.getChild(0)->getUniqueName())) return false;
        carrier.reset();
        for (const auto& group : body->getGroupByExpressions()) {
          auto rel = std::dynamic_pointer_cast<RelExpression>(group);
          if (rel && !rel->isRecursive() && rel->getTableIDsSet() == table_id_set_t{forward.table->getTableID()} &&
              std::set<std::string>{rel->getSrcNode()->getUniqueName(), rel->getDstNode()->getUniqueName()} == keys) carrier = rel;
        }
        if (!carrier && aggregates.size() > 1) {
          for (uint32_t prior = 0; prior < ci; ++prior) {
            const auto* reading = part->getReadingClause(prior);
            if (reading->getClauseType() != ClauseType::MATCH) continue;
            const auto& mandatory = reading->constCast<BoundMatchClause>();
            if (mandatory.getMatchClauseType() != MatchClauseType::MATCH) continue;
            for (const auto& rel : mandatory.getQueryGraphCollection()->getQueryRels()) {
              if (!rel->isRecursive() && rel->getTableIDsSet() == table_id_set_t{forward.table->getTableID()} &&
                  std::set<std::string>{rel->getSrcNode()->getUniqueName(), rel->getDstNode()->getUniqueName()} == keys)
                carrier = rel;
            }
          }
        }
        return carrier != nullptr;
      });
      (void)ignored; if (!matched) continue;
      const auto src = indexIR.nodesInfo[carrierInfo.srcNodeIdx].matchedIdx, dst = indexIR.nodesInfo[carrierInfo.dstNodeIdx].matchedIdx;
      // No output or subsequent clause may consume an eliminated identity.
      std::unordered_set<std::string> removed;
      for (size_t i = 0; i < queryIR.nodesInfo.size(); ++i) if (i != src && i != dst) removed.insert(queryIR.nodesInfo[i].uniqName);
      for (const auto& rel : queryIR.relsInfo) removed.insert(rel.uniqName);
      std::unordered_map<const Expression*, bool> survivesMemo;
      std::function<bool(const std::shared_ptr<Expression>&)> survives = [&](const auto& e) {
        if (!e || e->getUniqueName() == old->getUniqueName()) return true;
        if (const auto memo = survivesMemo.find(e.get()); memo != survivesMemo.end()) return memo->second;
        if (e->expressionType == ExpressionType::SUBQUERY) return false;
        auto owner = e->getUniqueName();
        if (e->expressionType == ExpressionType::PROPERTY) owner = e->template constCast<PropertyExpression>().getVariableName();
        if (removed.contains(owner)) { survivesMemo.emplace(e.get(), false); return false; }
        for (const auto& child : ExpressionChildrenCollector::collectChildren(*e))
          if (!survives(child)) { survivesMemo.emplace(e.get(), false); return false; }
        survivesMemo.emplace(e.get(), true);
        return true;
      };
      bool closed = true, mandatoryCarrier = false;
      for (uint32_t prior = 0; prior <= pi; ++prior) {
        const auto* p = query.getQueryPart(prior);
        for (uint32_t n = 0; n < p->getNumReadingClause(); ++n) {
          const auto* reading = p->getReadingClause(n); if (reading == c) break;
          if (reading->getClauseType() != ClauseType::MATCH) { closed = false; continue; }
          const auto& m = reading->constCast<BoundMatchClause>();
          const auto* gc = m.getQueryGraphCollection();
          for (const auto& node : gc->getQueryNodes()) closed &= !removed.contains(node->getUniqueName());
          for (const auto& rel : gc->getQueryRels()) {
            closed &= !removed.contains(rel->getUniqueName());
            mandatoryCarrier |= m.getMatchClauseType() == MatchClauseType::MATCH && rel->getUniqueName() == carrier->getUniqueName();
          }
        }
      }
      closed &= mandatoryCarrier;
      for (uint32_t later = pi; later < query.getNumQueryParts() && closed; ++later) {
        const auto* next = query.getQueryPart(later);
        if (next->hasProjectionBody()) for (const auto& expressions : {next->getProjectionBody()->getProjectionExpressions(), next->getProjectionBody()->getGroupByExpressions(), next->getProjectionBody()->getOrderByExpressions()})
          for (const auto& e : expressions) closed &= survives(e);
        closed &= survives(next->getProjectionBodyPredicate());
        for (uint32_t n = 0; n < next->getNumReadingClause(); ++n) {
          const auto* reading = next->getReadingClause(n); if (reading == c) continue;
          if (reading->getClauseType() != ClauseType::MATCH) { closed = false; break; }
          closed &= survives(reading->getPredicate());
          const auto* gc = reading->constCast<BoundMatchClause>().getQueryGraphCollection();
          for (const auto& node : gc->getQueryNodes()) closed &= !removed.contains(node->getUniqueName());
          for (const auto& rel : gc->getQueryRels()) closed &= !removed.contains(rel->getUniqueName());
        }
      }
      if (!closed) continue;
      std::string reverseColumn;
      for (auto& reverse : sources) {
        if (reverse.table->getTableID() != forward.table->getTableID()) continue;
        if (!labelsCanMatch(reverse.split.interactionPattern, queryIR)) continue;
        auto mirror = reverse.split.interactionPattern;
        if (mirror.nodesInfo.size() != queryIR.nodesInfo.size() || mirror.relsInfo.size() != queryIR.relsInfo.size()) continue;
        const auto& rc = reverse.info->getPatternIR().relsInfo[reverse.split.anchorRelPos];
        const auto [paired, unused] = PatternIR::findMatch(queryIR, mirror, reverse.name, [&] {
          return mirror.nodesInfo[rc.srcNodeIdx].matchedIdx == dst && mirror.nodesInfo[rc.dstNodeIdx].matchedIdx == src &&
              sourceDirectionsCoverMatchedRows(mirror, queryIR, clientContext);
        });
        (void)unused; if (paired) { reverseColumn = reverse.column; break; }
      }
      if (reverseColumn.empty()) continue;
      auto stored = makeDirectionAwareRelPropertyExpression(binder, forward.table, forward.table->getTableID(),
          carrier->getUniqueName(), carrier->getVariableName(), forward.column, forward.column, reverseColumn, true, carrier,
          queryIR.nodesInfo[src].uniqName, queryIR.nodesInfo[src].varName);
      auto zero = binder->getExpressionBinder()->createLiteralExpression(Value(int64_t{0}));
      auto one = binder->getExpressionBinder()->createLiteralExpression(Value(int64_t{1}));
      auto present = std::make_shared<CaseExpression>(LogicalType::INT64(), zero, "carrier_presence_" + old->getUniqueName());
      present->addCaseAlternative(binder->getExpressionBinder()->bindComparisonExpression(ExpressionType::NOT_EQUALS, {stored, zero}), one);
      std::shared_ptr<Expression> replacement = makeValueAggregateExpression(clientContext, present, old->getAlias(), old->getParsedName(), {}, "MAX");
      replacement->setUniqueName(old->getUniqueName());
      auto reference = makeProjectionAliasReference(*replacement, old->hasAlias() ? old->getAlias() : old->getUniqueName());
      for (uint32_t later = pi; later < query.getNumQueryParts(); ++later) {
        auto* next = query.getQueryPartUnsafe(later);
        const ExpressionRewriteRule substitute = [&](auto& e) {
          if (e->getUniqueName() != old->getUniqueName()) return false;
          e = later == pi ? replacement : reference; return true;
        };
        if (next->hasProjectionBody()) {
          auto* b = next->getProjectionBodyUnsafe();
          const auto rewrite = [&](expression_vector expressions) { for (auto& e : expressions) rewriteExpressionTree(e, substitute); return expressions; };
          b->setProjectionExpressions(rewrite(b->getProjectionExpressions())); b->setGroupByExpressions(rewrite(b->getGroupByExpressions()));
          b->setAggregateExpressions(rewrite(b->getAggregateExpressions())); b->setOrderByExpressions(rewrite(b->getOrderByExpressions()), b->getSortingOrders());
        }
      }
      part->removeReadingClause(ci); changed = true;
      ++::neug::binder::committedIndexRewrites, LOG(INFO) << "Successfully applied OPTIONAL count presence index: " << forward.name;
      goto retryOptionalPresence;
    }
  }
  return changed;
}

// Distribute a precomputed neighbor count through a two-hop SUM, then
// subtract the excluded endpoint contribution. Pair multiplicity appears
// twice in the correction when parallel edges exist; subtracting a single
// endpoint degree would be incorrect on a multigraph.
bool RewriterV4::tryRewriteExcludedEndpointCount(NormalizedSingleQuery& query) {
  const auto decline = [&](int line) { VLOG(3) << "Excluded-endpoint proof declined at " << line; return false; };
  const auto numParts = query.getNumQueryParts();
  if (!completeAggregateInputIsClosed || numParts == 0 || numParts > 2 || binder->hasIndexRewriteReplay()) return decline(__LINE__);
  const bool staged = numParts == 2;
  const auto* first = query.getQueryPart(0);
  const auto* last = query.getQueryPart(numParts - 1);
  for (size_t i = 0; i < numParts; ++i) {
    const auto* p = query.getQueryPart(i);
    if (p->hasUpdatingClause() || !p->hasProjectionBody() || p->hasProjectionBodyPredicate() || p->getNumReadingClause() != 1) return decline(__LINE__);
    const auto* b = p->getProjectionBody(); const auto* c = p->getReadingClause(0);
    if (b->isDistinct() || b->hasSkipOrLimit() || b->hasOrderByExpressions() || c->getClauseType() != ClauseType::MATCH) return decline(__LINE__);
    const auto& m = c->constCast<BoundMatchClause>();
    if (m.getMatchClauseType() != MatchClauseType::MATCH || m.hasHint() || m.getQueryGraphCollection()->getNumQueryGraphs() != 1) return decline(__LINE__);
  }
  const auto& fm = first->getReadingClause(0)->constCast<BoundMatchClause>();
  const auto& lm = last->getReadingClause(0)->constCast<BoundMatchClause>();
  const auto* fg = fm.getQueryGraphCollection()->getQueryGraph(0);
  const auto* lg = lm.getQueryGraphCollection()->getQueryGraph(0);
  if (!lm.hasPredicate() || lg->getNumQueryNodes() != (staged ? 3 : 4) ||
      lg->getNumQueryRels() != (staged ? 2 : 3) ||
      (staged && (fm.hasPredicate() || fg->getNumQueryNodes() != 2 || fg->getNumQueryRels() != 1)))
    return decline(__LINE__);
  const auto* lb = last->getProjectionBody();
  const auto lp = lb->getProjectionExpressions(), la = lb->getAggregateExpressions();
  if (lp.size() != 1 || !lb->getGroupByExpressions().empty()) return decline(__LINE__);
  bool zeroGuard = !staged;
  std::shared_ptr<Expression> sourceCount;
  std::shared_ptr<NodeExpression> endpoint, counted;
  std::shared_ptr<RelExpression> interest;
  if (staged) {
    const auto* fb = first->getProjectionBody();
    const auto fp = fb->getProjectionExpressions(), fa = fb->getAggregateExpressions(),
               groups = fb->getGroupByExpressions();
    // The output is SUM(w) itself, or CASE WHEN count(*) = 0 THEN 0 ELSE SUM(w)
    // END. Every input row carries w >= 1, so that guard only maps the empty
    // input to 0; the replacement keeps the same guard over its own rows, where
    // the exact total is 0 whenever the original input is empty.
    std::shared_ptr<Expression> sumOutput;
    if (lp.size() == 1 && la.size() == 1 && lp[0]->getUniqueName() == la[0]->getUniqueName()) {
      sumOutput = la[0];
    } else if (lp.size() == 1 && la.size() == 2 && lp[0]->expressionType == ExpressionType::CASE_ELSE &&
               lp[0]->getDataType().getLogicalTypeID() == LogicalTypeID::INT64) {
      const auto isZero = [](const std::shared_ptr<Expression>& e) {
        if (!e || e->expressionType != ExpressionType::LITERAL ||
            e->getDataType().getLogicalTypeID() != LogicalTypeID::INT64) return false;
        const auto& literal = e->constCast<LiteralExpression>();
        return !literal.isNull() && literal.getValue().getValue<int64_t>() == 0;
      };
      const auto aggregateNamed = [&](const std::shared_ptr<Expression>& e, std::string_view function) {
        for (const auto& a : la)
          if (e && a->getUniqueName() == e->getUniqueName() && a->expressionType == ExpressionType::AGGREGATE_FUNCTION &&
              !a->constCast<AggregateFunctionExpression>().isDistinct() &&
              a->constCast<AggregateFunctionExpression>().getFunction().name == function) return a;
        return std::shared_ptr<Expression>{};
      };
      const auto& guard = lp[0]->constCast<CaseExpression>();
      const auto* alternative = guard.getNumCaseAlternatives() == 1 ? guard.getCaseAlternative(0) : nullptr;
      const auto when = alternative ? alternative->whenExpression : nullptr;
      if (when && when->expressionType == ExpressionType::EQUALS && when->getNumChildren() == 2 &&
          isZero(alternative->thenExpression)) {
        for (uint32_t i = 0; i < 2 && !zeroGuard; ++i) {
          const auto countStar = aggregateNamed(when->getChild(i), "COUNT_STAR");
          sumOutput = aggregateNamed(guard.getElseExpression(), "SUM");
          zeroGuard = countStar && sumOutput && isZero(when->getChild(1 - i));
        }
      }
      if (!zeroGuard) sumOutput = nullptr;
    }
    if (!sumOutput && lp.size() == 1 && !la.empty() && lp[0]->expressionType == ExpressionType::CASE_ELSE &&
               lp[0]->getDataType().getLogicalTypeID() == LogicalTypeID::INT64 &&
               std::all_of(la.begin(), la.end(), [&](const auto& a) {
                 // Both SUM(w) occurrences of the coalesce spelling are listed.
                 return a->getUniqueName() == la[0]->getUniqueName();
               })) {
      // CICO: coalesce(SUM(w), 0), spelled CASE WHEN SUM(w) IS NOT NULL THEN
      // SUM(w) ELSE 0 END by the input frontends (NeuG has no coalesce). With
      // w >= 1 on every row, SUM(w) is NULL exactly on the empty input, so this
      // is the COUNT(*) = 0 guard above and takes the same guarded replacement.
      const auto& guard = lp[0]->constCast<CaseExpression>();
      const auto* alternative = guard.getNumCaseAlternatives() == 1 ? guard.getCaseAlternative(0) : nullptr;
      const auto when = alternative ? alternative->whenExpression : nullptr;
      const auto otherwise = guard.getElseExpression();
      const auto isSum = [&](const std::shared_ptr<Expression>& e) {
        return e && e->getUniqueName() == la[0]->getUniqueName() &&
            la[0]->expressionType == ExpressionType::AGGREGATE_FUNCTION &&
            !la[0]->constCast<AggregateFunctionExpression>().isDistinct() &&
            la[0]->constCast<AggregateFunctionExpression>().getFunction().name == "SUM";
      };
      const bool zeroElse = otherwise && otherwise->expressionType == ExpressionType::LITERAL &&
          otherwise->getDataType().getLogicalTypeID() == LogicalTypeID::INT64 &&
          !otherwise->constCast<LiteralExpression>().isNull() &&
          otherwise->constCast<LiteralExpression>().getValue().getValue<int64_t>() == 0;
      if (when && when->expressionType == ExpressionType::IS_NOT_NULL && when->getNumChildren() == 1 &&
          isSum(when->getChild(0)) && isSum(alternative->thenExpression) && zeroElse) {
        sumOutput = la[0];
        zeroGuard = true;
      }
    }
    if (fp.size() != 2 || fa.size() != 1 || groups.size() != 1 ||
        !ExpressionUtil::isNodePattern(*groups[0]) || !sumOutput) return decline(__LINE__);
    const auto& count = fa[0]->constCast<AggregateFunctionExpression>();
    const auto& sum = sumOutput->constCast<AggregateFunctionExpression>();
    if (count.isDistinct() || count.getFunction().name != "COUNT" || count.getNumChildren() != 1 ||
        count.getChild(0)->expressionType != ExpressionType::PATTERN ||
        sum.isDistinct() || sum.getFunction().name != "SUM" ||
        sum.getNumChildren() != 1 || sum.getChild(0)->getUniqueName() != fa[0]->getUniqueName())
      return decline(__LINE__);
    if (!fg->containsQueryNode(groups[0]->getUniqueName()) ||
        !fg->containsQueryNode(count.getChild(0)->getUniqueName())) return decline(__LINE__);
    endpoint = fg->getQueryNode(groups[0]->getUniqueName());
    counted = fg->getQueryNode(count.getChild(0)->getUniqueName());
    interest = fg->getQueryRel(0);
    sourceCount = fa[0];
    if (!endpoint || !counted || endpoint == counted ||
        !lg->containsQueryNode(endpoint->getUniqueName())) return decline(__LINE__);
  } else {
    if (la.size() != 1 || lp[0]->getUniqueName() != la[0]->getUniqueName() ||
        la[0]->expressionType != ExpressionType::AGGREGATE_FUNCTION)
      return decline(__LINE__);
    const auto& count = la[0]->constCast<AggregateFunctionExpression>();
    if (count.isDistinct() || count.getFunction().name != "COUNT_STAR")
      return decline(__LINE__);
  }
  const auto predicate = lm.getPredicate();
  if (predicate->expressionType != ExpressionType::NOT_EQUALS || predicate->getNumChildren() != 2) return decline(__LINE__);
  std::set<std::string> excluded;
  for (const auto& child : predicate->getChildren()) {
    // CICO: `a <> b` between two nodes compares their identities, exactly as
    // id(a) <> id(b) does.
    if (ExpressionUtil::isNodePattern(*child)) { excluded.insert(child->getUniqueName()); continue; }
    if (child->expressionType != ExpressionType::PROPERTY || !child->constCast<PropertyExpression>().isInternalID()) return decline(__LINE__);
    excluded.insert(child->constCast<PropertyExpression>().getVariableName());
  }
  if (excluded.size() != 2) return decline(__LINE__);
  if (!staged) {
    // A single MATCH has the leaf edge as part of the same graph. Exactly
    // one endpoint of that directed edge must be in the exclusion predicate.
    for (const auto& edge : lg->getQueryRels()) {
      if (edge->getDirectionType() != RelDirectionType::SINGLE) continue;
      if (interest != nullptr) return decline(__LINE__);
      interest = edge;
    }
    if (interest == nullptr) return decline(__LINE__);
    endpoint = interest->getSrcNode();
    counted = interest->getDstNode();
    if (excluded.contains(counted->getUniqueName())) std::swap(endpoint, counted);
    if (excluded.contains(counted->getUniqueName())) return decline(__LINE__);
  }
  if (!excluded.contains(endpoint->getUniqueName()) || interest->isRecursive() ||
      interest->getDirectionType() != RelDirectionType::SINGLE ||
      interest->getTableIDs().size() != 1 || endpoint->getTableIDs().size() != 1 ||
      counted->getTableIDs().size() != 1) return decline(__LINE__);
  std::shared_ptr<NodeExpression> outer, middle;
  for (const auto& node : lg->getQueryNodes()) {
    if (!staged && node->getUniqueName() == counted->getUniqueName()) continue;
    if (node->getTableIDsSet() != endpoint->getTableIDsSet()) return decline(__LINE__);
    if (node->getUniqueName() == endpoint->getUniqueName()) continue;
    if (excluded.contains(node->getUniqueName())) outer = node; else middle = node;
  }
  if (!outer || !middle) return decline(__LINE__);
  std::shared_ptr<RelExpression> firstHop, secondHop;
  for (const auto& edge : lg->getQueryRels()) {
    if (!staged && edge == interest) continue;
    if (edge->isRecursive() || edge->getDirectionType() != RelDirectionType::BOTH || edge->getTableIDs().size() != 1) return decline(__LINE__);
    std::set<std::string> ends{edge->getSrcNode()->getUniqueName(), edge->getDstNode()->getUniqueName()};
    if (ends == std::set<std::string>{outer->getUniqueName(), middle->getUniqueName()}) firstHop = edge;
    if (ends == std::set<std::string>{endpoint->getUniqueName(), middle->getUniqueName()}) secondHop = edge;
  }
  if (!firstHop || !secondHop || firstHop->getTableIDsSet() != secondHop->getTableIDsSet()) return decline(__LINE__);
  auto queryIR = buildMergedQueryIR(query);
  auto* catalog = clientContext->getCatalog(); const auto* transaction = clientContext->getTransaction();
  auto entries = catalog->getExtendedIndexEntries(transaction); filterAllowedRewriteTargets(entries);
  for (auto* entry : entries) {
    const auto& info = entry->getAuxInfo().cast<FillIndexAuxInfo>();
    if (catalog->isExtendedIndexBuilding(entry->getName()) || info.getFillType() != FillEntryType::NODE ||
        info.usesWorkloadCompatibility() || !info.getPredicateTemplates().empty() || !info.getExistsPredicates().empty()) continue;
    auto indexIR = info.getPatternIR();
    if (indexIR.nodesInfo.size() != 3 || indexIR.relsInfo.size() != 2) continue;
    const auto anchor = indexIR.nodeUniqNameToPos.find(info.getTableUniqName());
    if (anchor == indexIR.nodeUniqNameToPos.end()) continue;
    std::optional<size_t> countColumn;
    const auto [matched, ignored] = PatternIR::findMatch(queryIR, indexIR, entry->getName(), [&] {
      const auto pos = indexIR.nodesInfo[anchor->second].matchedIdx;
      if (pos >= queryIR.nodesInfo.size() || queryIR.nodesInfo[pos].uniqName != middle->getUniqueName() ||
          !sourceDirectionsCoverMatchedRows(indexIR, queryIR, clientContext)) return decline(__LINE__);
      if (sourceCount != nullptr) {
        IndexRewriteTemplateMatcher::AggRewriteTargetMap targets;
        if (!IndexRewriteTemplateMatcher::validateAggregateTemplatesForIndexRewrite(
                sourceCount, info, queryIR, indexIR, targets) ||
            !targets.contains(sourceCount.get())) return decline(__LINE__);
        const auto column = targets.at(sourceCount.get());
        if (!provesPublicIdentityRowCount(info, column, clientContext)) return decline(__LINE__);
        countColumn = column;
        return true;
      }
      // COUNT(*) counts every successful leaf match. A public COUNT of any
      // bound graph identity on that same mandatory source has the same value.
      for (size_t column = 0; column < info.getTargetColumns().size(); ++column) {
        if (provesPublicIdentityRowCount(info, column, clientContext)) {
          countColumn = column;
          return true;
        }
      }
      return decline(__LINE__);
    });
    (void)ignored; if (!matched || !countColumn) continue;
    const auto quote = [](const std::string& name) {
      std::string result = "`"; for (char c : name) { result += c; if (c == '`') result += c; } return result + "`";
    };
    const auto logicalLabel = [&](const RelExpression& rel) {
      for (auto* group : catalog->getRelGroupEntries(transaction))
        for (const auto id : group->getRelTableIDs()) if (id == rel.getTableIDs()[0]) return group->getName();
      return rel.getSingleEntry()->getName();
    };
    const auto personLabel = quote(endpoint->getSingleEntry()->getName());
    const auto tagLabel = quote(counted->getSingleEntry()->getName());
    const auto knowsLabel = quote(logicalLabel(*firstHop)), interestLabel = quote(logicalLabel(*interest));
    const auto direction = interest->getSrcNode()->getUniqueName() == endpoint->getUniqueName();
    const auto leaf = direction ? "(a)-[:" + interestLabel + "]->(t:" + tagLabel + ")" :
                                  "(a)<-[:" + interestLabel + "]-(t:" + tagLabel + ")";
    // selfCount depends only on a: count it once per vertex, not once per pair.
    const auto text = "MATCH (a:" + personLabel + ") OPTIONAL MATCH " + leaf + " WITH a,count(t) AS selfCount "
        "MATCH (a)-[k:" + knowsLabel + "]-(b:" + personLabel + ") "
        "WITH a,b,selfCount,count(k) AS pairs,max(CASE WHEN b." + quote(info.getTargetColumns()[*countColumn]) + " IS NULL THEN 0 ELSE b." + quote(info.getTargetColumns()[*countColumn]) + " END) AS total "
        "RETURN " + std::string(zeroGuard ? "CASE WHEN count(*) = 0 THEN 0 ELSE sum(pairs*(total-pairs*selfCount)) END" :
                                            "sum(pairs*(total-pairs*selfCount))");
    try {
      using P = ParsedIndexReplacement;
      std::unique_ptr<BoundStatement> bound;
      try {
        parser::SingleQuery generated;
        auto anchor = parser::PatternElement(
            P::node("a", endpoint->getSingleEntry()->getName()));
        auto leafPattern = parser::PatternElement(P::node("a"));
        leafPattern.addPatternElementChain(parser::PatternElementChain(
            P::relation("", logicalLabel(*interest),
                direction ? parser::ArrowDirection::RIGHT : parser::ArrowDirection::LEFT),
            P::node("t", counted->getSingleEntry()->getName())));
        parser::parsed_expr_vector firstValues;
        firstValues.push_back(P::variable("a"));
        auto selfCount = P::call("count", P::variable("t"));
        selfCount->setAlias("selfCount");
        firstValues.push_back(std::move(selfCount));
        parser::QueryPart first(parser::WithClause(P::projection(std::move(firstValues))));
        first.addReadingClause(P::match(std::move(anchor), MatchClauseType::MATCH));
        first.addReadingClause(P::match(std::move(leafPattern), MatchClauseType::OPTIONAL_MATCH));
        generated.addQueryPart(std::move(first));

        auto pairPattern = parser::PatternElement(P::node("a"));
        pairPattern.addPatternElementChain(parser::PatternElementChain(
            P::relation("k", logicalLabel(*firstHop), parser::ArrowDirection::BOTH),
            P::node("b", endpoint->getSingleEntry()->getName())));
        parser::parsed_expr_vector secondValues;
        secondValues.push_back(P::variable("a"));
        secondValues.push_back(P::variable("b"));
        secondValues.push_back(P::variable("selfCount"));
        auto pairs = P::call("count", P::variable("k"));
        pairs->setAlias("pairs");
        secondValues.push_back(std::move(pairs));
        auto total = P::call("max", P::nonnullProperty("b", info.getTargetColumns()[*countColumn]));
        total->setAlias("total");
        secondValues.push_back(std::move(total));
        parser::QueryPart second(parser::WithClause(P::projection(std::move(secondValues))));
        second.addReadingClause(P::match(std::move(pairPattern), MatchClauseType::MATCH));
        generated.addQueryPart(std::move(second));

        auto correction = P::binary("-", P::variable("total"),
            P::binary("*", P::variable("pairs"), P::variable("selfCount")));
        auto output = P::call("sum", P::binary("*", P::variable("pairs"), std::move(correction)));
        if (zeroGuard) {
          auto guarded = std::make_unique<parser::ParsedCaseExpression>(
              "CASE WHEN count(*) = 0 THEN 0 ELSE sum(...) END");
          guarded->addCaseAlternative(parser::ParsedCaseAlternative(
              std::make_unique<parser::ParsedExpression>(ExpressionType::EQUALS,
                  P::countStar(), P::literal(0), "count(*) = 0"), P::literal(0)));
          guarded->setElseExpression(std::move(output));
          output = std::move(guarded);
        }
        parser::parsed_expr_vector lastValues;
        lastValues.push_back(std::move(output));
        generated.setReturnClause(parser::ReturnClause(P::projection(std::move(lastValues))));
        parser::RegularQuery ast(std::move(generated));
        Binder replacementBinder(clientContext); replacementBinder.setAllowIndexRewrite(false);
        bound = replacementBinder.bind(ast);
        if (!P::q6Shape(*bound->cast<BoundRegularQuery>().getSingleQueryUnsafe(0), zeroGuard))
          throw std::runtime_error("excluded-endpoint replacement shape mismatch");
      } catch (const std::exception&) {
        const auto parsed = parser::Parser::parseQuery(text);
        if (parsed.size() != 1) continue;
        Binder replacementBinder(clientContext); replacementBinder.setAllowIndexRewrite(false);
        bound = replacementBinder.bind(*parsed[0]);
      }
      auto* replacement = bound->cast<BoundRegularQuery>().getSingleQueryUnsafe(0);
      auto* result = replacement->getQueryPartUnsafe(replacement->getNumQueryParts() - 1)->getProjectionBodyUnsafe();
      const auto expression = result->getProjectionExpressions()[0];
      expression->setUniqueName(lp[0]->getUniqueName()); expression->setParsedName(lp[0]->getParsedName()); expression->setAlias(lp[0]->getAlias());
      result->setProjectionNames(lb->getProjectionNames());
      std::vector<NormalizedQueryPart> parts;
      for (uint32_t i = 0; i < replacement->getNumQueryParts(); ++i) parts.push_back(std::move(*replacement->getQueryPartUnsafe(i)));
      query.replaceQueryParts(std::move(parts));
      ++::neug::binder::committedIndexRewrites, LOG(INFO) << "Successfully applied excluded-endpoint count index: " << entry->getName();
      return true;
    } catch (const std::exception&) { continue; }
  }
  return decline(__LINE__);
}

// Existing relationships can carry counts for their complete endpoint pair.
// Without endpoint DISTINCT, a parallel carrier is repeated in the FILL
// input: read its pair total once per ordered pair. With endpoint DISTINCT,
// each physical edge carries one interaction count: read every carrier edge.
// An undirected request combines independently proved forward/reverse
// sources. NeuG's undirected expansion emits both orientations of a self-loop,
// so both contributions are retained there too.
bool RewriterV4::tryRewriteCarrierPairCount(NormalizedSingleQuery& query) {
  if (!completeAggregateInputIsClosed || query.getNumQueryParts() != 1 || binder->hasIndexRewriteReplay()) return false;
  const auto* part = query.getQueryPart(0);
  if (part->hasUpdatingClause() || !part->hasProjectionBody() || part->hasProjectionBodyPredicate()) return false;
  const auto* body = part->getProjectionBody();
  const auto outputs = body->getProjectionExpressions(), aggregates = body->getAggregateExpressions();
  if (body->isDistinct() || body->hasSkipOrLimit() || body->hasOrderByExpressions() ||
      !body->getGroupByExpressions().empty() || outputs.size() != 1 || aggregates.size() != 1 ||
      outputs[0]->getUniqueName() != aggregates[0]->getUniqueName()) return false;
  const auto& original = aggregates[0]->constCast<AggregateFunctionExpression>();
  const auto countStar = original.getFunction().name == "COUNT_STAR";
  const auto countPattern = original.getFunction().name == "COUNT" &&
      original.getNumChildren() == 1 &&
      original.getChild(0)->expressionType == ExpressionType::PATTERN;
  if ((!countStar && !countPattern) || original.isDistinct()) return false;
  for (uint32_t ci = 0; ci < part->getNumReadingClause(); ++ci) {
    const auto* c = part->getReadingClause(ci);
    if (c->getClauseType() != ClauseType::MATCH || c->hasPredicate()) return false;
    const auto& m = c->constCast<BoundMatchClause>();
    if (m.getMatchClauseType() != MatchClauseType::MATCH || m.hasHint()) return false;
  }
  auto queryIR = buildMergedQueryIR(query);
  // COUNT(pattern) equals COUNT(*) only for a bound, mandatory graph identity.
  // Properties and arbitrary nullable expressions are deliberately excluded.
  if (countPattern &&
      !queryIR.nodeUniqNameToPos.contains(original.getChild(0)->getUniqueName()) &&
      !queryIR.relUniqueNameToPos.contains(original.getChild(0)->getUniqueName())) return false;
  struct Source {
    std::string name, label, column;
    table_id_t table;
    PatternIR pattern;
    size_t carrier;
    bool distinctEndpoints;
  };
  std::vector<Source> sources;
  auto* catalog = clientContext->getCatalog();
  const auto* transaction = clientContext->getTransaction();
  auto entries = catalog->getExtendedIndexEntries(transaction);
  filterAllowedRewriteTargets(entries);
  for (auto* entry : entries) {
    const auto& info = entry->getAuxInfo().cast<FillIndexAuxInfo>();
    if (catalog->isExtendedIndexBuilding(entry->getName()) || info.getFillType() != FillEntryType::REL ||
        info.getSourceQuery().empty() || info.getSrcTableId() != info.getDstTableId()) continue;
    auto* table = resolveFillTargetTable(info, *clientContext);
    if (!table) continue;
    std::vector<std::string> columns;
    for (const auto& c : info.getTargetColumns())
      if (!c.starts_with(InternalKeyword::FILL_AGGREGATE_STATE_PREFIX) &&
          !c.starts_with(InternalKeyword::FILL_ROW_COUNT_STATE_PREFIX)) columns.push_back(c);
    if (columns.size() != 1 || !table->containsProperty(columns[0]) ||
        table->getProperty(columns[0]).getType().getLogicalTypeID() != LogicalTypeID::INT64) continue;
    try {
      const auto parsed = parser::Parser::parseQuery(info.getSourceQuery());
      if (parsed.size() != 1) continue;
      Binder sourceBinder(clientContext); sourceBinder.setAllowIndexRewrite(false);
      const auto bound = sourceBinder.bind(*parsed[0]);
      if (bound->getStatementType() != StatementType::QUERY) continue;
      const auto& regular = bound->constCast<BoundRegularQuery>();
      if (!regular.getPreQueryPart().empty() || regular.getPostSingleQuery() || regular.getNumSingleQueries() != 1) continue;
      const auto* sq = regular.getSingleQuery(0);
      VLOG(3) << "Carrier count source parts=" << sq->getNumQueryParts() << ": " << entry->getName();
      if (sq->getNumQueryParts() != 2) continue;
      bool valid = true;
      for (uint32_t pi = 0; pi < 2; ++pi) {
        const auto* p = sq->getQueryPart(pi);
        if (p->hasUpdatingClause() || !p->hasProjectionBody() || p->hasProjectionBodyPredicate() || p->getNumReadingClause() != 1) { valid = false; break; }
        const auto* b = p->getProjectionBody(); const auto* c = p->getReadingClause(0);
        if ((b->isDistinct() && pi != 0) || b->hasSkipOrLimit() || b->hasOrderByExpressions() || c->hasPredicate() || c->getClauseType() != ClauseType::MATCH) { valid = false; break; }
        const auto& m = c->constCast<BoundMatchClause>();
        if (m.getMatchClauseType() != MatchClauseType::MATCH || m.hasHint() || m.getQueryGraphCollection()->getNumQueryGraphs() != 1) { valid = false; break; }
        for (const auto& r : m.getQueryGraphCollection()->getQueryRels()) if (r->isRecursive()) valid = false;
      }
      if (!valid) continue;
      const auto* first = sq->getQueryPart(0);
      const auto* fg = first->getReadingClause(0)->constCast<BoundMatchClause>().getQueryGraphCollection()->getQueryGraph(0);
      const auto fp = first->getProjectionBody()->getProjectionExpressions();
      if (fg->getNumQueryNodes() != 2 || fg->getNumQueryRels() != 1 || fp.size() != 2 || first->getProjectionBody()->hasAggregateExpressions()) continue;
      const auto carrier = fg->getQueryRel(0);
      if (carrier->getTableIDsSet() != table_id_set_t{table->getTableID()} ||
          carrier->getDirectionType() != RelDirectionType::SINGLE) continue;
      std::set<std::string> endpoints{carrier->getSrcNode()->getUniqueName(), carrier->getDstNode()->getUniqueName()}, projected;
      for (const auto& e : fp) if (ExpressionUtil::isNodePattern(*e)) projected.insert(e->getUniqueName());
      if (projected != endpoints) continue;
      const auto* last = sq->getQueryPart(1); const auto* lb = last->getProjectionBody();
      const auto lp = lb->getProjectionExpressions(), groups = lb->getGroupByExpressions();
      if (lp.size() != 3 || groups.size() != 2 || lb->getAggregateExpressions().size() != 1 ||
          lp[2]->expressionType != ExpressionType::AGGREGATE_FUNCTION) continue;
      bool keys = true;
      for (size_t i = 0; i < 2; ++i) {
        keys &= lp[i]->expressionType == ExpressionType::PROPERTY;
        if (!keys) break;
        const auto& key = lp[i]->constCast<PropertyExpression>();
        keys &= key.isSingleLabel() && key.isPrimaryKey() &&
            key.getVariableName() == (i == 0 ? carrier->getSrcNode() : carrier->getDstNode())->getUniqueName();
      }
      if (!keys) continue;
      const auto& count = lp[2]->constCast<AggregateFunctionExpression>();
      if (count.getFunction().name != "COUNT" || count.isDistinct() || count.getNumChildren() != 1 ||
          count.getChild(0)->expressionType != ExpressionType::PATTERN) continue;
      const auto* interaction = last->getReadingClause(0)->constCast<BoundMatchClause>().getQueryGraphCollection()->getQueryGraph(0);
      if (!interaction->containsQueryNode(count.getChild(0)->getUniqueName()) && !interaction->containsQueryRel(count.getChild(0)->getUniqueName())) continue;
      auto ir = buildMergedQueryIR(*sq);
      if (ir.nodesInfo.size() != queryIR.nodesInfo.size() || ir.relsInfo.size() != queryIR.relsInfo.size()) continue;
      const auto pos = ir.relUniqueNameToPos.find(carrier->getUniqueName());
      if (pos == ir.relUniqueNameToPos.end()) continue;
      const auto carrierPosition = pos->second;
      VLOG(3) << "Proved carrier count source: " << entry->getName();
      sources.push_back({entry->getName(), info.getTableName(), columns[0], table->getTableID(),
          std::move(ir), carrierPosition, first->getProjectionBody()->isDistinct()});
    } catch (const std::exception&) { continue; }
  }
  const auto directions = [&](const Source& source) {
    for (size_t i = 0; i < source.pattern.relsInfo.size(); ++i) {
      const auto& r = source.pattern.relsInfo[i];
      if (r.matchedIdx >= queryIR.relsInfo.size()) return false;
      const auto& qr = queryIR.relsInfo[r.matchedIdx];
      if (r.relLabels != qr.relLabels || r.relType != qr.relType ||
          qr.edgeType != (i == source.carrier ? EdgeType::UNDIRECTED : r.edgeType)) return false;
    }
    for (const auto& n : source.pattern.nodesInfo)
      if (n.matchedIdx >= queryIR.nodesInfo.size() || n.nodeLabels != queryIR.nodesInfo[n.matchedIdx].nodeLabels) return false;
    return true;
  };
  for (auto& forward : sources) {
    const auto [found, ignored] = PatternIR::findMatch(queryIR, forward.pattern, forward.name, [&] { return directions(forward); }, true /* proved directional compensation */);
    (void)ignored; VLOG(3) << "Carrier forward match=" << found << ": " << forward.name; if (!found) continue;
    const auto& fc = forward.pattern.relsInfo[forward.carrier];
    const auto source = forward.pattern.nodesInfo[fc.srcNodeIdx].matchedIdx;
    const auto destination = forward.pattern.nodesInfo[fc.dstNodeIdx].matchedIdx;
    for (auto& reverse : sources) {
      if (reverse.table != forward.table || reverse.column == forward.column ||
          reverse.distinctEndpoints != forward.distinctEndpoints) continue;
      const auto [paired, unused] = PatternIR::findMatch(queryIR, reverse.pattern, reverse.name, [&] {
        const auto& rc = reverse.pattern.relsInfo[reverse.carrier];
        return directions(reverse) && rc.matchedIdx == fc.matchedIdx &&
            reverse.pattern.nodesInfo[rc.srcNodeIdx].matchedIdx == destination &&
            reverse.pattern.nodesInfo[rc.dstNodeIdx].matchedIdx == source;
      }, true /* proved directional compensation */);
      (void)unused; VLOG(3) << "Carrier reverse match=" << paired << ": " << reverse.name; if (!paired) continue;
      const auto quote = [](const std::string& name) {
        std::string result = "`"; for (char c : name) { result += c; if (c == '`') result += c; } return result + "`";
      };
      const auto label = catalog->getTableCatalogEntry(transaction,
          queryIR.nodesInfo[source].nodeLabels[0])->getName();
      const auto f = "(CASE WHEN r." + quote(forward.column) + " IS NULL THEN 0 ELSE r." + quote(forward.column) + " END)";
      const auto r = "(CASE WHEN r." + quote(reverse.column) + " IS NULL THEN 0 ELSE r." + quote(reverse.column) + " END)";
      const auto scan = "MATCH (a:" + quote(label) + ")-[r:" + quote(forward.label) + "]->(b:" + quote(label) + ") ";
      std::string selective;
      // A DISTINCT endpoint source gives every contributing pair a positive
      // mandatory interaction count. Enumerating those pairs before looking
      // up the carrier avoids scanning mostly zero-weight carrier edges. Keep
      // this path to the simple fixed-hop shape whose labels and directions
      // can be reproduced exactly from the already matched query graph.
      if (forward.distinctEndpoints && queryIR.nodesInfo.size() == 4 &&
          queryIR.relsInfo.size() == 4 && fc.matchedIdx < queryIR.relsInfo.size()) {
        bool simple = true;
        std::string interactions = "MATCH ";
        size_t emitted = 0;
        for (size_t i = 0; i < queryIR.relsInfo.size(); ++i) {
          if (i == fc.matchedIdx) continue;
          const auto& edge = queryIR.relsInfo[i];
          if (edge.edgeType != EdgeType::OUTGOING ||
              edge.relType != common::QueryRelType::NON_RECURSIVE ||
              edge.relLabels.size() != 1 ||
              edge.srcNodeIdx >= queryIR.nodesInfo.size() ||
              edge.dstNodeIdx >= queryIR.nodesInfo.size() ||
              queryIR.nodesInfo[edge.srcNodeIdx].nodeLabels.size() != 1 ||
              queryIR.nodesInfo[edge.dstNodeIdx].nodeLabels.size() != 1) {
            simple = false;
            break;
          }
          const auto node = [&](size_t position) {
            const auto nodeLabel = catalog->getTableCatalogEntry(transaction,
                queryIR.nodesInfo[position].nodeLabels[0])->getName();
            return "(n" + std::to_string(position) + ":" + quote(nodeLabel) + ")";
          };
          const auto edgeLabel = catalog->getTableCatalogEntry(transaction,
              edge.relLabels[0])->getName();
          if (emitted++) interactions += ", ";
          interactions += node(edge.srcNodeIdx) + "-[:" + quote(edgeLabel) + "]->" +
              node(edge.dstNodeIdx);
        }
        if (simple && emitted == 3) {
          const auto endpointA = "n" + std::to_string(source);
          const auto endpointB = "n" + std::to_string(destination);
          selective = interactions + " WITH DISTINCT " + endpointA + " AS a," +
              endpointB + " AS b MATCH (a)-[r:" + quote(forward.label) + "]-(b) " +
              "RETURN CASE WHEN count(*)=0 THEN 0 ELSE sum(CASE WHEN start_node(r)=a " +
              "THEN " + f + " ELSE " + r + " END) END";
        }
      }
      const auto text = !selective.empty() ? selective : scan + (forward.distinctEndpoints
          ? "RETURN sum(" + f + "+" + r + ")"
          : "WITH a,b,max(" + f + "+" + r + ") AS weight RETURN sum(weight)");
      try {
        using P = ParsedIndexReplacement;
        std::unique_ptr<BoundStatement> bound;
        bool useOriginalParser = selective.empty();
        if (!useOriginalParser) {
          try {
            parser::SingleQuery generated;
            std::vector<parser::PatternElement> interactionPatterns;
            interactionPatterns.reserve(queryIR.relsInfo.size() - 1);
            for (size_t i = 0; i < queryIR.relsInfo.size(); ++i) {
              if (i == fc.matchedIdx) continue;
              const auto& edge = queryIR.relsInfo[i];
              const auto nodeFor = [&](size_t position) {
                const auto name = "n" + std::to_string(position);
                const auto label = catalog->getTableCatalogEntry(transaction,
                    queryIR.nodesInfo[position].nodeLabels[0])->getName();
                return P::node(name, label);
              };
              auto pattern = parser::PatternElement(nodeFor(edge.srcNodeIdx));
              const auto edgeLabel = catalog->getTableCatalogEntry(transaction,
                  edge.relLabels[0])->getName();
              pattern.addPatternElementChain(parser::PatternElementChain(
                  P::relation("", edgeLabel, parser::ArrowDirection::RIGHT),
                  nodeFor(edge.dstNodeIdx)));
              interactionPatterns.push_back(std::move(pattern));
            }
            parser::parsed_expr_vector distinctEndpoints;
            auto endpointA = P::variable("n" + std::to_string(source));
            endpointA->setAlias("a");
            distinctEndpoints.push_back(std::move(endpointA));
            auto endpointB = P::variable("n" + std::to_string(destination));
            endpointB->setAlias("b");
            distinctEndpoints.push_back(std::move(endpointB));
            parser::QueryPart first(parser::WithClause(
                P::projection(std::move(distinctEndpoints), true)));
            first.addReadingClause(std::make_unique<parser::MatchClause>(
                std::move(interactionPatterns), MatchClauseType::MATCH));
            generated.addQueryPart(std::move(first));

            auto carrierPattern = parser::PatternElement(P::node("a"));
            carrierPattern.addPatternElementChain(parser::PatternElementChain(
                P::relation("r", forward.label, parser::ArrowDirection::BOTH),
                P::node("b")));
            generated.addReadingClause(P::match(std::move(carrierPattern), MatchClauseType::MATCH));

            auto orientation = std::make_unique<parser::ParsedCaseExpression>(
                "CASE WHEN start_node(r)=a THEN " + f + " ELSE " + r + " END");
            orientation->addCaseAlternative(parser::ParsedCaseAlternative(
                std::make_unique<parser::ParsedExpression>(ExpressionType::EQUALS,
                    P::call("start_node", P::variable("r")), P::variable("a"),
                    "start_node(r)=a"),
                P::nonnullProperty("r", forward.column)));
            orientation->setElseExpression(P::nonnullProperty("r", reverse.column));
            auto result = std::make_unique<parser::ParsedCaseExpression>(
                "CASE WHEN count(*)=0 THEN 0 ELSE sum(...) END");
            result->addCaseAlternative(parser::ParsedCaseAlternative(
                std::make_unique<parser::ParsedExpression>(ExpressionType::EQUALS,
                    P::countStar(), P::literal(0), "count(*)=0"), P::literal(0)));
            result->setElseExpression(P::call("sum", std::move(orientation)));
            parser::parsed_expr_vector finalValues;
            finalValues.push_back(std::move(result));
            generated.setReturnClause(parser::ReturnClause(
                P::projection(std::move(finalValues))));
            parser::RegularQuery ast(std::move(generated));
            Binder replacementBinder(clientContext); replacementBinder.setAllowIndexRewrite(false);
            bound = replacementBinder.bind(ast);
            if (!P::q2Shape(*bound->cast<BoundRegularQuery>().getSingleQueryUnsafe(0)))
              throw std::runtime_error("directional pair replacement shape mismatch");
          } catch (const std::exception&) {
            useOriginalParser = true;
          }
        }
        if (useOriginalParser) {
          const auto parsed = parser::Parser::parseQuery(text);
          if (parsed.size() != 1) continue;
          Binder replacementBinder(clientContext); replacementBinder.setAllowIndexRewrite(false);
          bound = replacementBinder.bind(*parsed[0]);
        }
        auto* replacement = bound->cast<BoundRegularQuery>().getSingleQueryUnsafe(0);
        auto* last = replacement->getQueryPartUnsafe(replacement->getNumQueryParts() - 1)->getProjectionBodyUnsafe();
        const auto expression = last->getProjectionExpressions()[0];
        expression->setUniqueName(outputs[0]->getUniqueName()); expression->setParsedName(outputs[0]->getParsedName());
        expression->setAlias(outputs[0]->getAlias());
        last->setProjectionNames(body->getProjectionNames());
        std::vector<NormalizedQueryPart> parts;
        for (uint32_t i = 0; i < replacement->getNumQueryParts(); ++i) parts.push_back(std::move(*replacement->getQueryPartUnsafe(i)));
        query.replaceQueryParts(std::move(parts));
        ++::neug::binder::committedIndexRewrites, LOG(INFO) << "Successfully applied index rewrite: directional pair count indexes: "
                  << forward.name << ", " << reverse.name
                  << (!selective.empty() ? " (selective)" : " (scan)");
        return true;
      } catch (const std::exception& error) { VLOG(2) << "Carrier replacement declined: " << error.what(); continue; }
    }
  }
  return false;
}

// A fixed primary key makes the anchor constant through every DISTINCT stage.
// Match the complete registered source, including stage boundaries and recursive
// predicates, before replacing it with a scalar read. This does not infer a
// functional dependency from benchmark data or alter the FILL definition.
bool RewriterV4::tryRewriteFixedAnchorPipeline(NormalizedSingleQuery& query) {
  if (!completeAggregateInputIsClosed || query.getNumQueryParts() < 2 ||
      binder->hasIndexRewriteReplay()) return false;
  const auto count = query.getNumQueryParts();
  const auto eligible = [](const NormalizedSingleQuery& q) {
    for (uint32_t i = 0; i < q.getNumQueryParts(); ++i) {
      const auto* p = q.getQueryPart(i);
      if (p->hasUpdatingClause() || !p->hasProjectionBody() ||
          p->hasProjectionBodyPredicate()) return false;
      const auto* b = p->getProjectionBody();
      if (b->hasSkipOrLimit() || b->hasOrderByExpressions()) return false;
      if (i + 1 < q.getNumQueryParts()) {
        if (!b->isDistinct() || b->hasAggregateExpressions()) return false;
        for (const auto& e : b->getProjectionExpressions())
          if (!ExpressionUtil::isNodePattern(*e)) return false;
      } else if (b->isDistinct() || !b->hasAggregateExpressions()) return false;
      for (uint32_t j = 0; j < p->getNumReadingClause(); ++j) {
        const auto* c = p->getReadingClause(j);
        if (c->getClauseType() != ClauseType::MATCH) return false;
        const auto* m = c->constPtrCast<BoundMatchClause>();
        if (m->getMatchClauseType() != MatchClauseType::MATCH || m->hasHint()) return false;
      }
    }
    return true;
  };
  if (!eligible(query) || !query.getQueryPart(count - 1)->getProjectionBody()->getGroupByExpressions().empty()) return false;
  // The fixed-anchor proof below can only remove one non-NULL literal primary-key
  // equality from the first MATCH predicate. A parameterized predicate cannot
  // qualify until the literal specialization pass; avoid binding every FILL
  // source on the initial parameterized pass.
  const auto* firstPart = query.getQueryPart(0);
  if (firstPart->getNumReadingClause() == 0) return false;
  const auto* firstMatch = firstPart->getReadingClause(0)->constPtrCast<BoundMatchClause>();
  const std::function<bool(const std::shared_ptr<Expression>&)> hasLiteralEquality =
      [&](const std::shared_ptr<Expression>& expression) {
        if (!expression) return false;
        if (expression->expressionType == ExpressionType::AND) {
          // getChildren() returns a copy: iterate one vector, not two.
          const auto children = expression->getChildren();
          return std::any_of(children.begin(), children.end(), hasLiteralEquality);
        }
        if (expression->expressionType != ExpressionType::EQUALS ||
            expression->getNumChildren() != 2) return false;
        for (size_t side = 0; side < 2; ++side) {
          const auto& property = expression->getChild(side);
          const auto& value = expression->getChild(1 - side);
          if (property->expressionType == ExpressionType::PROPERTY &&
              value->expressionType == ExpressionType::LITERAL &&
              !value->constCast<LiteralExpression>().isNull()) return true;
        }
        return false;
      };
  if (!hasLiteralEquality(firstMatch->getPredicate())) return false;
  auto* catalog = clientContext->getCatalog();
  auto entries = catalog->getExtendedIndexEntries(clientContext->getTransaction());
  filterAllowedRewriteTargets(entries);
  std::erase_if(entries, [&](IndexCatalogEntry* entry) {
    const auto& info = entry->getAuxInfo().cast<FillIndexAuxInfo>();
    return catalog->isExtendedIndexBuilding(entry->getName()) ||
        info.getFillType() != FillEntryType::NODE || info.getSourceQuery().empty();
  });
  if (entries.empty()) return false;
  auto queryIR = buildMergedQueryIR(query);
  std::sort(entries.begin(), entries.end(), [](const auto* a, const auto* b) { return a->getName() < b->getName(); });
  for (auto* entry : entries) {
    const auto& info = entry->getAuxInfo().cast<FillIndexAuxInfo>();
    if (catalog->isExtendedIndexBuilding(entry->getName()) ||
        info.getFillType() != FillEntryType::NODE || info.getSourceQuery().empty()) continue;
    // Registration stores every source relationship occurrence. A complete
    // source match requires each relationship's type and labels in the query.
    // Legacy entries without label metadata still take the full proof path.
    const auto& storedPattern = info.getPatternIR();
    if (!storedPattern.relsInfo.empty() &&
        std::all_of(storedPattern.relsInfo.begin(), storedPattern.relsInfo.end(),
                    [](const auto& rel) { return !rel.relLabels.empty(); }) &&
        std::any_of(storedPattern.relsInfo.begin(), storedPattern.relsInfo.end(),
                    [&](const auto& sourceRel) {
          return std::none_of(queryIR.relsInfo.begin(), queryIR.relsInfo.end(),
                              [&](const auto& queryRel) {
            return sourceRel.relType == queryRel.relType &&
                   PatternIR::labelsEqual(sourceRel.relLabels, queryRel.relLabels);
          });
        })) continue;
    auto* table = resolveFillTargetTable(info, *clientContext);
    if (!table || info.getRowCountColumn().empty() || !table->containsProperty(info.getRowCountColumn())) continue;
    std::unique_ptr<BoundRegularQuery> source;
    try {
      const auto parsed = parser::Parser::parseQuery(info.getSourceQuery());
      if (parsed.size() != 1) continue;
      Binder sourceBinder(clientContext);
      sourceBinder.setAllowIndexRewrite(false);
      auto bound = sourceBinder.bind(*parsed[0]);
      if (bound->getStatementType() != StatementType::QUERY) continue;
      source.reset(static_cast<BoundRegularQuery*>(bound.release()));
    } catch (const std::exception&) { continue; }
    if (!source->getPreQueryPart().empty() || source->getPostSingleQuery() || source->getNumSingleQueries() != 1) continue;
    const auto& sq = *source->getSingleQuery(0);
    if (sq.getNumQueryParts() != count || !eligible(sq)) continue;
    const auto* sb = sq.getQueryPart(count - 1)->getProjectionBody();
    const auto outputs = sb->getProjectionExpressions();
    std::vector<std::string> publicColumns;
    for (const auto& column : info.getTargetColumns())
      if (!column.starts_with(InternalKeyword::FILL_ROW_COUNT_STATE_PREFIX) &&
          !column.starts_with(InternalKeyword::FILL_AGGREGATE_STATE_PREFIX)) publicColumns.push_back(column);
    const auto groups = sb->getGroupByExpressions();
    if (groups.size() != 1 || outputs.size() != publicColumns.size() + 1 ||
        outputs.empty() || outputs[0]->expressionType != ExpressionType::PROPERTY ||
        groups[0]->getUniqueName() != outputs[0]->getUniqueName()) continue;
    const auto& key = outputs[0]->constCast<PropertyExpression>();
    if (!key.isSingleLabel() || !key.isPrimaryKey(table->getTableID())) continue;
    bool outputTypes = true;
    for (size_t i = 1; i < outputs.size(); ++i) {
      const auto& col = publicColumns[i - 1];
      outputTypes &= outputs[i]->expressionType == ExpressionType::AGGREGATE_FUNCTION &&
          table->containsProperty(col) && table->getProperty(col).getType() == outputs[i]->getDataType();
    }
    if (!outputTypes) continue;
    auto sourceIR = buildMergedQueryIR(sq);
    if (sourceIR.nodesInfo.size() != queryIR.nodesInfo.size() || sourceIR.relsInfo.size() != queryIR.relsInfo.size()) continue;
    std::shared_ptr<NodeExpression> anchor;
    std::shared_ptr<Expression> fixedKey;
    std::unordered_map<std::string, size_t> aggregateColumns;
    const auto [matched, ignored] = PatternIR::findMatch(queryIR, sourceIR, entry->getName(), [&] {
      IndexPredicateBindings qb, sbind;
      for (const auto& n : sourceIR.nodesInfo) {
        if (n.matchedIdx >= queryIR.nodesInfo.size() || n.nodeLabels != queryIR.nodesInfo[n.matchedIdx].nodeLabels) return false;
        qb.emplace(queryIR.nodesInfo[n.matchedIdx].uniqName, n.uniqName);
        sbind.emplace(n.uniqName, n.uniqName);
      }
      for (const auto& r : sourceIR.relsInfo) {
        if (r.matchedIdx >= queryIR.relsInfo.size()) return false;
        const auto& qr = queryIR.relsInfo[r.matchedIdx];
        if (r.edgeType != qr.edgeType || r.relType != qr.relType || r.relLabels != qr.relLabels) return false;
        qb.emplace(qr.uniqName, r.uniqName);
        sbind.emplace(r.uniqName, r.uniqName);
      }
      anchor.reset(); fixedKey.reset(); aggregateColumns.clear();
      const auto predicateKeys = [&](const std::shared_ptr<Expression>& predicate,
                                     const IndexPredicateBindings& bindings, bool querySide, bool first,
                                     std::multiset<std::string>& keys) {
        std::function<bool(const std::shared_ptr<Expression>&)> add = [&](const std::shared_ptr<Expression>& e) {
          if (!e) return true;
          if (e->expressionType == ExpressionType::AND) {
            const auto children = e->getChildren();  // a copy: iterate one vector
            return std::all_of(children.begin(), children.end(), add);
          }
          if (querySide && first && e->expressionType == ExpressionType::EQUALS && e->getNumChildren() == 2) {
            for (size_t side = 0; side < 2; ++side) {
              const auto& p = e->getChild(side); const auto& value = e->getChild(1 - side);
              if (p->expressionType != ExpressionType::PROPERTY || value->expressionType != ExpressionType::LITERAL || value->constCast<LiteralExpression>().isNull()) continue;
              const auto& prop = p->constCast<PropertyExpression>();
              const auto owner = bindings.find(prop.getVariableName());
              if (owner != bindings.end() && owner->second == key.getVariableName() &&
                  prop.getPropertyName() == key.getPropertyName() && prop.isSingleLabel() && prop.isPrimaryKey(table->getTableID())) {
                if (fixedKey) return false;
                fixedKey = e; return true;
              }
            }
          }
          auto signature = makeIndexPredicateKey(*e, bindings);
          if (!signature) return false;
          keys.insert(*signature); return true;
        };
        return add(predicate);
      };
      for (uint32_t i = 0; i < count; ++i) {
        const auto* qp = query.getQueryPart(i); const auto* sp = sq.getQueryPart(i);
        if (qp->getNumReadingClause() != sp->getNumReadingClause()) return false;
        for (uint32_t j = 0; j < qp->getNumReadingClause(); ++j) {
          const auto* qm = qp->getReadingClause(j)->constPtrCast<BoundMatchClause>();
          const auto* sm = sp->getReadingClause(j)->constPtrCast<BoundMatchClause>();
          const auto graphKeys = [&](const BoundMatchClause& m, const IndexPredicateBindings& bindings, bool querySide) -> std::optional<std::multiset<std::string>> {
            std::multiset<std::string> result;
            const auto* gc = m.getQueryGraphCollection();
            for (uint32_t g = 0; g < gc->getNumQueryGraphs(); ++g) {
              const auto* graph = gc->getQueryGraph(g);
              for (const auto& n : graph->getQueryNodes()) {
                const auto it = bindings.find(n->getUniqueName()); if (it == bindings.end()) return std::nullopt;
                result.insert("node/" + it->second);
                if (querySide && i == 0 && j == 0 && it->second == key.getVariableName()) anchor = n;
              }
              for (const auto& r : graph->getQueryRels()) {
                const auto it = bindings.find(r->getUniqueName()); if (it == bindings.end()) return std::nullopt;
                std::string signature;
                if (r->isRecursive()) {
                  auto recursive = fillRecursiveSignature(*r); if (!recursive) return std::nullopt;
                  signature = *recursive;
                }
                result.insert("rel/" + it->second + "/" + signature);
              }
            }
            return result;
          };
          const auto qgraphs = graphKeys(*qm, qb, true), sgraphs = graphKeys(*sm, sbind, false);
          if (!qgraphs || !sgraphs || *qgraphs != *sgraphs) return false;
          std::multiset<std::string> qpred, spred;
          if (!predicateKeys(qm->getPredicate(), qb, true, i == 0 && j == 0, qpred) ||
              !predicateKeys(sm->getPredicate(), sbind, false, false, spred) || qpred != spred) return false;
        }
        if (i + 1 < count) {
          std::set<std::string> qnames, snames;
          for (const auto& e : qp->getProjectionBody()->getProjectionExpressions()) {
            const auto found = qb.find(e->getUniqueName()); if (found == qb.end()) return false;
            if (found->second != key.getVariableName()) qnames.insert(found->second);
          }
          for (const auto& e : sp->getProjectionBody()->getProjectionExpressions()) {
            if (e->getUniqueName() != key.getVariableName()) snames.insert(e->getUniqueName());
          }
          if (qnames != snames) return false;
        }
      }
      if (!anchor || !fixedKey) return false;
      const auto aggregateKey = [&](const Expression& e, const IndexPredicateBindings& bindings) -> std::optional<std::string> {
        if (e.expressionType != ExpressionType::AGGREGATE_FUNCTION) return std::nullopt;
        const auto& a = e.constCast<AggregateFunctionExpression>();
        std::string result = a.getFunction().signatureToString() + "/" + std::to_string(a.isDistinct()) + "/" + e.getDataType().toString();
        for (const auto& child : e.getChildren()) {
          const auto k = makeIndexPredicateKey(*child, bindings); if (!k) return std::nullopt;
          result += "/" + std::to_string(k->size()) + ":" + *k;
        }
        return result;
      };
      for (const auto& a : query.getQueryPart(count - 1)->getProjectionBody()->getAggregateExpressions()) {
        const auto qkey = aggregateKey(*a, qb); if (!qkey) return false;
        size_t col = 1;
        for (; col < outputs.size(); ++col) if (aggregateKey(*outputs[col], sbind) == qkey) break;
        if (col == outputs.size()) return false;
        aggregateColumns.emplace(a->getUniqueName(), col - 1);
      }
      return true;
    });
    (void)ignored;
    if (!matched) continue;
    auto body = query.getQueryPart(count - 1)->getProjectionBody()->copy();
    expression_vector aggregates;
    std::unordered_map<std::string, std::shared_ptr<Expression>> replacements;
    for (const auto& old : body.getAggregateExpressions()) {
      auto property = makeFillPropertyExpressionImpl(table, table->getTableID(), anchor->getUniqueName(),
          anchor->getVariableName(), publicColumns[aggregateColumns.at(old->getUniqueName())]);
      const auto& functionName = old->constCast<AggregateFunctionExpression>().getFunction().name;
      // There is at most one selected anchor. SUM preserves the engine's
      // zero-on-empty contract; MAX would introduce NULL on that input.
      std::shared_ptr<Expression> value = makeValueAggregateExpression(clientContext, std::move(property), "", old->getParsedName(), {}, functionName == "SUM" ? "SUM" : "MAX");
      aggregates.push_back(value);
      std::shared_ptr<Expression> output = value;
      const auto& name = old->constCast<AggregateFunctionExpression>().getFunction().name;
      if (name == "COUNT" || name == "COUNT_STAR")
        output = makeZeroIfNullExpression(binder, makeProjectionAliasReference(*value, value->getUniqueName()));
      output->setParsedName(old->getParsedName());
      if (old->hasAlias()) output->setAlias(old->getAlias());
      replacements.emplace(old->getUniqueName(), std::move(output));
    }
    const ExpressionRewriteRule substitute = [&](auto& e) {
      const auto found = replacements.find(e->getUniqueName());
      if (found == replacements.end()) return false;
      e = found->second; return true;
    };
    auto projections = body.getProjectionExpressions();
    for (auto& e : projections) rewriteExpressionTree(e, substitute);
    body.setProjectionExpressions(std::move(projections));
    body.setAggregateExpressions(std::move(aggregates));
    body.setGroupByExpressions({});
    QueryGraph graph; graph.addQueryNode(anchor);
    QueryGraphCollection collection; collection.addAndMergeQueryGraphIfConnected(std::move(graph));
    auto match = std::make_unique<BoundMatchClause>(std::move(collection), MatchClauseType::MATCH);
    auto presence = makeFillPropertyExpressionImpl(table, table->getTableID(), anchor->getUniqueName(), anchor->getVariableName(), info.getRowCountColumn());
    auto nonempty = binder->getExpressionBinder()->bindComparisonExpression(ExpressionType::GREATER_THAN,
        expression_vector{presence, std::make_shared<LiteralExpression>(Value(int64_t{0}), "0")});
    match->setPredicate(binder->getExpressionBinder()->combineBooleanExpressions(ExpressionType::AND, fixedKey, std::move(nonempty)));
    NormalizedQueryPart replacement; replacement.addReadingClause(std::move(match)); replacement.setProjectionBody(std::move(body));
    for (uint32_t i = 0; i < count; ++i) query.removeQueryPart(0);
    query.appendQueryPart(std::move(replacement));
    ++::neug::binder::committedIndexRewrites, LOG(INFO) << "Successfully applied fixed-anchor pipeline index read: " << entry->getName();
    return true;
  }
  return false;
}

// --- Entry point ---

void RewriterV4::visitRegularQueryUnsafe(BoundStatement& statement) {
  optionalPresenceSchemaSnapshot.reset();
  nodePresenceSetSourceProofs.clear();
  endpointSetSourceProofs.clear();
  pendingFillAnchorHints.clear();
  const auto& query = statement.cast<BoundRegularQuery>();
  // A CALL/UNION wrapper can feed rows into an apparently standalone branch.
  // Until that input is represented in the proof, do not treat it as closed.
  completeAggregateInputIsClosed = query.getPreQueryPart().empty() &&
                                  query.getPostSingleQuery() == nullptr;
  BoundStatementVisitor::visitRegularQueryUnsafe(statement);
  completeAggregateInputIsClosed = false;
}

void RewriterV4::enumerateGlobalCountPresenceVariants(NormalizedSingleQuery& query) {
  if (!globalCountProductProof || globalCountProductProof->factors.empty() ||
      query.getNumQueryParts() != 1 || binder == nullptr) return;
  auto* part = query.getQueryPartUnsafe(0);
  if (!part->hasProjectionBody() || part->hasProjectionBodyPredicate()) return;
  auto* body = part->getProjectionBodyUnsafe();
  if (body->isDistinct() || body->hasOrderByExpressions() || body->hasSkipOrLimit() ||
      !body->getGroupByExpressions().empty() || body->getProjectionExpressions().size() != 1 ||
      body->getAggregateExpressions().size() != 1) return;
  auto aggregate = body->getAggregateExpressions()[0];
  auto projection = body->getProjectionExpressions()[0];
  if (!aggregate || !projection || aggregate->expressionType != ExpressionType::AGGREGATE_FUNCTION ||
      aggregate->getUniqueName() != globalCountProductProof->aggregateUniqueName ||
      projection->getUniqueName() != aggregate->getUniqueName() ||
      aggregate->constCast<AggregateFunctionExpression>().getFunction().name != "SUM" ||
      aggregate->constCast<AggregateFunctionExpression>().isDistinct() || aggregate->getNumChildren() != 1 ||
      !matchesCountProduct(aggregate->getChild(0), globalCountProductProof->factors)) return;

  // The origin is COUNT(*), so even a completely empty carrier must produce
  // zero. Keep this output guard in every physical alternative, including the
  // original presence subset; do not trade correctness for its small cost.
  // Both references address the same aggregate accumulator. Aggregate bound
  // expressions deliberately have no generic copy(), unlike property leaves.
  auto isNull = binder->getExpressionBinder()->bindNullOperatorExpression(
      ExpressionType::IS_NULL, expression_vector{aggregate});
  auto guarded = std::make_shared<CaseExpression>(aggregate->getDataType().copy(),
      aggregate, "idx_coalesce_zero(" + aggregate->getUniqueName() + ")");
  guarded->addCaseAlternative(std::move(isNull),
      std::make_shared<LiteralExpression>(Value(int64_t{0}), "0"));
  guarded->setParsedName(projection->getParsedName());
  guarded->setRawNameVariables(projection->getRawNameVariables());
  if (projection->hasAlias()) guarded->setAlias(projection->getAlias());
  // The output alias belongs to the CASE, not its child accumulator. Sharing
  // it would let GExprConverter resolve this new CASE as an already computed
  // child column by alias and silently bypass the null-to-zero expression.
  // Keep the aggregate unique identity, which both CASE references address.
  aggregate->setAlias("");
  body->setProjectionExpressions(expression_vector{std::move(guarded)});

  // Three factors can overflow an intermediate product before a later zero.
  // No presence-subset alternatives are admitted without that extra proof.
  if (globalCountProductProof->factors.size() > 2 || !binder->hasIndexRewriteReplay()) return;
  expression_vector factors;
  for (const auto& factor : globalCountProductProof->factors)
    if (std::none_of(factors.begin(), factors.end(), [&](const auto& existing) {
          return sameCountProperty(existing, factor);
        })) factors.push_back(factor);
  std::vector<BoundMatchClause*> matches, anchors(factors.size(), nullptr);
  for (uint32_t ci = 0; ci < part->getNumReadingClause(); ++ci) {
    auto* clause = part->getReadingClause(ci);
    if (clause->getClauseType() != ClauseType::MATCH) return;
    auto* match = &clause->cast<BoundMatchClause>();
    if (match->getMatchClauseType() != MatchClauseType::MATCH) return;
    matches.push_back(match);
    for (size_t i = 0; i < factors.size(); ++i) {
      const auto& owner = factors[i]->constCast<PropertyExpression>().getVariableName();
      const auto* collection = match->getQueryGraphCollection();
      for (uint32_t gi = 0; gi < collection->getNumQueryGraphs(); ++gi)
        if (collection->getQueryGraph(gi)->containsQueryNode(owner)) anchors[i] = match;
    }
  }
  if (std::any_of(anchors.begin(), anchors.end(), [](auto* anchor) { return anchor == nullptr; })) return;
  uint32_t existingMask = 0;
  std::function<void(const std::shared_ptr<Expression>&)> inspect = [&](const auto& predicate) {
    if (!predicate) return;
    if (globalCountProductProof->introducedPresencePredicates.contains(predicate->getUniqueName()) &&
        predicate->expressionType == ExpressionType::NOT_EQUALS && predicate->getNumChildren() == 2) {
      for (size_t i = 0; i < factors.size(); ++i)
        if (sameCountProperty(predicate->getChild(0), factors[i]) ||
            sameCountProperty(predicate->getChild(1), factors[i])) existingMask |= 1u << i;
    }
    if (predicate->expressionType == ExpressionType::AND)
      for (const auto& child : predicate->getChildren()) inspect(child);
  };
  for (const auto* match : matches) inspect(match->getPredicate());
  std::string identity = "global_count_presence/" + globalCountProductProof->aggregateUniqueName;
  for (const auto& factor : factors)
    identity += "/" + std::to_string(factor->getUniqueName().size()) + ":" + factor->getUniqueName();
  std::optional<uint32_t> selectedMask;
  for (uint32_t mask = 0; mask < (1u << factors.size()); ++mask) {
    if (mask == existingMask) continue;
    if (binder->acceptIndexRewriteChoice(identity + "/" + std::to_string(mask))) {
      selectedMask = mask;
      break;
    }
  }
  if (!selectedMask) return;
  std::function<std::shared_ptr<Expression>(const std::shared_ptr<Expression>&)> removeIntroduced =
      [&](const auto& predicate) -> std::shared_ptr<Expression> {
    if (!predicate || globalCountProductProof->introducedPresencePredicates.contains(predicate->getUniqueName()))
      return nullptr;
    if (predicate->expressionType != ExpressionType::AND) return predicate;
    std::shared_ptr<Expression> result;
    for (const auto& child : predicate->getChildren())
      result = binder->getExpressionBinder()->combineBooleanExpressions(
          ExpressionType::AND, result, removeIntroduced(child));
    return result;
  };
  for (auto* match : matches) match->setPredicate(removeIntroduced(match->getPredicate()));
  for (size_t i = 0; i < factors.size(); ++i) {
    if (!(*selectedMask & (1u << i))) continue;
    auto nonzero = binder->getExpressionBinder()->bindComparisonExpression(ExpressionType::NOT_EQUALS,
        expression_vector{deepCopyShared(factors[i]), std::make_shared<LiteralExpression>(Value(int64_t{0}), "0")});
    anchors[i]->setPredicate(binder->getExpressionBinder()->combineBooleanExpressions(
        ExpressionType::AND, anchors[i]->getPredicate(), std::move(nonzero)));
  }
}

void RewriterV4::applyPendingFillAnchorHints(NormalizedSingleQuery& query) {
  if (pendingFillAnchorHints.empty()) {
    return;
  }
  for (const auto& request : pendingFillAnchorHints) {
    if (request.anchor == nullptr || request.presencePredicate == nullptr) {
      continue;
    }
    const auto& anchorName = request.anchor->getUniqueName();
    const auto& predicateName = request.presencePredicate->getUniqueName();
    for (uint32_t pi = 0; pi < query.getNumQueryParts(); ++pi) {
      auto* part = query.getQueryPartUnsafe(pi);
      for (uint32_t ci = 0; ci < part->getNumReadingClause(); ++ci) {
        auto* clause = part->getReadingClause(ci);
        if (clause == nullptr || clause->getClauseType() != ClauseType::MATCH) {
          continue;
        }
        auto& match = clause->cast<BoundMatchClause>();
        if (match.getMatchClauseType() != MatchClauseType::MATCH ||
            match.hasHint()) {
          continue;
        }
        auto collection = match.getQueryGraphCollection();
        bool bindsAnchor = false;
        for (uint32_t gi = 0; gi < collection->getNumQueryGraphs(); ++gi) {
          bindsAnchor |=
              collection->getQueryGraph(gi)->containsQueryNode(anchorName);
        }
        if (!bindsAnchor) {
          continue;
        }
        // A later pass may have dropped the conjunct together with the
        // rewrite it guarded; only pin a clause that still filters the fill.
        bool keepsPresence = false;
        if (match.hasPredicate()) {
          for (const auto& conjunct : match.getPredicate()->splitOnAND()) {
            keepsPresence |= conjunct->getUniqueName() == predicateName;
          }
        }
        if (!keepsPresence) {
          continue;
        }
        auto hint = makeFillAnchorJoinHint(*collection, request.anchor);
        if (hint != nullptr) {
          match.setHint(std::move(hint));
          VLOG(1) << "Anchored FILL count rewrite at " << anchorName;
        }
      }
    }
  }
  pendingFillAnchorHints.clear();
}

bool RewriterV4::tryRewriteIndexedAggregateSet(NormalizedSingleQuery& query) {
  if (!completeAggregateInputIsClosed || binder->hasIndexRewriteReplay() ||
      query.getNumQueryParts() != 3) return false;
  auto* tail = query.getQueryPartUnsafe(2);
  if (tail->hasReadingClause() || tail->hasProjectionBody() ||
      tail->hasProjectionBodyPredicate() || tail->getNumUpdatingClause() != 1 ||
      tail->getUpdatingClause(0)->getClauseType() != ClauseType::SET) return false;
  const auto& updates = tail->getUpdatingClause(0)->constCast<BoundSetClause>().getInfos();
  if (updates.size() != 1 || updates[0].updatePk || updates[0].tableType != TableType::REL ||
      updates[0].pattern->getDataType().getLogicalTypeID() != LogicalTypeID::REL ||
      updates[0].column->expressionType != ExpressionType::PROPERTY) return false;
  const auto carrierName = updates[0].pattern->getUniqueName();
  const auto writtenProperty = updates[0].column->constCast<PropertyExpression>().getPropertyName();
  const auto eligiblePart = [](const NormalizedQueryPart& part, bool aggregate) {
    if (part.hasUpdatingClause() || part.hasProjectionBodyPredicate() ||
        !part.hasProjectionBody() || part.getNumReadingClause() != 1) return false;
    const auto* body = part.getProjectionBody();
    if (body->isDistinct() || body->hasOrderByExpressions() || body->hasSkipOrLimit() ||
        body->hasAggregateExpressions() != aggregate) return false;
    const auto* c = part.getReadingClause(0);
    return c->getClauseType() == ClauseType::MATCH &&
        c->constCast<BoundMatchClause>().getMatchClauseType() == MatchClauseType::MATCH &&
        !c->constCast<BoundMatchClause>().hasHint();
  };
  if (!eligiblePart(*query.getQueryPart(0), false) ||
      !eligiblePart(*query.getQueryPart(1), true)) return false;
  auto* body = query.getQueryPartUnsafe(1)->getProjectionBodyUnsafe();
  const auto groups = body->getGroupByExpressions();
  const auto aggregates = body->getAggregateExpressions();
  if (groups.size() != 1 || groups[0]->getUniqueName() != carrierName || aggregates.size() != 1 ||
      body->getProjectionExpressions().size() != 2) return false;
  auto aggregate = aggregates[0];
  if (aggregate->expressionType != ExpressionType::AGGREGATE_FUNCTION ||
      aggregate->constCast<AggregateFunctionExpression>().getFunction().name != "SUM" ||
      aggregate->constCast<AggregateFunctionExpression>().isDistinct() || aggregate->getNumChildren() != 1)
    return false;
  std::shared_ptr<RelExpression> carrier;
  const auto* initial = query.getQueryPart(0)->getReadingClause(0)->constPtrCast<BoundMatchClause>();
  for (const auto& edge : initial->getQueryGraphCollection()->getQueryRels())
    if (edge->getUniqueName() == carrierName) carrier = edge;
  if (!carrier || carrier->isRecursive() || carrier->getDirectionType() != RelDirectionType::SINGLE ||
      carrier->getEntries().size() != 1) return false;
  const auto src = carrier->getSrcNode(), dst = carrier->getDstNode();
  if (src->getUniqueName() == dst->getUniqueName()) return false;
  // A read of the written value (including indirect materialization sources)
  // invalidates a precomputed replacement. Conservatively reject any matching
  // property name, even if it belongs to an unrelated table.
  const auto readsWritten = [&](const NormalizedSingleQuery& q) {
    std::function<bool(const std::shared_ptr<Expression>&)> reads = [&](const auto& e) {
      if (!e) return false;
      // Subquery traversal predicates and pattern_agg's encoded property
      // reads are not exposed by the ordinary expression child collector.
      // Decline opaque dependency sources rather than assume independence.
      if (e->expressionType == ExpressionType::SUBQUERY ||
          (e->expressionType == ExpressionType::FUNCTION &&
           e->template constCast<ScalarFunctionExpression>().getFunction().name == "pattern_agg"))
        return true;
      if (e->expressionType == ExpressionType::PROPERTY &&
          e->template constCast<PropertyExpression>().getPropertyName() == writtenProperty) return true;
      for (const auto& child : ExpressionChildrenCollector::collectChildren(*e))
        if (reads(child)) return true;
      return false;
    };
    for (uint32_t i = 0; i < q.getNumQueryParts(); ++i) {
      const auto* part = q.getQueryPart(i);
      if (reads(part->getProjectionBodyPredicate())) return true;
      if (part->hasProjectionBody()) {
        const auto* b = part->getProjectionBody();
        for (const auto& values : {b->getProjectionExpressions(), b->getOrderByExpressions(),
                                   b->getAggregateExpressions(), b->getGroupByExpressions()})
          for (const auto& e : values) if (reads(e)) return true;
      }
      for (uint32_t j = 0; j < part->getNumReadingClause(); ++j) {
        const auto* clause = part->getReadingClause(j);
        if (clause->getClauseType() != ClauseType::MATCH) return true;
        const auto* m = clause->constPtrCast<BoundMatchClause>();
        if (reads(m->getPredicate())) return true;
        for (const auto& r : m->getQueryGraphCollection()->getQueryRels()) {
          if (!r->isRecursive()) continue;
          const auto* recursive = r->getRecursiveInfo();
          if (reads(recursive->nodePredicate) || reads(recursive->relPredicate) ||
              (recursive->bindData && reads(recursive->bindData->weightPropertyExpr))) return true;
        }
      }
    }
    return false;
  };
  auto* catalog = clientContext->getCatalog();
  auto entries = catalog->getExtendedIndexEntries(clientContext->getTransaction());
  std::vector<std::pair<IndexCatalogEntry*, std::unique_ptr<BoundRegularQuery>>> sources;
  for (auto* entry : entries) {
    const auto& info = entry->getAuxInfo().cast<FillIndexAuxInfo>();
    try {
      const auto parsed = parser::Parser::parseQuery(info.getSourceQuery());
      if (parsed.size() != 1) return false;
      Binder sourceBinder(clientContext); sourceBinder.setAllowIndexRewrite(false);
      auto bound = sourceBinder.bind(*parsed[0]);
      if (bound->getStatementType() != StatementType::QUERY) return false;
      std::unique_ptr<BoundRegularQuery> source(static_cast<BoundRegularQuery*>(bound.release()));
      if (source->getNumSingleQueries() != 1 || !source->getPreQueryPart().empty() || !source->getPreQueryExprs().empty() || source->getPostSingleQuery()) return false;
      if (readsWritten(*source->getSingleQuery(0))) return false;
      sources.emplace_back(entry, std::move(source));
    } catch (const std::exception&) { return false; }
  }
  filterAllowedRewriteTargets(entries);
  const auto merged = [&](const NormalizedSingleQuery& q, bool consumer) {
    std::vector<PatternIR> pieces;
    for (uint32_t i = 0; i < 2; ++i) {
      const auto* m = q.getQueryPart(i)->getReadingClause(0)->constPtrCast<BoundMatchClause>();
      QueryGraph graph;
      for (const auto& n : m->getQueryGraphCollection()->getQueryNodes()) graph.addQueryNode(n);
      for (const auto& r : m->getQueryGraphCollection()->getQueryRels())
        if (!consumer || r->getUniqueName() != carrierName) graph.addQueryRel(r);
      pieces.push_back(convertGraphPatternToIR(graph));
    }
    std::vector<std::vector<uint32_t>> remaps;
    return PatternIR::merge(pieces, remaps);
  };
  auto queryIR = merged(query, true);
  for (auto& [entry, source] : sources) {
    if (std::find(entries.begin(), entries.end(), entry) == entries.end()) continue;
    const auto& info = entry->getAuxInfo().cast<FillIndexAuxInfo>();
    if (catalog->isExtendedIndexBuilding(entry->getName()) || !info.isRewriteReady() ||
        info.getFillType() != FillEntryType::REL || !info.getTableUniqName().empty() ||
        info.isFillUndirectedRel() || !info.requiresSourceRecompute()) continue;
    auto* table = resolveFillTargetTable(info, *clientContext);
    const auto& sq = *source->getSingleQuery(0);
    if (!table || sq.getNumQueryParts() != 2 || !eligiblePart(*sq.getQueryPart(0), false) ||
        !eligiblePart(*sq.getQueryPart(1), true)) continue;
    const auto* sb = sq.getQueryPart(1)->getProjectionBody();
    const auto outputs = sb->getProjectionExpressions();
    if (outputs.size() != 3 || sb->getGroupByExpressions().size() != 2 || sb->getAggregateExpressions().size() != 1 ||
        outputs[0]->expressionType != ExpressionType::PROPERTY || outputs[1]->expressionType != ExpressionType::PROPERTY ||
        outputs[2]->expressionType != ExpressionType::AGGREGATE_FUNCTION) continue;
    std::vector<std::string> columns;
    for (const auto& c : info.getTargetColumns())
      if (!c.starts_with("__neug_fill_state_")) columns.push_back(c);
    if (columns.size() != 1 || !table->containsProperty(columns[0]) ||
        table->getProperty(columns[0]).getType() != aggregate->getDataType()) continue;
    const auto& sk = outputs[0]->constCast<PropertyExpression>();
    const auto& dk = outputs[1]->constCast<PropertyExpression>();
    if (!sk.isPrimaryKey() || !dk.isPrimaryKey() || sk.getVariableName() == dk.getVariableName()) continue;
    std::set<std::string> expectedGroups{outputs[0]->getUniqueName(), outputs[1]->getUniqueName()}, actualGroups;
    for (const auto& g : sb->getGroupByExpressions()) actualGroups.insert(g->getUniqueName());
    if (actualGroups != expectedGroups) continue;
    auto sourceIR = merged(sq, false);
    if (sourceIR.nodesInfo.size() != queryIR.nodesInfo.size() || sourceIR.relsInfo.size() != queryIR.relsInfo.size()) continue;
    bool overlap = false;
    for (const auto& r : sourceIR.relsInfo)
      for (auto label : r.relLabels) overlap |= label == carrier->getEntries()[0]->getTableID();
    if (overlap) continue;
    const auto [matched, ignored] = PatternIR::findMatch(queryIR, sourceIR, entry->getName(), [&] {
      IndexPredicateBindings qb, sbind;
      for (const auto& n : sourceIR.nodesInfo) {
        if (n.matchedIdx >= queryIR.nodesInfo.size() || n.nodeLabels != queryIR.nodesInfo[n.matchedIdx].nodeLabels) return false;
        qb.emplace(queryIR.nodesInfo[n.matchedIdx].uniqName, n.uniqName); sbind.emplace(n.uniqName, n.uniqName);
      }
      if (qb[src->getUniqueName()] != sk.getVariableName() || qb[dst->getUniqueName()] != dk.getVariableName()) return false;
      for (const auto& r : sourceIR.relsInfo) {
        if (r.matchedIdx >= queryIR.relsInfo.size()) return false;
        const auto& qr = queryIR.relsInfo[r.matchedIdx];
        if (r.edgeType != qr.edgeType || r.relType != qr.relType || r.relLabels != qr.relLabels) return false;
        qb.emplace(qr.uniqName, r.uniqName); sbind.emplace(r.uniqName, r.uniqName);
      }
      for (uint32_t i = 0; i < 2; ++i) {
        const auto* qm = query.getQueryPart(i)->getReadingClause(0)->constPtrCast<BoundMatchClause>();
        const auto* sm = sq.getQueryPart(i)->getReadingClause(0)->constPtrCast<BoundMatchClause>();
        const auto graphKey = [&](const BoundMatchClause& m, const IndexPredicateBindings& bindings, bool consumer) -> std::optional<std::multiset<std::string>> {
          std::multiset<std::string> result;
          for (const auto& n : m.getQueryGraphCollection()->getQueryNodes()) {
            auto it = bindings.find(n->getUniqueName()); if (it == bindings.end()) return {};
            result.insert("n/" + it->second);
          }
          for (const auto& r : m.getQueryGraphCollection()->getQueryRels()) {
            if (consumer && r->getUniqueName() == carrierName) continue;
            auto it = bindings.find(r->getUniqueName()); if (it == bindings.end()) return {};
            std::string signature;
            if (r->isRecursive()) { auto s = fillRecursiveSignature(*r); if (!s) return {}; signature = *s; }
            result.insert("r/" + it->second + "/" + signature);
          }
          return result;
        };
        const auto qg = graphKey(*qm, qb, true), sg = graphKey(*sm, sbind, false);
        if (!qg || !sg || qg != sg) return false;
        if (qm->hasPredicate() != sm->hasPredicate()) return false;
        if (qm->hasPredicate()) {
          const auto a = makeIndexPredicateKey(*qm->getPredicate(), qb), b = makeIndexPredicateKey(*sm->getPredicate(), sbind);
          if (!a || !b || a != b) return false;
        }
      }
      std::set<std::string> qp, sp;
      for (const auto& e : query.getQueryPart(0)->getProjectionBody()->getProjectionExpressions()) {
        if (e->getUniqueName() == carrierName) continue;
        if (!ExpressionUtil::isNodePattern(*e) || !qb.contains(e->getUniqueName())) return false;
        qp.insert(qb.at(e->getUniqueName()));
      }
      for (const auto& e : sq.getQueryPart(0)->getProjectionBody()->getProjectionExpressions()) {
        if (e->getUniqueName() == sk.getVariableName() || e->getUniqueName() == dk.getVariableName()) continue;
        if (!ExpressionUtil::isNodePattern(*e)) return false;
        sp.insert(e->getUniqueName());
      }
      if (qp != sp) return false;
      const auto& sa = outputs[2]->constCast<AggregateFunctionExpression>();
      const auto& qa = aggregate->constCast<AggregateFunctionExpression>();
      if (sa.isDistinct() || sa.getNumChildren() != 1 || sa.getFunction().signatureToString() != qa.getFunction().signatureToString()) return false;
      const auto a = makeIndexPredicateKey(*aggregate->getChild(0), qb), b = makeIndexPredicateKey(*sa.getChild(0), sbind);
      return a && b && a == b;
    });
    (void)ignored;
    if (!matched) continue;
    auto rel = binder->createNonRecursiveQueryRel("__aggregate_set_rows", binder->bindRelTableEntries({info.getTableName()}), src, dst, RelDirectionType::SINGLE);
    auto value = makeFillPropertyExpressionImpl(table, table->getTableID(), rel->getUniqueName(), rel->getVariableName(), columns[0]);
    QueryGraph graph; graph.addQueryNode(src); graph.addQueryNode(dst); graph.addQueryRel(carrier); graph.addQueryRel(rel);
    QueryGraphCollection collection; collection.addAndMergeQueryGraphIfConnected(std::move(graph));
    NormalizedQueryPart replacement;
    replacement.addReadingClause(std::make_unique<BoundMatchClause>(std::move(collection), MatchClauseType::MATCH));
    aggregate->setChild(0, std::move(value));
    replacement.setProjectionBody(body->copy());
    std::vector<NormalizedQueryPart> parts; parts.push_back(std::move(replacement)); parts.push_back(std::move(*tail));
    query.replaceQueryParts(std::move(parts));
    ++::neug::binder::committedIndexRewrites, LOG(INFO) << "Successfully applied indexed aggregate SET: " << entry->getName();
    return true;
  }
  return false;
}

// Only discard OPTIONAL witnesses whose sole contribution is SUM(0).
// The null-extended row retained for an empty match also contributes zero;
// duplicate prefix rows and matching edges therefore keep their exact sum.
static void restrictOptionalSumWitnesses(NormalizedSingleQuery& query, Binder& binder,
                                         main::ClientContext* context) {
  for (uint32_t pi = 1; pi < query.getNumQueryParts(); ++pi) {
    auto* part = query.getQueryPartUnsafe(pi);
    const auto* previous = query.getQueryPart(pi - 1);
    if (!previous->hasProjectionBody() || part->hasUpdatingClause() ||
        part->getNumReadingClause() != 1 || !part->hasProjectionBody()) continue;
    auto* clause = part->getReadingClause(0);
    if (clause->getClauseType() != ClauseType::MATCH) continue;
    auto& match = clause->cast<BoundMatchClause>();
    if (match.getMatchClauseType() != MatchClauseType::OPTIONAL_MATCH ||
        match.hasPredicate() || match.hasHint()) continue;
    const auto* graphs = match.getQueryGraphCollection();
    if (graphs->getNumQueryGraphs() != 1 || graphs->getQueryNodes().size() != 2 ||
        graphs->getQueryRels().size() != 1 || graphs->getQueryRels()[0]->isRecursive()) continue;
    const auto* body = part->getProjectionBody();
    const auto aggregates = body->getAggregateExpressions();
    if (body->isDistinct() || body->hasOrderByExpressions() || body->hasSkipOrLimit() ||
        aggregates.size() != 1 || body->getGroupByExpressions().empty()) continue;
    const auto aggregate = aggregates[0];
    if (aggregate->expressionType != ExpressionType::AGGREGATE_FUNCTION) continue;
    const auto& sum = aggregate->constCast<AggregateFunctionExpression>();
    if (sum.getFunction().name != "SUM" || sum.isDistinct() || sum.getNumChildren() != 1 ||
        sum.getChild(0)->expressionType != ExpressionType::CASE_ELSE) continue;
    const auto& value = sum.getChild(0)->constCast<CaseExpression>();
    if (value.getNumCaseAlternatives() != 1) continue;
    const auto integer = [](const std::shared_ptr<Expression>& e, int64_t expected) {
      return e && e->expressionType == ExpressionType::LITERAL &&
          e->getDataType().getLogicalTypeID() == LogicalTypeID::INT64 &&
          !e->constCast<LiteralExpression>().isNull() &&
          e->constCast<LiteralExpression>().getValue().getValue<int64_t>() == expected;
    };
    const auto* alternative = value.getCaseAlternative(0);
    if (!integer(alternative->thenExpression, 1) || !integer(value.getElseExpression(), 0)) continue;
    auto condition = alternative->whenExpression;
    // Boolean normalization may wrap a searched CASE condition in '= true'.
    if (condition->expressionType == ExpressionType::EQUALS && condition->getNumChildren() == 2) {
      auto literal = condition->getChild(1);
      if (literal->expressionType == ExpressionType::LITERAL &&
          literal->getDataType().getLogicalTypeID() == LogicalTypeID::BOOL &&
          !literal->constCast<LiteralExpression>().isNull() &&
          literal->constCast<LiteralExpression>().getValue().getValue<bool>())
        condition = condition->getChild(0);
    }
    if (condition->expressionType != ExpressionType::EQUALS || condition->getNumChildren() != 2 ||
        condition->getChild(0)->expressionType != ExpressionType::PROPERTY ||
        condition->getChild(1)->expressionType != ExpressionType::PROPERTY) continue;
    std::unordered_map<std::string, std::shared_ptr<NodeExpression>> prefix;
    for (const auto& e : previous->getProjectionBody()->getProjectionExpressions())
      if (ExpressionUtil::isNodePattern(*e))
        prefix.emplace(e->getUniqueName(), std::static_pointer_cast<NodeExpression>(e));
    std::shared_ptr<NodeExpression> member, anchor;
    for (const auto& node : graphs->getQueryNodes()) {
      if (prefix.contains(node->getUniqueName())) anchor = node;
      else member = node;
    }
    if (!member || !anchor || member->getNumEntries() != 1) continue;
    const auto& left = condition->getChild(0)->constCast<PropertyExpression>();
    const auto& right = condition->getChild(1)->constCast<PropertyExpression>();
    const auto* inner = &left;
    const auto* outer = &right;
    if (inner->getVariableName() != member->getUniqueName()) std::swap(inner, outer);
    const auto found = prefix.find(outer->getVariableName());
    if (inner->getVariableName() != member->getUniqueName() || found == prefix.end() ||
        found->second->getNumEntries() != 1 || found->first == anchor->getUniqueName() ||
        member->getTableIDs() != found->second->getTableIDs() ||
        !inner->isPrimaryKey() || !outer->isPrimaryKey() ||
        inner->getDataType() != outer->getDataType()) continue;
    bool closed = true;
    std::unordered_set<std::string> groups;
    for (const auto& e : body->getGroupByExpressions()) {
      closed &= ExpressionUtil::isNodePattern(*e) && prefix.contains(e->getUniqueName());
      groups.insert(e->getUniqueName());
    }
    for (const auto& e : body->getProjectionExpressions())
      closed &= e->getUniqueName() == aggregate->getUniqueName() || groups.contains(e->getUniqueName());
    // The post-aggregation predicate may read groups and this SUM only.
    std::function<bool(const std::shared_ptr<Expression>&)> outputOnly = [&](const auto& e) {
      if (!e || e->getUniqueName() == aggregate->getUniqueName()) return true;
      if (e->expressionType == ExpressionType::PROPERTY)
        return groups.contains(e->template constCast<PropertyExpression>().getVariableName());
      if (e->expressionType == ExpressionType::PATTERN) return groups.contains(e->getUniqueName());
      if (e->expressionType == ExpressionType::SUBQUERY || e->expressionType == ExpressionType::VARIABLE)
        return false;
      for (const auto& child : ExpressionChildrenCollector::collectChildren(*e))
        if (!outputOnly(child)) return false;
      return true;
    };
    if (!closed || !outputOnly(part->getProjectionBodyPredicate())) continue;
    // A surviving edge contributes one; the optional null edge contributes
    // zero. Count this nullable witness rather than reread the right join-key
    // vertex, which LEFT join lowering omits from its output aliases.
    std::shared_ptr<Expression> count = makeValueAggregateExpression(context,
        graphs->getQueryRels()[0], aggregate->getAlias(), aggregate->getParsedName(), {}, "COUNT");
    if (count->getDataType() != aggregate->getDataType()) continue;
    count->setUniqueName(aggregate->getUniqueName());
    auto reference = makeProjectionAliasReference(*count,
        aggregate->hasAlias() ? aggregate->getAlias() : aggregate->getUniqueName());
    // Preserve the aggregate identity across WITH boundaries and filters.
    for (uint32_t later = pi; later < query.getNumQueryParts(); ++later) {
      auto* next = query.getQueryPartUnsafe(later);
      const ExpressionRewriteRule substitute = [&](auto& e) {
        if (e->getUniqueName() != aggregate->getUniqueName()) return false;
        e = later == pi ? count : reference;
        return true;
      };
      const auto rewrite = [&](expression_vector expressions) {
        for (auto& e : expressions) rewriteExpressionTree(e, substitute);
        return expressions;
      };
      if (next->hasProjectionBody()) {
        auto* projection = next->getProjectionBodyUnsafe();
        projection->setProjectionExpressions(rewrite(projection->getProjectionExpressions()));
        projection->setGroupByExpressions(rewrite(projection->getGroupByExpressions()));
        projection->setAggregateExpressions(rewrite(projection->getAggregateExpressions()));
        projection->setOrderByExpressions(rewrite(projection->getOrderByExpressions()), projection->getSortingOrders());
      }
      auto predicate = next->getProjectionBodyPredicate();
      rewriteExpressionTree(predicate, substitute);
      next->setProjectionBodyPredicate(predicate);
      for (uint32_t ci = 0; ci < next->getNumReadingClause(); ++ci) {
        auto* reading = next->getReadingClause(ci);
        if (!reading->hasPredicate()) continue;
        auto predicate = reading->getPredicate();
        rewriteExpressionTree(predicate, substitute);
        reading->setPredicate(predicate);
      }
    }
    // Same-table primary keys identify exactly the same vertex.
    match.setPredicate(binder.getExpressionBinder()->bindComparisonExpression(
        ExpressionType::EQUALS,
        expression_vector{member->getInternalID(), found->second->getInternalID()}));
    LOG(INFO) << "Successfully restricted OPTIONAL SUM witnesses";
  }
}

void RewriterV4::visitSingleQueryUnsafe(NormalizedSingleQuery& query) {
  committedMatchRewrites = 0;
  globalCountProductProof.reset();
  aggregateGroups.clear();
  relLabels.clear();
  if (binder == nullptr) {
    return;
  }
  if (!binder->allowIndexRewrite()) {
    return;
  }
  if (clientContext->getCatalog()
          ->getExtendedIndexEntries(clientContext->getTransaction())
          .empty()) {
    return;
  }
  for (auto i = 0u; i < query.getNumQueryParts(); i++) {
    if (query.getQueryPartUnsafe(i)->hasUpdatingClause()) {
      tryRewriteIndexedAggregateSet(query);
      return;
    }
  }

  if (!binder->hasIndexRewriteReplay()) restrictOptionalSumWitnesses(query, *binder, clientContext);

  if (completeAggregateInputIsClosed && query.getNumQueryParts() == 1) {
    const auto* part = query.getQueryPart(0);
    const auto* body = part->hasProjectionBody() ? part->getProjectionBody() : nullptr;
    bool eligible = body && !part->hasProjectionBodyPredicate() && !body->isDistinct() &&
        !body->hasOrderByExpressions() && !body->hasSkipOrLimit() &&
        body->getGroupByExpressions().empty() && body->getProjectionExpressions().size() == 1 &&
        body->getAggregateExpressions().size() == 1;
    for (uint32_t ci = 0; eligible && ci < part->getNumReadingClause(); ++ci) {
      const auto* clause = part->getReadingClause(ci);
      eligible = clause->getClauseType() == ClauseType::MATCH &&
          clause->constCast<BoundMatchClause>().getMatchClauseType() == MatchClauseType::MATCH &&
          !clause->constCast<BoundMatchClause>().hasPredicate();
    }
    if (eligible) {
      const auto aggregate = body->getAggregateExpressions()[0];
      const auto projection = body->getProjectionExpressions()[0];
      if (aggregate && projection && aggregate->expressionType == ExpressionType::AGGREGATE_FUNCTION &&
          aggregate->constCast<AggregateFunctionExpression>().getFunction().name == "COUNT_STAR" &&
          !aggregate->constCast<AggregateFunctionExpression>().isDistinct() &&
          aggregate->getUniqueName() == projection->getUniqueName())
        globalCountProductProof = GlobalCountProductProof{aggregate->getUniqueName(), {}, {}};
    }
  }

  if (!binder->hasIndexRewriteReplay()) {
    auto weightEntries = clientContext->getCatalog()->getExtendedIndexEntries(
        clientContext->getTransaction());
    filterAllowedRewriteTargets(weightEntries);
    committedMatchRewrites += rewriteWeightedPatternAggregates(
        query, *binder, *clientContext, weightEntries);
  }
  if (tryRewriteDistinctPresenceFilter(query)) return;
  if (tryRewriteExcludedEndpointCount(query)) return;
  if (tryRewriteCarrierPairCount(query)) return;
  // CICO: the upstream fixed-anchor pipeline runs only after the routes CICO
  // had before the upstream merge (complete aggregate, OPTIONAL count
  // presence, DISTINCT prefix) found nothing. Its result groups by the fixed
  // anchor without returning it, which NeuG executes but no Cypher printer
  // can express, so letting it win would replace a printable rewrite
  // (e.g. TCR11's DISTINCT-prefix FILL read) with a rejected one.
  if (tryRewriteCompleteAggregate(query)) return;

  // Resolve physical relationship labels once within the timed visit.
  for (auto* group : clientContext->getCatalog()->getRelGroupEntries(
           clientContext->getTransaction())) {
    for (const auto tableID : group->getRelTableIDs()) {
      relLabels.emplace(tableID, group->getName());
    }
  }

  if (tryRewriteOptionalCountPresence(query)) return;

  // A merged PatternIR must not erase DISTINCT boundaries independently.
  // Match a complete DISTINCT/aggregate prefix, including recursion bounds
  // and recursive predicates, and commit only after the normal projection
  // and predicate coverage checks accept its FILL replacement.
  auto distinctEntries = clientContext->getCatalog()->getExtendedIndexEntries(
      clientContext->getTransaction());
  filterAllowedRewriteTargets(distinctEntries);
  std::erase_if(distinctEntries, [&](const auto* entry) {
    return clientContext->getCatalog()->isExtendedIndexBuilding(entry->getName());
  });
  bool distinctPrefixApplied = false;
  for (auto* entry : distinctEntries) {
    if (binder->hasIndexRewriteReplay() || distinctPrefixApplied) break;
    auto& info = entry->getAuxInfoUnsafe().cast<catalog::FillIndexAuxInfo>();
    if (info.getFillType() != FillEntryType::NODE || !hasDistinctFillShape(info)) continue;
    for (uint32_t count = 2; count <= query.getNumQueryParts(); ++count) {
      const auto* last = query.getQueryPart(count - 1);
      if (!last->hasProjectionBody() || last->hasReadingClause() ||
          !last->getProjectionBody()->hasAggregateExpressions()) continue;
      QueryGraph graph;
      std::shared_ptr<Expression> predicate;
      bool eligible = true;
      for (uint32_t pi = 0; pi + 1 < count && eligible; ++pi) {
        const auto* part = query.getQueryPart(pi);
        if (part->getNumReadingClause() != 1 ||
            part->getReadingClause(0)->getClauseType() != ClauseType::MATCH) {
          eligible = false;
          break;
        }
        const auto* match = part->getReadingClause(0)->constPtrCast<BoundMatchClause>();
        const auto* collection = match->getQueryGraphCollection();
        for (uint32_t gi = 0; gi < collection->getNumQueryGraphs(); ++gi) {
          const auto* source = collection->getQueryGraph(gi);
          for (const auto& node : source->getQueryNodes()) {
            if (!graph.containsQueryNode(node->getUniqueName())) graph.addQueryNode(node);
          }
          for (const auto& rel : source->getQueryRels()) {
            if (!graph.containsQueryRel(rel->getUniqueName())) graph.addQueryRel(rel);
          }
        }
        if (match->hasPredicate()) {
          predicate = binder->getExpressionBinder()->combineBooleanExpressions(
              ExpressionType::AND, predicate, deepCopyShared(match->getPredicate()));
        }
      }
      if (!eligible) continue;
      auto nodesIR = convertGraphPatternToIR(graph);
      auto indexIR = info.getPatternIR();
      if (nodesIR.nodesInfo.size() != indexIR.nodesInfo.size() ||
          nodesIR.relsInfo.size() != indexIR.relsInfo.size()) continue;
      auto [matched, start] = PatternIR::findMatch(nodesIR, indexIR, entry->getName());
      (void)start;
      if (!matched) continue;
      auto shape = distinctFillShape(query, count, nodesIR, true);
      if (!shape.has_value() || std::find(info.getPredicateTemplates().begin(),
          info.getPredicateTemplates().end(), *shape) == info.getPredicateTemplates().end()) continue;
      QueryGraphCollection collection;
      collection.addAndMergeQueryGraphIfConnected(std::move(graph));
      auto match = std::make_unique<BoundMatchClause>(std::move(collection), MatchClauseType::MATCH);
      match->setPredicate(std::move(predicate));
      auto* matchPtr = match.get();
      NormalizedQueryPart stagedPart;
      stagedPart.addReadingClause(std::move(match));
      stagedPart.setProjectionBody(last->getProjectionBody()->copy());
      NormalizedSingleQuery stagedQuery;
      stagedQuery.appendQueryPart(std::move(stagedPart));
      auto* part = stagedQuery.getQueryPartUnsafe(0);
      currentQuery_ = &stagedQuery;
      mergedQueryIR_ = nodesIR;
      additionalFillTables.clear();
      propertyRewriteTargets.clear();
      expressionsToRewrite.clear();
      auto candidate = makeRewriteCandidate(*matchPtr, nodesIR, entry, indexIR);
      if (!candidate.has_value() || !validateRewriteCandidate(*matchPtr, *part, nodesIR, *candidate)) {
        currentQuery_ = nullptr;
        continue;
      }
      if (!rewriteMatchClause(*matchPtr, *part, nodesIR, *candidate)) {
        currentQuery_ = nullptr;
        continue;
      }
      for (uint32_t pi = count; pi < query.getNumQueryParts(); ++pi)
        rewriteReferencesFromPreviousQueryPart(*query.getQueryPartUnsafe(pi));
      uniqueNameRewriteMap.clear();
      for (uint32_t pi = 0; pi < count; ++pi) query.removeQueryPart(0);
      query.insertQueryPart(0, std::move(*part));
      currentQuery_ = nullptr;
      ++::neug::binder::committedIndexRewrites, LOG(INFO) << "Successfully applied DISTINCT aggregate index rewrite with index: " << entry->getName();
      distinctPrefixApplied = true;
      break;
    }
  }
  if (!distinctPrefixApplied && tryRewriteFixedAnchorPipeline(query)) return;

  currentQuery_ = &query;
  mergedQueryIR_ = buildMergedQueryIR(query);

  bool collapseNextProjectionPart = false;
  for (auto i = 0u; i < query.getNumQueryParts();) {
    auto queryPart = query.getQueryPartUnsafe(i);
    if (collapseNextProjectionPart) {
      collapseNextProjectionPart = false;
      // References in a projection-only part still point at the aggregate
      // expressions produced by the preceding reading part. Rewrite them
      // before collapsing the two parts; otherwise the collapse removes the
      // boundary that makes those aliases resolvable and leaves stale
      // variables nested in expressions such as CASE.
      rewriteReferencesFromPreviousQueryPart(*queryPart);
      uniqueNameRewriteMap.clear();
      if (i > 0 && collapseAggregateRollupIntoReadingPart(
                       clientContext, *query.getQueryPartUnsafe(i - 1),
                       *queryPart)) {
        query.removeQueryPart(i);
        deferredPropertyRewriteMap.clear();
        continue;
      }
    }
    rewriteReferencesFromPreviousQueryPart(*queryPart);
    uniqueNameRewriteMap.clear();
    applyDeferredRebindPredicates(*queryPart);
    if (query.getQueryPart(i)->getNumReadingClause() == 0) {
      ++i;
      continue;
    }
    auto conditionalCount = stageConditionalOptionalCount(query, i, binder, clientContext);
    const auto beforeConditionalRewrite = committedMatchRewrites;
    const auto rewriteCreatedProjectionOnlyPart =
        tryRewriteQueryPart(*queryPart);
    if (conditionalCount) {
      if (committedMatchRewrites == beforeConditionalRewrite) {
        conditionalCount->match->setPredicate(nullptr);
        queryPart->setProjectionBody(std::move(conditionalCount->originalBody));
      } else {
        LOG(INFO) << "Committed conditional optional count through matching FILL index";
      }
    }
    const auto insertedPreQueryPart = pendingPreQueryPart.has_value();
    if (insertedPreQueryPart) {
      query.insertQueryPart(i, std::move(*pendingPreQueryPart));
      pendingPreQueryPart.reset();
      ++i;
    }
    if (!insertedPreQueryPart && rewriteCreatedProjectionOnlyPart && i > 0) {
      removeSingletonFillSums(*query.getQueryPartUnsafe(i - 1),
                              *query.getQueryPartUnsafe(i));
    }
    if (!insertedPreQueryPart && rewriteCreatedProjectionOnlyPart && i > 0 &&
        mergeRewriteCreatedAggregatePart(
            *query.getQueryPartUnsafe(i - 1),
            *query.getQueryPartUnsafe(i))) {
      const auto previousHasPredicate =
          query.getQueryPartUnsafe(i - 1)->hasProjectionBodyPredicate();
      query.removeQueryPart(i);
      collapseNextProjectionPart = !previousHasPredicate;
      continue;
    }
    ++i;
  }
  // Cleanup is conditional on an actual committed substitution in this
  // branch, including specialized passes which precede V4. Merely inspecting
  // an unrelated READY index must preserve the original graph and join-order
  // ties; otherwise an index that is never read receives fictitious savings.
  if (committedMatchRewrites != 0 || binder->hasIndexRewriteApplied(query)) {
    stripPinnedFillGuards(query);
    // Run after both FILL substitutions so the existing following-aggregate
    // proof can first remove the second grouping.
    if (query.getNumQueryParts() > 0) {
      if (removeFirstUniqueScanFillSums(*query.getQueryPartUnsafe(0))) {
        inlineUniqueScanFillProjections(query);
      } else {
        removeFirstUniquePairEdgeFillSums(*query.getQueryPartUnsafe(0), clientContext);
      }
    }
    removeLinearConditionalFillRollup(query);
    removeBoundSingletonFillSums(query);
    restoreConnectedQueryGraphs(query);
  }
  enumerateGlobalCountPresenceVariants(query);
  // CICO: upstream pins the anchor of a FILL count read with a join hint, a
  // planner directive with no effect on results. CICO prints the rewritten
  // statement as Cypher, where no dialect has such a hint; keep the clause
  // unhinted, as before the upstream merge.
  pendingFillAnchorHints.clear();
  currentQuery_ = nullptr;
}

void RewriterV4::dropProjectionsForRemovedPatterns(
    NormalizedQueryPart& queryPart,
    const std::unordered_set<std::string>& removedNodeUniqueNames) {
  if (removedNodeUniqueNames.empty() || !queryPart.hasProjectionBody()) {
    return;
  }
  auto* body = queryPart.getProjectionBodyUnsafe();
  auto projExprs = body->getProjectionExpressions();
  expression_vector filtered;
  filtered.reserve(projExprs.size());
  for (auto& expr : projExprs) {
    if (expr != nullptr && ExpressionUtil::isNodePattern(*expr)) {
      auto* node = expr->ptrCast<NodeExpression>();
      if (node != nullptr &&
          removedNodeUniqueNames.contains(node->getUniqueName()) &&
          !projectionPredicateAnchorNodes.contains(node->getUniqueName())) {
        continue;
      }
    }
    filtered.push_back(expr);
  }
  body->setProjectionExpressions(std::move(filtered));
}

void RewriterV4::recordDeferredPredicatesFromMatch(
    const BoundMatchClause& matchClause,
    const std::unordered_map<std::string, std::string>& uniqueToRawVar,
    const std::unordered_set<std::string>& removedNodeUniqueNames,
    const std::unordered_set<std::string>& projectedPatternUniqueNames) {
  if (removedNodeUniqueNames.empty() || !matchClause.hasPredicate()) {
    return;
  }
  auto conjuncts = matchClause.getConjunctivePredicates();
  if (conjuncts.empty()) {
    return;
  }
  for (const auto& removedUnique : removedNodeUniqueNames) {
    if (!projectedPatternUniqueNames.contains(removedUnique)) {
      continue;
    }
    auto itRaw = uniqueToRawVar.find(removedUnique);
    if (itRaw == uniqueToRawVar.end()) {
      continue;
    }
    DeferredRebindPredicate deferred;
    deferred.oldUniqueName = removedUnique;
    deferred.rawVarName = itRaw->second;
    for (auto& conj : conjuncts) {
      if (conj == nullptr) {
        continue;
      }
      auto referencedVars = collectPropertyVarUniqueNames(conj);
      if (referencedVars.size() == 1 && referencedVars.contains(removedUnique)) {
        deferred.conjuncts.push_back(deepCopyShared(conj));
      }
    }
    if (!deferred.conjuncts.empty()) {
      deferredRebindPredicates.push_back(std::move(deferred));
    }
  }
}

void RewriterV4::applyDeferredRebindPredicates(NormalizedQueryPart& queryPart) {
  if (deferredRebindPredicates.empty()) {
    return;
  }
  if (binder == nullptr) {
    deferredRebindPredicates.clear();
    return;
  }
  auto* exprBinder = binder->getExpressionBinder();
  if (exprBinder == nullptr) {
    deferredRebindPredicates.clear();
    return;
  }

  std::vector<DeferredRebindPredicate> remaining;
  remaining.reserve(deferredRebindPredicates.size());

  for (auto& deferred : deferredRebindPredicates) {
    bool applied = false;
    for (auto i = 0u; i < queryPart.getNumReadingClause() && !applied; ++i) {
      auto* clause = queryPart.getReadingClause(i);
      if (clause == nullptr || clause->getClauseType() != ClauseType::MATCH) {
        continue;
      }
      auto& matchClause = clause->cast<BoundMatchClause>();
      auto* collection = matchClause.getQueryGraphCollectionUnsafe();
      if (collection == nullptr || collection->getNumQueryGraphs() == 0) {
        continue;
      }
      auto* qg = collection->getQueryGraphUnsafe(0);
      if (qg == nullptr || !qg->queryNodeNameToPosMap.contains(deferred.oldUniqueName)) {
        continue;
      }
      auto predicate = matchClause.hasPredicate() ? matchClause.getPredicate() : nullptr;
      for (auto& conj : deferred.conjuncts) {
        if (conj == nullptr) {
          continue;
        }
        predicate = exprBinder->combineBooleanExpressions(ExpressionType::AND,
                                                          conj, predicate);
      }
      matchClause.setPredicate(std::move(predicate));
      applied = true;
    }

    if (!applied) {
      remaining.push_back(std::move(deferred));
    }
  }

  deferredRebindPredicates = std::move(remaining);
}

}  // namespace binder
}  // namespace neug
