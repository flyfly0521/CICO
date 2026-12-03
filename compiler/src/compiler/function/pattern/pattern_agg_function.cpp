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

#include "neug/compiler/function/pattern/pattern_agg_function.h"

#include "neug/utils/exception/exception.h"

using namespace neug::common;

namespace neug {
namespace function {

function_set PatternAggFunction::getFunctionSet() {
  function_set functionSet;
  functionSet.emplace_back(std::make_unique<NeugScalarFunction>(
      name,
      std::vector<LogicalTypeID>{LogicalTypeID::STRING, LogicalTypeID::STRING},
      LogicalTypeID::DOUBLE, PatternAggFunction::Exec));
  functionSet.emplace_back(std::make_unique<NeugScalarFunction>(
      name,
      std::vector<LogicalTypeID>{LogicalTypeID::STRING, LogicalTypeID::STRING,
                                 LogicalTypeID::TIMESTAMP, LogicalTypeID::TIMESTAMP},
      LogicalTypeID::DOUBLE, PatternAggFunction::Exec));
  return functionSet;
}

// The physical plan replaces this entry with a graph-aware expression, so
// reaching the generic scalar function path means the call was not used as a
// WSHORTEST weight.
execution::Value PatternAggFunction::Exec(
    const std::vector<execution::Value>& args) {
  THROW_NOT_SUPPORTED_EXCEPTION(
      "pattern_agg is only supported as a WSHORTEST weight expression");
}

}  // namespace function
}  // namespace neug
