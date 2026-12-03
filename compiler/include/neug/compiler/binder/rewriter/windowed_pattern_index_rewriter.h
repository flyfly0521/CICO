#pragma once
#include <memory>
#include <optional>
#include <vector>
namespace neug {
namespace catalog { class IndexCatalogEntry; }
namespace main { class ClientContext; }
namespace binder {
class Binder;
class Expression;
class RelExpression;
// Exact, clause-preserving proof for a windowed online interaction aggregate.
std::optional<std::shared_ptr<Expression>> rewriteWindowedPatternAggregate(
    const std::shared_ptr<Expression>& expression, RelExpression& edge,
    Binder& binder, main::ClientContext& context,
    const std::vector<catalog::IndexCatalogEntry*>& entries);
}
}
