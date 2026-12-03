#include "neug/compiler/binder/rewriter/rewrite_events.h"
#include "neug/compiler/binder/rewriter/bound_rewrite_trace.h"
#include "neug/compiler/binder/rewriter/windowed_pattern_index_rewriter.h"

#include <algorithm>
#include <limits>
#include <map>
#include <set>
#include <unordered_map>
#include "glog/logging.h"
#include "neug/compiler/binder/binder.h"
#include "neug/compiler/binder/expression/aggregate_function_expression.h"
#include "neug/compiler/binder/expression/case_expression.h"
#include "neug/compiler/binder/expression/index_predicate_key.h"
#include "neug/compiler/binder/expression/literal_expression.h"
#include "neug/compiler/binder/expression/property_expression.h"
#include "neug/compiler/binder/expression/scalar_function_expression.h"
#include "neug/compiler/binder/query/bound_regular_query.h"
#include "neug/compiler/binder/query/reading_clause/bound_match_clause.h"
#include "neug/compiler/binder/rewriter/fill_predicate_signature.h"
#include "neug/compiler/catalog/catalog.h"
#include "neug/compiler/catalog/catalog_entry/fill_index_aux_info.h"
#include "neug/compiler/catalog/catalog_entry/index_catalog_entry.h"
#include "neug/compiler/catalog/catalog_entry/node_table_catalog_entry.h"
#include "neug/compiler/catalog/catalog_entry/rel_table_catalog_entry.h"
#include "neug/compiler/catalog/catalog_entry/rel_group_catalog_entry.h"
#include "neug/compiler/main/client_context.h"
#include "neug/compiler/parser/parser.h"
#include "neug/compiler/function/pattern/pattern_agg_function.h"
#include "neug/execution/expression/exprs/pattern_agg_expr.h"

namespace neug::binder {
namespace {
using namespace common;
using namespace catalog;
using execution::PatternAggSpec;
using execution::PatternAggHop;
using execution::PatternHopDirection;
using Expr = std::shared_ptr<Expression>;

std::string identifier(const std::string& value) {
  std::string result = "`";
  for (char c : value) { result += c; if (c == '`') result += c; }
  return result + "`";
}
std::string stringLiteral(const std::string& value) {
  std::string result = "'";
  for (char c : value) { if (c == '\\' || c == '\'') result += '\\'; result += c; }
  return result + "'";
}
std::optional<std::string> timestampLiteral(const Expr& value) {
  if (!value || value->getDataType().getLogicalTypeID() != LogicalTypeID::TIMESTAMP) return {};
  if (value->expressionType == ExpressionType::LITERAL) {
    const auto& literal = value->constCast<LiteralExpression>();
    if (literal.isNull()) return {};
    return "TIMESTAMP(" + stringLiteral(literal.getValue().toString()) + ")";
  }
  if (value->expressionType != ExpressionType::FUNCTION || value->getNumChildren() != 1 ||
      value->constCast<ScalarFunctionExpression>().getFunction().name != "TIMESTAMP" ||
      value->getChild(0)->expressionType != ExpressionType::LITERAL ||
      value->getChild(0)->getDataType().getLogicalTypeID() != LogicalTypeID::STRING) return {};
  const auto& literal = value->getChild(0)->constCast<LiteralExpression>();
  if (literal.isNull()) return {};
  return "TIMESTAMP(" + stringLiteral(literal.getValue().getValue<std::string>()) + ")";
}
std::string labels(const std::vector<std::string>& names, const char* separator) {
  std::string result;
  for (const auto& name : names) { if (!result.empty()) result += separator; result += identifier(name); }
  return result;
}
std::optional<std::string> hop(const PatternAggHop& edge, const std::string& destination,
                               const std::string& bounds = "") {
  if (edge.edge_labels.empty() || !edge.edge_constraints.empty() || !edge.vertex_constraints.empty()) return {};
  const auto relationship = "[:" + labels(edge.edge_labels, "|") + bounds + "]";
  const auto node = "(" + destination + (edge.vertex_labels.empty() ? "" : ":" + labels(edge.vertex_labels, ":")) + ")";
  if (edge.direction == PatternHopDirection::kOut) return "-" + relationship + "->" + node;
  if (edge.direction == PatternHopDirection::kIn) return "<-" + relationship + "-" + node;
  return "-" + relationship + "-" + node;
}

// Rebind a canonical source assembled from the validated online pattern spec.
// This is only a proof object; it is never substituted as an executed query.
std::optional<std::string> expectedSource(const PatternAggSpec& spec,
    const RelExpression& edge, main::ClientContext& context,
    const std::string& start, const std::string& end) {
  if (!spec.branch || !spec.label_sum || spec.kind != execution::PatternAggKind::kSum ||
      spec.hops.size() != 3 || spec.label_conditions.size() != 2 ||
      spec.label_then != 1.0 || spec.label_else != 0.5 || !spec.start_at_source ||
      edge.getSrcNode()->getNumEntries() != 1 || edge.getDstNode()->getNumEntries() != 1 ||
      edge.getTableIDs().size() != 1) return {};
  std::string carrier;
  for (const auto* group : context.getCatalog()->getRelGroupEntries(context.getTransaction()))
    for (const auto id : group->getRelTableIDs()) if (id == edge.getTableIDs()[0]) carrier = group->getName();
  if (carrier.empty()) {
    // Single-endpoint-pair CREATE REL TABLE entries need not belong to a
    // RelGroup. Resolve their actual public catalog name and verify rebinding
    // still selects exactly this physical carrier, as for grouped labels.
    const auto* table = edge.getEntries()[0];
    if (table->getType() != CatalogEntryType::REL_TABLE_ENTRY ||
        !context.getCatalog()->containsTable(context.getTransaction(), table->getName())) return {};
    Binder lookup(&context);
    const auto rebound = lookup.bindRelTableEntries({table->getName()});
    if (rebound.size() != 1 || rebound[0]->getTableID() != edge.getTableIDs()[0]) return {};
    carrier = table->getName();
  }
  const auto* source = edge.getSrcNode()->getEntries()[0];
  const auto* target = edge.getDstNode()->getEntries()[0];
  const auto sourceKey = source->constCast<NodeTableCatalogEntry>().getPrimaryKeyName();
  const auto targetKey = target->constCast<NodeTableCatalogEntry>().getPrimaryKeyName();
  const std::string a = "__window_src", b = "__window_dst";
  std::map<std::string, std::string> variables;
  std::vector<std::string> intermediates;
  std::string path = "(" + a + ")";
  for (size_t i = 0; i < spec.hops.size(); ++i) {
    const auto name = i + 1 == spec.hops.size() ? b : "__window_mid" + std::to_string(i);
    if (i + 1 != spec.hops.size()) {
      if (spec.hops[i].vertex_name.empty() || !variables.emplace(spec.hops[i].vertex_name, name).second) return {};
      intermediates.push_back(name);
    }
    const auto step = hop(spec.hops[i], name);
    if (!step) return {};
    path += *step;
  }
  const auto& branch = *spec.branch;
  if (!variables.contains(branch.anchor_var) || branch.window_property.empty()) return {};
  const auto recursive = hop(branch.recursive_hop, "__window_root",
      "*" + std::to_string(branch.hop_lower) + ".." + std::to_string(branch.hop_upper));
  const auto tail = hop(branch.tail_hop, "__window_forum");
  if (!recursive || !tail) return {};
  std::string condition;
  std::set<std::string> conditionNodes;
  for (const auto& [name, label] : spec.label_conditions) {
    if (!variables.contains(name) || !conditionNodes.insert(name).second) return {};
    if (!condition.empty()) condition += " OR ";
    condition += "label(" + variables.at(name) + ") = " + stringLiteral(label);
  }
  std::string query = "MATCH (" + a + ":" + identifier(source->getName()) + ")-[:" + identifier(carrier) + "]->(" +
      b + ":" + identifier(target->getName()) + ") WITH " + a + "," + b + " MATCH " + path + " WITH " + a + "," + b;
  for (const auto& name : intermediates) query += "," + name;
  query += " MATCH (" + variables.at(branch.anchor_var) + ")" + *recursive + *tail +
      " WHERE __window_forum." + identifier(branch.window_property) + " >= " + start +
      " AND __window_forum." + identifier(branch.window_property) + " <= " + end +
      " RETURN " + a + "." + identifier(sourceKey) + "," + b + "." + identifier(targetKey) +
      ",SUM(CASE WHEN " + condition + " THEN 1.0 ELSE 0.5 END)";
  return query;
}

std::unique_ptr<BoundRegularQuery> bindSource(const std::string& text, main::ClientContext& context) {
  // Parsing depends only on the text. Bind again for every proof so the
  // catalog and transaction visible to the current query are always checked.
  static thread_local std::unordered_map<std::string, std::shared_ptr<parser::Statement>> parsedSources;
  auto parsed = parsedSources.find(text);
  if (parsed == parsedSources.end()) {
    auto statements = parser::Parser::parseQuery(text);
    if (statements.size() != 1 || statements[0]->getStatementType() != StatementType::QUERY) return {};
    if (parsedSources.size() >= 64) parsedSources.clear();
    parsed = parsedSources.emplace(text, std::move(statements[0])).first;
  }
  Binder binder(&context); binder.setAllowIndexRewrite(false);
  auto bound = binder.bind(*parsed->second);
  auto result = std::unique_ptr<BoundRegularQuery>(static_cast<BoundRegularQuery*>(bound.release()));
  if (result->getNumSingleQueries() != 1 || !result->getPreQueryPart().empty() ||
      !result->getPreQueryExprs().empty() || result->getPostSingleQuery()) return {};
  return result;
}

// A positive source-equivalence proof may be reused only while every catalog
// input visible to its bind is unchanged. Catalog::getVersion() does not cover
// schema DDL, so capture the visible definitions instead of that counter.
std::string sourceProofSchema(main::ClientContext& context) {
  auto* catalog = context.getCatalog();
  const auto* transaction = context.getTransaction();
  std::string result = catalog->getCatalogDirectory();
  result += context.useInternalCatalogEntry() ? ":internal=1" : ":internal=0";
  const auto append = [&](const std::string& value) {
    result += ":" + std::to_string(value.size()) + ":" + value;
  };
  auto tables = catalog->getTableEntries(transaction);
  std::sort(tables.begin(), tables.end(), [](const auto* a, const auto* b) {
    return a->getName() < b->getName();
  });
  for (const auto* table : tables) {
    append(table->getName());
    result += ":" + std::to_string(table->getTimestamp()) + ":" +
        std::to_string(table->getTableID()) + ":" + std::to_string(static_cast<int>(table->getType()));
    if (table->getType() == CatalogEntryType::NODE_TABLE_ENTRY)
      append(table->constCast<NodeTableCatalogEntry>().getPrimaryKeyName());
    if (table->getType() == CatalogEntryType::REL_TABLE_ENTRY) {
      const auto& rel = table->constCast<RelTableCatalogEntry>();
      result += ":" + std::to_string(rel.getSrcTableID()) + ":" +
          std::to_string(rel.getDstTableID());
    }
    for (const auto& property : table->getProperties()) {
      append(property.getName());
      result += ":" + std::to_string(table->getPropertyID(property.getName())) +
          ":" + std::to_string(table->getColumnID(property.getName()));
      append(property.getType().toString());
    }
  }
  auto groups = catalog->getRelGroupEntries(transaction);
  std::sort(groups.begin(), groups.end(), [](const auto* a, const auto* b) {
    return a->getName() < b->getName();
  });
  for (const auto* group : groups) {
    append(group->getName());
    result += ":" + std::to_string(group->getTimestamp());
    for (const auto id : group->getRelTableIDs()) result += ":" + std::to_string(id);
  }
  auto functions = catalog->getFunctionEntries(transaction);
  std::sort(functions.begin(), functions.end(), [](const auto* a, const auto* b) {
    return a->getName() < b->getName();
  });
  for (const auto* function : functions) {
    append(function->getName());
    result += ":" + std::to_string(function->getTimestamp()) + ":" +
        std::to_string(function->getOID()) + ":" +
        std::to_string(static_cast<int>(function->getType()));
  }
  return result;
}

const BoundMatchClause* matchPart(const NormalizedSingleQuery& query, uint32_t i) {
  if (query.getNumQueryParts() != 3) return nullptr;
  const auto* part = query.getQueryPart(i);
  if (part->hasUpdatingClause() || part->hasProjectionBodyPredicate() ||
      !part->hasProjectionBody() || part->getNumReadingClause() != 1) return nullptr;
  const auto* body = part->getProjectionBody();
  if (body->isDistinct() || body->hasSkipOrLimit() || body->hasOrderByExpressions() ||
      body->hasAggregateExpressions() != (i == 2)) return nullptr;
  const auto* reading = part->getReadingClause(0);
  if (reading->getClauseType() != ClauseType::MATCH) return nullptr;
  const auto* match = reading->constPtrCast<BoundMatchClause>();
  if (match->hasHint() || match->getMatchClauseType() != MatchClauseType::MATCH ||
      match->getQueryGraphCollection()->getNumQueryGraphs() != 1) return nullptr;
  return match;
}

bool sameSource(const NormalizedSingleQuery& source, const NormalizedSingleQuery& expected) {
  std::vector<PatternIR> sourceParts, expectedParts;
  for (uint32_t i = 0; i < 3; ++i) {
    const auto* actual = matchPart(source, i);
    const auto* wanted = matchPart(expected, i);
    if (!actual || !wanted) return false;
    sourceParts.push_back(convertGraphPatternToIR(*actual->getQueryGraphCollection()->getQueryGraph(0)));
    expectedParts.push_back(convertGraphPatternToIR(*wanted->getQueryGraphCollection()->getQueryGraph(0)));
  }
  std::vector<std::vector<uint32_t>> remaps;
  auto actualIR = PatternIR::merge(sourceParts, remaps);
  auto wantedIR = PatternIR::merge(expectedParts, remaps);
  if (actualIR.nodesInfo.size() != wantedIR.nodesInfo.size() || actualIR.relsInfo.size() != wantedIR.relsInfo.size()) return false;
  const auto [matched, ignored] = PatternIR::findMatch(actualIR, wantedIR, "online-window-source", [&] {
    IndexPredicateBindings actualBindings, wantedBindings;
    for (const auto& node : wantedIR.nodesInfo) {
      if (node.matchedIdx >= actualIR.nodesInfo.size() || node.nodeLabels != actualIR.nodesInfo[node.matchedIdx].nodeLabels) return false;
      actualBindings.emplace(actualIR.nodesInfo[node.matchedIdx].uniqName, node.uniqName);
      wantedBindings.emplace(node.uniqName, node.uniqName);
    }
    for (const auto& edge : wantedIR.relsInfo) {
      if (edge.matchedIdx >= actualIR.relsInfo.size()) return false;
      const auto& actual = actualIR.relsInfo[edge.matchedIdx];
      if (edge.relType != actual.relType || edge.edgeType != actual.edgeType || edge.relLabels != actual.relLabels) return false;
      actualBindings.emplace(actual.uniqName, edge.uniqName); wantedBindings.emplace(edge.uniqName, edge.uniqName);
    }
    const auto expressionKey = [](const Expr& expression, const IndexPredicateBindings& bindings) -> std::optional<std::string> {
      if (!expression) return std::string{};
      if (expression->expressionType != ExpressionType::AGGREGATE_FUNCTION) return makeIndexPredicateKey(*expression, bindings);
      const auto& aggregate = expression->constCast<AggregateFunctionExpression>();
      if (aggregate.isDistinct() || aggregate.getNumChildren() != 1) return {};
      const auto key = makeIndexPredicateKey(*aggregate.getChild(0), bindings);
      if (!key) return {};
      return aggregate.getFunction().signatureToString() + "/" + *key;
    };
    for (uint32_t i = 0; i < 3; ++i) {
      const auto* actual = matchPart(source, i); const auto* wanted = matchPart(expected, i);
      const auto graphKeys = [](const BoundMatchClause& match, const IndexPredicateBindings& bindings) -> std::optional<std::multiset<std::string>> {
        std::multiset<std::string> result;
        for (const auto& node : match.getQueryGraphCollection()->getQueryNodes()) {
          const auto found = bindings.find(node->getUniqueName()); if (found == bindings.end()) return {};
          result.insert("n/" + found->second);
        }
        for (const auto& edge : match.getQueryGraphCollection()->getQueryRels()) {
          const auto found = bindings.find(edge->getUniqueName()); if (found == bindings.end()) return {};
          std::string recursive;
          if (edge->isRecursive()) { const auto signature = fillRecursiveSignature(*edge); if (!signature) return {}; recursive = *signature; }
          result.insert("r/" + found->second + "/" + recursive);
        }
        return result;
      };
      const auto ak = graphKeys(*actual, actualBindings), wk = graphKeys(*wanted, wantedBindings);
      if (!ak || !wk || ak != wk) return false;
      const auto ap = expressionKey(actual->getPredicate(), actualBindings), wp = expressionKey(wanted->getPredicate(), wantedBindings);
      if (!ap || !wp || ap != wp) return false;
      const auto* a = source.getQueryPart(i)->getProjectionBody(); const auto* w = expected.getQueryPart(i)->getProjectionBody();
      for (const auto& pair : {std::pair{a->getProjectionExpressions(), w->getProjectionExpressions()},
                              std::pair{a->getGroupByExpressions(), w->getGroupByExpressions()},
                              std::pair{a->getAggregateExpressions(), w->getAggregateExpressions()}}) {
        if (pair.first.size() != pair.second.size()) return false;
        for (size_t j = 0; j < pair.first.size(); ++j) {
          const auto x = expressionKey(pair.first[j], actualBindings), y = expressionKey(pair.second[j], wantedBindings);
          if (!x || !y || x != y) return false;
        }
      }
    }
    return true;
  });
  (void)ignored;
  return matched;
}
}  // namespace

std::optional<std::shared_ptr<Expression>> rewriteWindowedPatternAggregate(
    const Expr& expression, RelExpression& edge, Binder& binder, main::ClientContext& context,
    const std::vector<catalog::IndexCatalogEntry*>& entries) {
  if (expression->expressionType != ExpressionType::FUNCTION || expression->getNumChildren() != 4 ||
      expression->constCast<ScalarFunctionExpression>().getFunction().name != function::PatternAggFunction::name ||
      edge.getTableIDs().size() != 1 ||
      context.getClientConfig()->varLengthMaxDepth != std::numeric_limits<uint32_t>::max()) return {};
  for (size_t i = 0; i < 2; ++i)
    if (expression->getChild(i)->expressionType != ExpressionType::LITERAL ||
        expression->getChild(i)->getDataType().getLogicalTypeID() != LogicalTypeID::STRING ||
        expression->getChild(i)->constCast<LiteralExpression>().isNull()) return {};
  const auto start = timestampLiteral(expression->getChild(2)), end = timestampLiteral(expression->getChild(3));
  if (!start || !end) {
    VLOG(2) << "Online window bounds not concrete: " << expression->getChild(2)->toString()
            << "/" << expression->getChild(3)->toString();
    return {};
  } // Never prove a materialized window from parameter names alone.
  try {
    const auto spec = execution::parse_pattern_agg_spec(
        expression->getChild(0)->constCast<LiteralExpression>().getValue().getValue<std::string>(),
        expression->getChild(1)->constCast<LiteralExpression>().getValue().getValue<std::string>());
    const auto text = expectedSource(spec, edge, context, *start, *end);
    if (!text) {
      VLOG(2) << "Online window source shape declined: hops=" << spec.hops.size()
              << " labels=" << spec.label_conditions.size() << " sum=" << spec.label_sum
              << " branch=" << spec.branch.has_value() << " src=" << edge.getSrcNode()->getNumEntries()
              << " dst=" << edge.getDstNode()->getNumEntries();
      return {};
    }
    std::unique_ptr<BoundRegularQuery> expected;
    static thread_local std::unordered_map<std::string, std::string> provenSources;
    for (const auto* entry : entries) {
      const auto& info = entry->getAuxInfo().cast<FillIndexAuxInfo>();
      VLOG(2) << "Online window candidate " << entry->getName()
              << " recompute=" << info.requiresSourceRecompute() << " ready=" << info.isRewriteReady()
              << " compatibility=" << info.usesWorkloadCompatibility() << " undirected=" << info.isFillUndirectedRel();
      if (!info.requiresSourceRecompute() || !info.isRewriteReady() || info.usesWorkloadCompatibility() ||
          info.getFillType() != FillEntryType::REL || info.isFillUndirectedRel() ||
          context.getCatalog()->isExtendedIndexBuilding(entry->getName())) continue;
      const auto* table = resolveFillTargetTable(info, context);
      if (!table || table->getTableID() != edge.getTableIDs()[0]) continue;
      const auto witnessName = info.getRowCountColumn();
      if (!witnessName.starts_with(InternalKeyword::FILL_ROW_COUNT_STATE_PREFIX) || !table->containsProperty(witnessName) ||
          table->getProperty(witnessName).getType().getLogicalTypeID() != LogicalTypeID::INT64) continue;
      std::vector<std::string> columns;
      for (const auto& name : info.getTargetColumns())
        if (!name.starts_with(InternalKeyword::FILL_AGGREGATE_STATE_PREFIX) &&
            !name.starts_with(InternalKeyword::FILL_ROW_COUNT_STATE_PREFIX)) columns.push_back(name);
      if (columns.size() != 1 || !table->containsProperty(columns[0]) ||
          table->getProperty(columns[0]).getType().getLogicalTypeID() != LogicalTypeID::DOUBLE) continue;
      const auto& sourceText = info.getSourceQuery();
      const auto proofKey = std::to_string(sourceText.size()) + ":" + sourceText +
          ":" + std::to_string(text->size()) + ":" + *text;
      const auto schema = sourceProofSchema(context);
      const auto proof = provenSources.find(proofKey);
      if (proof == provenSources.end() || proof->second != schema ||
          context.useInternalCatalogEntry()) {
        if (!expected) expected = bindSource(*text, context);
        if (!expected) return {};
        const auto source = bindSource(sourceText, context);
        if (!source || !sameSource(*source->getSingleQuery(0), *expected->getSingleQuery(0))) {
          VLOG(2) << "Online window source mismatch: " << entry->getName();
          VLOG(3) << "Expected online window source: " << *text;
          continue;
        }
        if (!context.useInternalCatalogEntry()) {
          if (provenSources.size() >= 64) provenSources.clear();
          provenSources[proofKey] = schema;
        }
      }
      auto value = binder.getExpressionBinder()->bindNodeOrRelPropertyExpression(edge, columns[0]);
      table_id_map_t<SingleLabelPropertyInfo> witnessInfo;
      witnessInfo.emplace(table->getTableID(), SingleLabelPropertyInfo(true, false));
      auto witness = std::make_shared<PropertyExpression>(LogicalType::INT64(), witnessName,
          edge.getUniqueName(), edge.getVariableName(), std::move(witnessInfo));
      auto present = binder.getExpressionBinder()->bindComparisonExpression(ExpressionType::GREATER_THAN,
          expression_vector{witness, binder.getExpressionBinder()->createLiteralExpression(Value(int64_t{0}))});
      auto result = std::make_shared<CaseExpression>(LogicalType::DOUBLE(),
          binder.getExpressionBinder()->createLiteralExpression(Value(0.0)), "__online_window_" + value->getUniqueName());
      result->addCaseAlternative(present, value);
      recordBoundRewriteOnlineRead(entry->getName());
      ++::neug::binder::committedIndexRewrites, LOG(INFO) << "Successfully applied online window aggregate index: " << entry->getName() << " property=" << columns[0];
      return result;
    }
  } catch (const std::exception& error) {
    VLOG(2) << "Online window aggregate proof declined: " << error.what();
  }
  return {};
}
}  // namespace neug::binder
