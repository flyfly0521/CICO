/** Copyright 2020 Alibaba Group Holding Limited.
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *     http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */

#pragma once

#include "neug/compiler/function/neug_scalar_function.h"
#include "neug/execution/common/types/value.h"

namespace neug {
namespace function {

// Aggregates over a middle pattern that connects the two endpoints of the edge
// a weighted shortest path is currently relaxing, so a path weight no longer
// has to be materialized as an edge property.
struct PatternAggFunction {
  static constexpr const char* name = "pattern_agg";

  static function_set getFunctionSet();
  static execution::Value Exec(const std::vector<execution::Value>& args);
};

}  // namespace function
}  // namespace neug
