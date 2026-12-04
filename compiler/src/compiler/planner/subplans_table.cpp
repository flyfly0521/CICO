#include "neug/compiler/planner/subplans_table.h"

#include <algorithm>
#include <cstdlib>

using namespace neug::binder;

namespace neug {
namespace planner {

SubgraphPlans::SubgraphPlans(const neug::binder::SubqueryGraph& subqueryGraph) {
  for (auto i = 0u; i < subqueryGraph.queryGraph.getNumQueryNodes(); ++i) {
    if (subqueryGraph.queryNodesSelector[i]) {
      nodeIDsToEncode.push_back(
          subqueryGraph.queryGraph.getQueryNode(i)->getInternalID());
    }
  }
  maxCost = UINT64_MAX;
  keepCheapestPerEncoding =
      subqueryGraph.queryGraph.getNumQueryNodes() > exactPlanMaxNodes();
}

uint64_t exactPlanMaxNodes() {
  static const uint64_t value = [] {
    const auto* env = std::getenv("CICO_EXACT_PLAN_MAX_NODES");
    return env != nullptr ? std::strtoull(env, nullptr, 10) : 8ull;
  }();
  return value;
}

void SubgraphPlans::addPlan(std::unique_ptr<LogicalPlan> plan) {
  if (keepCheapestPerEncoding) {
    // Kuzu's rule (commented out below for NeuG): the cheapest plan per
    // flatness encoding of the subgraph's nodes.
    auto planCode = encodePlan(*plan);
    if (!encodedPlan2PlanIdx.contains(planCode)) {
      encodedPlan2PlanIdx.insert({planCode, plans.size()});
      if (maxCost == UINT64_MAX || plan->getCost() > maxCost) maxCost = plan->getCost();
      plans.push_back(std::move(plan));
      return;
    }
    auto planIdx = encodedPlan2PlanIdx.at(planCode);
    if (plan->getCost() < plans[planIdx]->getCost()) {
      plans[planIdx] = std::move(plan);
      maxCost = 0;
      for (auto& kept : plans) maxCost = std::max(maxCost, kept->getCost());
    }
    return;
  }
  if (plans.size() > MAX_NUM_PLANS) {
    return;
  }
  // auto planCode = encodePlan(*plan);
  // // if (!encodedPlan2PlanIdx.contains(planCode)) {
  // encodedPlan2PlanIdx.insert({planCode, plans.size()});
  if (maxCost == UINT64_MAX || plan->getCost() > maxCost) {  // update max cost
    maxCost = plan->getCost();
  }
  plans.push_back(std::move(plan));
  // }
  // else {
  //     auto planIdx = encodedPlan2PlanIdx.at(planCode);
  //     if (plan->getCost() < plans[planIdx]->getCost()) {
  //         if (plans[planIdx]->getCost() == maxCost) { // update max cost
  //             maxCost = 0;
  //             for (auto& plan_ : plans) {
  //                 if (plan_->getCost() > maxCost) {
  //                     maxCost = plan_->getCost();
  //                 }
  //             }
  //         }
  //         plans[planIdx] = std::move(plan);
  //     }
  // }
}

std::bitset<MAX_NUM_QUERY_VARIABLES> SubgraphPlans::encodePlan(
    const LogicalPlan& plan) {
  auto schema = plan.getSchema();
  std::bitset<MAX_NUM_QUERY_VARIABLES> result;
  result.reset();
  for (auto i = 0u; i < nodeIDsToEncode.size(); ++i) {
    // NeuG plans need not keep every node's internal ID in scope.
    if (!schema->isExpressionInScope(*nodeIDsToEncode[i])) continue;
    result[i] =
        schema->getGroup(schema->getGroupPos(*nodeIDsToEncode[i]))->isFlat();
  }
  return result;
}

std::vector<SubqueryGraph> DPLevel::getSubqueryGraphs() {
  std::vector<SubqueryGraph> result;
  for (auto& [subGraph, _] : subgraph2Plans) {
    result.push_back(subGraph);
  }
  return result;
}

void DPLevel::addPlan(const neug::binder::SubqueryGraph& subqueryGraph,
                      std::unique_ptr<LogicalPlan> plan) {
  if (subgraph2Plans.size() > MAX_NUM_SUBGRAPH) {
    return;
  }
  if (!contains(subqueryGraph)) {
    subgraph2Plans.insert(
        {subqueryGraph, std::make_unique<SubgraphPlans>(subqueryGraph)});
  }
  subgraph2Plans.at(subqueryGraph)->addPlan(std::move(plan));
}

void SubPlansTable::resize(uint32_t newSize) {
  auto prevSize = dpLevels.size();
  dpLevels.resize(newSize);
  for (auto i = prevSize; i < newSize; ++i) {
    dpLevels[i] = std::make_unique<DPLevel>();
  }
}

uint64_t SubPlansTable::getMaxCost(const SubqueryGraph& subqueryGraph) const {
  return containSubgraphPlans(subqueryGraph)
             ? getDPLevel(subqueryGraph)
                   ->getSubgraphPlans(subqueryGraph)
                   ->getMaxCost()
             : UINT64_MAX;
}

bool SubPlansTable::containSubgraphPlans(
    const SubqueryGraph& subqueryGraph) const {
  return getDPLevel(subqueryGraph)->contains(subqueryGraph);
}

std::vector<std::unique_ptr<LogicalPlan>>& SubPlansTable::getSubgraphPlans(
    const SubqueryGraph& subqueryGraph) {
  auto dpLevel = getDPLevel(subqueryGraph);
  NEUG_ASSERT(dpLevel->contains(subqueryGraph));
  return dpLevel->getSubgraphPlans(subqueryGraph)->getPlans();
}

std::vector<SubqueryGraph> SubPlansTable::getSubqueryGraphs(uint32_t level) {
  return dpLevels[level]->getSubqueryGraphs();
}

void SubPlansTable::addPlan(const SubqueryGraph& subqueryGraph,
                            std::unique_ptr<LogicalPlan> plan) {
  auto dpLevel = getDPLevel(subqueryGraph);
  dpLevel->addPlan(subqueryGraph, std::move(plan));
}

void SubPlansTable::clear() {
  for (auto& dpLevel : dpLevels) {
    dpLevel->clear();
  }
}

}  // namespace planner
}  // namespace neug
