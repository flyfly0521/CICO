#include "neug/compiler/binder/rewriter/endpoint_projection_contract.h"

#include <algorithm>
#include <exception>
#include <set>
#include <vector>

#include "glog/logging.h"

#include "neug/compiler/binder/binder.h"
#include "neug/compiler/binder/expression/index_predicate_key.h"
#include "neug/compiler/binder/expression/scalar_function_expression.h"
#include "neug/compiler/binder/expression/node_expression.h"
#include "neug/compiler/binder/expression/property_expression.h"
#include "neug/compiler/binder/query/bound_regular_query.h"
#include "neug/compiler/binder/query/reading_clause/bound_match_clause.h"
#include "neug/compiler/catalog/catalog_entry/fill_index_aux_info.h"
#include "neug/compiler/catalog/catalog_entry/rel_table_catalog_entry.h"
#include "neug/compiler/common/constants.h"
#include "neug/compiler/main/client_context.h"
#include "neug/compiler/main/metadata_registry.h"
#include "neug/compiler/parser/parser.h"

namespace neug::binder {
namespace {
using namespace common;
using namespace catalog;

IndexPredicateBindings bindingsFor(const PatternIR& matched, const PatternIR& query) {
  IndexPredicateBindings bindings;
  for (size_t i = 0; i < matched.nodesInfo.size(); ++i) {
    const auto position = matched.nodesInfo[i].matchedIdx;
    if (position < query.nodesInfo.size())
      bindings.emplace(query.nodesInfo[position].uniqName, "node:" + std::to_string(i));
  }
  for (size_t i = 0; i < matched.relsInfo.size(); ++i) {
    const auto position = matched.relsInfo[i].matchedIdx;
    if (position < query.relsInfo.size())
      bindings.emplace(query.relsInfo[position].uniqName, "rel:" + std::to_string(i));
  }
  return bindings;
}

// Deliberately exclude parameters, volatile functions and correlated subqueries.
bool fixedPredicate(const Expression& expression) {
  const auto type = expression.expressionType;
  if (type == ExpressionType::PROPERTY || type == ExpressionType::LITERAL) return true;
  // Timestamp literals remain scalar constructor nodes after binding. They
  // are fixed inputs, unlike functions of a property or a runtime parameter.
  if (type == ExpressionType::FUNCTION) {
    const auto& function = expression.constCast<ScalarFunctionExpression>().getFunction();
    return function.name == "TIMESTAMP" && expression.getNumChildren() == 1 &&
        expression.getChild(0)->expressionType == ExpressionType::LITERAL &&
        expression.getChild(0)->getDataType().getLogicalTypeID() == LogicalTypeID::STRING;
  }
  if (!ExpressionTypeUtil::isBoolean(type) && !ExpressionTypeUtil::isComparison(type) &&
      !ExpressionTypeUtil::isNullOperator(type)) return false;
  for (uint32_t i = 0; i < expression.getNumChildren(); ++i)
    if (!fixedPredicate(*expression.getChild(i))) return false;
  return true;
}
}  // namespace

bool projectionRowPredicatesCovered(const catalog::FillIndexAuxInfo& info,
                                   const common::PatternIR& matched,
                                   const common::PatternIR& query,
                                   const BoundMatchClause& match) {
  if (match.getMatchClauseType() != common::MatchClauseType::MATCH) return false;
  const auto bindings = bindingsFor(matched, query);
  std::multiset<std::string> actual;
  for (const auto& predicate : match.getConjunctivePredicates()) {
    const auto key = makeIndexPredicateKey(*predicate, bindings);
    if (key) actual.insert(*key);
  }
  for (const auto& expected : info.getPredicateTemplates()) {
    const auto found = actual.find(expected);
    if (found == actual.end()) return false;
    actual.erase(found);
  }
  return true;
}

bool provesProjectionRowSource(const catalog::FillIndexAuxInfo& info,
                              main::ClientContext& context) {
  using namespace common;
  using namespace catalog;
  // BI location carriers are native, endpoint-only bags of fixed-hop paths.
  // Keep the source proof deliberately narrower than general row projections.
  if (info.getFillType() != FillEntryType::REL || !info.usesWorkloadCompatibility() ||
      !info.getTargetColumns().empty() || !info.getIndexColumnInfos().empty() ||
      info.isStagedPipeline() || info.isFillUndirectedRel() ||
      !info.getTableUniqName().empty() || info.getSourceQuery().empty() ||
      info.getSrcNodeUniqueName().empty() || info.getDstNodeUniqueName().empty() ||
      info.getSrcNodeUniqueName() == info.getDstNodeUniqueName()) return false;
  main::ScopedMetadata metadataScope(context.getMetadataManager());
  const auto* carrier = resolveFillTargetTable(info, context);
  if (!carrier || carrier->getType() != CatalogEntryType::REL_TABLE_ENTRY) return false;
  try {
    const auto parsed = parser::Parser::parseQuery(info.getSourceQuery());
    if (parsed.size() != 1 || parsed[0]->getStatementType() != StatementType::QUERY) return false;
    Binder binder(&context);
    binder.setAllowIndexRewrite(false);
    const auto bound = binder.bind(*parsed[0]);
    const auto& regular = bound->constCast<BoundRegularQuery>();
    if (regular.getNumSingleQueries() != 1 || !regular.getPreQueryPart().empty() ||
        !regular.getPreQueryExprs().empty() || regular.getPostSingleQuery()) return false;
    const auto* single = regular.getSingleQuery(0);
    if (single->getNumQueryParts() != 1) return false;
    const auto* part = single->getQueryPart(0);
    if (part->hasUpdatingClause() || !part->hasProjectionBody() ||
        part->hasProjectionBodyPredicate() || part->getNumReadingClause() != 1) return false;
    std::vector<PatternIR> patterns;
    expression_vector predicates;
    for (uint32_t ci = 0; ci < part->getNumReadingClause(); ++ci) {
      const auto* clause = part->getReadingClause(ci);
      if (clause->getClauseType() != ClauseType::MATCH) return false;
      const auto& match = clause->constCast<BoundMatchClause>();
      if (match.getMatchClauseType() != MatchClauseType::MATCH || match.hasHint()) return false;
      const auto* graphs = match.getQueryGraphCollection();
      for (uint32_t gi = 0; gi < graphs->getNumQueryGraphs(); ++gi)
        patterns.push_back(convertGraphPatternToIR(*graphs->getQueryGraph(gi)));
      const auto terms = match.getConjunctivePredicates();
      predicates.insert(predicates.end(), terms.begin(), terms.end());
    }
    if (patterns.empty()) return false;
    const auto* body = part->getProjectionBody();
    if (body->isDistinct() || body->hasAggregateExpressions() ||
        body->hasOrderByExpressions() || body->hasSkipOrLimit()) return false;
    const auto values = body->getProjectionExpressions();
    if (values.size() != 2 || patterns.size() != 1) return false;
    auto source = patterns.front();
    auto definition = info.getPatternIR();
    if (source.nodesInfo.size() != definition.nodesInfo.size() ||
        source.relsInfo.size() != definition.relsInfo.size()) return false;
    if (source.relsInfo.empty() || patterns.size() != 1) return false;
    for (const auto& rel : source.relsInfo)
      if (rel.relType != QueryRelType::NON_RECURSIVE ||
          std::find(rel.relLabels.begin(), rel.relLabels.end(), carrier->getTableID()) !=
              rel.relLabels.end()) return false;
    for (const auto& predicate : predicates)
      if (!fixedPredicate(*predicate)) return false;
    for (const auto& value : values)
      if (value->expressionType != ExpressionType::PROPERTY) return false;
    const auto accept = [&] {
      const auto bindings = bindingsFor(definition, source);
      for (size_t i = 0; i < definition.nodesInfo.size(); ++i) {
        const auto& node = definition.nodesInfo[i];
        if (node.matchedIdx >= source.nodesInfo.size() ||
            node.nodeLabels != source.nodesInfo[node.matchedIdx].nodeLabels) return false;
      }
      for (const auto& rel : definition.relsInfo)
        if (rel.matchedIdx >= source.relsInfo.size() ||
            rel.edgeType != source.relsInfo[rel.matchedIdx].edgeType ||
            rel.relLabels != source.relsInfo[rel.matchedIdx].relLabels) return false;
      for (size_t i = 0; i < 2; ++i) {
        const auto& key = values[i]->constCast<PropertyExpression>();
        const auto table = i == 0 ? info.getSrcTableId() : info.getDstTableId();
        const auto& name = i == 0 ? info.getSrcNodeUniqueName() : info.getDstNodeUniqueName();
        const auto pos = definition.nodeUniqNameToPos.find(name);
        if (!key.isSingleLabel() || !key.isPrimaryKey(table) ||
            pos == definition.nodeUniqNameToPos.end()) return false;
        const auto& node = definition.nodesInfo[pos->second];
        if (node.nodeLabels != std::vector<oid_t>{table} ||
            source.nodesInfo[node.matchedIdx].uniqName != key.getVariableName()) return false;
      }
      std::multiset<std::string> actual;
      for (const auto& predicate : predicates) {
        const auto key = makeIndexPredicateKey(*predicate, bindings);
        if (!key) return false;
        actual.insert(*key);
      }
      return actual == std::multiset<std::string>(info.getPredicateTemplates().begin(),
                                                 info.getPredicateTemplates().end());
    };
    const auto [matched, ignored] = PatternIR::findMatch(source, definition,
        "projection-row-source", accept);
    (void)ignored;
    return matched;
  } catch (const std::exception& error) {
    VLOG(2) << "FILL projection-row source declined while rebinding "
            << info.getTableName() << ": " << error.what();
    return false;
  }
}
}  // namespace neug::binder
