// Exact selection over candidate paths.
//
// The planner produces several candidate paths per failing connection.  They
// interfere: two paths may need the same copper, and a path may have to rip
// existing items.  Picking a compatible subset that maximises
//
//     closed connections - lambda * ripped items - mu * vias
//
// is a small 0-1 program.  This module solves it without a dependency: the
// candidates split into connected components of the conflict graph, each
// component is small (a handful of paths), and a branch-and-bound over the
// component is exact.  Large or nogood-constrained instances fall back to
// gain-ordered greedy plus a 1-opt pass; the result then reports
// `proven_optimal = false` so the caller can say so in the log.
#pragma once

#include <cstdint>
#include <vector>

namespace openpda {

struct SelectCandidate {
  /// Candidates with the same group are alternatives for one connection; at
  /// most one of them may be chosen.
  int group = 0;
  /// Benefit of choosing it.  One closed connection = 1.0.
  double value = 1.0;
  /// Candidates that cannot be chosen together (index into the problem's
  /// candidate vector).  Symmetry is added by the solver, not the caller.
  std::vector<int> conflicts;
  /// Resource ids the candidate consumes (one per existing item it rips).
  std::vector<int> uses;
  std::uint32_t vias = 0;
};

struct SelectProblem {
  std::vector<SelectCandidate> candidates;
  /// Cost of one unit of each resource; a candidate pays
  /// `sum(resource_cost[r] for r in uses)`.
  std::vector<double> resource_cost;
  double lambda = 0.6;   ///< weight of a ripped item
  double mu = 0.01;      ///< weight of a via
  /// A nogood lists candidates that may not all be chosen.  The planner adds
  /// one after a batch that the exact geometry or the repair pass rejected.
  std::vector<std::vector<int>> nogoods;
};

struct SelectResult {
  std::vector<int> chosen;        ///< sorted candidate indices
  double objective = 0.0;         ///< sum of the chosen candidates' gains
  bool proven_optimal = false;
  int components = 0;
  int nodes = 0;                  ///< branch-and-bound nodes explored
};

/// Solve the selection problem.  Deterministic for a given input.
[[nodiscard]] SelectResult select_candidates(const SelectProblem& problem);

}  // namespace openpda
