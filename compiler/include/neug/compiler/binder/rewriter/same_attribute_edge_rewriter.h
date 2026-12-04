#pragma once

#include <vector>

namespace neug::catalog { class TableCatalogEntry; }
namespace neug::main { class ClientContext; }
namespace neug::binder {
class Binder;
class BoundStatement;
// Read a same-attribute edge subset FILL (e.g. KNOWS edges whose endpoints
// share a country name) in place of the base edge when the query itself
// constrains both endpoints to the same attribute value. All original
// predicates are kept; see the .cpp for the conditions that make it exact.
void rewriteSameAttributeEdges(BoundStatement& statement,
                               main::ClientContext& context, Binder* binder);
// Read a FILL edge holding the DISTINCT endpoint pairs of a simple chain
// (e.g. ROOT_FORUM for REPLYOF*0.. then CONTAINEROF) in place of that chain
// when its inner nodes and rels are private and its part is DISTINCT.
void rewriteDistinctEndpointPaths(BoundStatement& statement,
                                  main::ClientContext& context, Binder* binder);
// Read a per-(group, key) COUNT(*) FILL as SUM in place of an UNWIND of
// distinct groups followed by OPTIONAL MATCH ... count(DISTINCT m). Relies on
// LDBC SNB cardinalities (REPLYOF, CONTAINEROF, HASCREATOR); on by default,
// NEUG_ASSUME_LDBC_CARDINALITY=0 turns it off.
void rewritePartitionedCounts(BoundStatement& statement,
                              main::ClientContext& context, Binder* binder);
// Read a NODE FILL holding the key of the node a functional chain reaches
// (e.g. LSQB Q3 Person.countryId) in place of k >= 2 such chains that meet at
// one otherwise unused node: row presence plus equal stored keys.
void rewriteSharedEndpointKeys(BoundStatement& statement,
                               main::ClientContext& context, Binder* binder);
// True when the LDBC cardinality assumption is on and every entry belongs to
// a relation declared functional in that direction (see kLdbcFunctional).
// Drop the FILL sources bound by the passes above; called once per top-level rewrite.
void resetBoundFillSources();
bool ldbcFunctionalRelation(const std::vector<catalog::TableCatalogEntry*>& entries,
                            bool fromSource);
}
