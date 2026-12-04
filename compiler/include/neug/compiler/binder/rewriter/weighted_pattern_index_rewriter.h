#pragma once
#include <cstddef>
#include <vector>
namespace neug {
namespace catalog { class IndexCatalogEntry; }
namespace main { class ClientContext; }
namespace binder {
class Binder;
class NormalizedSingleQuery;
// Substitute graph aggregates inside online edge weights only after proving
// the stored per-edge aggregate has the same anchored path and bag semantics.
size_t rewriteWeightedPatternAggregates(NormalizedSingleQuery&, Binder&,
    main::ClientContext&, const std::vector<catalog::IndexCatalogEntry*>&);
}
}
