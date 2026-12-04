#pragma once

#include <cstdint>

namespace neug::binder {
// Index rewrites committed by this thread's compilations (every "Successfully
// applied" site). The plan cache records the delta of one compile, so a caller
// can tell whether an alternative text of the same query reads more indexes.
inline thread_local uint64_t committedIndexRewrites = 0;
}  // namespace neug::binder
