// Tests for the exact selector.  The important one is the brute-force
// cross-check: for small instances the branch-and-bound must return exactly the
// optimum the enumeration finds, otherwise the planner would silently pick a
// worse batch.

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <vector>

#include "openpda/select.hpp"

namespace {

using openpda::SelectCandidate;
using openpda::SelectProblem;
using openpda::SelectResult;

int g_checks = 0;
int g_failures = 0;

#define CHECK(cond, name)                                                \
  do {                                                                   \
    ++g_checks;                                                          \
    if (cond) {                                                          \
      std::printf("PASS  %s\n", (name));                                 \
    } else {                                                             \
      ++g_failures;                                                      \
      std::printf("FAIL  %s  (%s:%d)\n", (name), __FILE__, __LINE__);     \
    }                                                                    \
  } while (0)

double gain_of(const SelectProblem& p, int i) {
  const SelectCandidate& c = p.candidates[static_cast<std::size_t>(i)];
  double cost = 0.0;
  for (std::size_t k = 0; k < c.uses.size(); ++k) {
    if (k != 0 && c.uses[k] == c.uses[k - 1]) continue;
    const std::size_t r = static_cast<std::size_t>(c.uses[k]);
    cost += r < p.resource_cost.size() ? p.resource_cost[r] : 1.0;
  }
  return c.value - p.lambda * cost - p.mu * static_cast<double>(c.vias);
}

/// Exhaustive optimum for small n, used as the oracle.
double brute_force(const SelectProblem& p) {
  const int n = static_cast<int>(p.candidates.size());
  double best = 0.0;
  for (std::uint32_t mask = 0; mask < (1u << n); ++mask) {
    bool ok = true;
    double value = 0.0;
    for (int i = 0; i < n && ok; ++i) {
      if ((mask >> i & 1u) == 0) continue;
      value += gain_of(p, i);
      for (int j = i + 1; j < n && ok; ++j) {
        if ((mask >> j & 1u) == 0) continue;
        const auto& a = p.candidates[static_cast<std::size_t>(i)];
        const auto& b = p.candidates[static_cast<std::size_t>(j)];
        if (a.group == b.group) ok = false;
        for (const int c : a.conflicts)
          if (c == j) ok = false;
        for (const int c : b.conflicts)
          if (c == i) ok = false;
      }
    }
    if (ok && value > best) best = value;
  }
  return best;
}

void cross_check_case(std::uint32_t seed, int n, int groups, int nres) {
  std::uint32_t s = seed;
  auto next = [&]() {
    s = s * 1664525u + 1013904223u;
    return s;
  };
  SelectProblem p;
  p.lambda = 0.6;
  p.mu = 0.02;
  p.resource_cost.assign(static_cast<std::size_t>(nres), 1.0);
  for (int i = 0; i < n; ++i) {
    SelectCandidate c;
    c.group = static_cast<int>(next() % static_cast<std::uint32_t>(groups));
    c.vias = next() % 4u;
    const int uses = static_cast<int>(next() % 3u);
    for (int k = 0; k < uses; ++k)
      c.uses.push_back(static_cast<int>(next() % static_cast<std::uint32_t>(nres)));
    std::sort(c.uses.begin(), c.uses.end());
    c.uses.erase(std::unique(c.uses.begin(), c.uses.end()), c.uses.end());
    p.candidates.push_back(std::move(c));
  }
  for (int i = 0; i < n; ++i)
    for (int j = i + 1; j < n; ++j)
      if (next() % 100u < 22u) {
        p.candidates[static_cast<std::size_t>(i)].conflicts.push_back(j);
        p.candidates[static_cast<std::size_t>(j)].conflicts.push_back(i);
      }

  const double best = brute_force(p);
  const SelectResult r = openpda::select_candidates(p);
  CHECK(std::fabs(r.objective - best) < 1e-6,
        "branch and bound matches brute force");
  CHECK(r.proven_optimal, "small instance is proven optimal");

  // The shipped set must itself be feasible.
  bool feasible = true;
  for (std::size_t a = 0; a < r.chosen.size(); ++a) {
    const int i = r.chosen[a];
    for (std::size_t b = a + 1; b < r.chosen.size(); ++b) {
      const int j = r.chosen[b];
      const auto& ci = p.candidates[static_cast<std::size_t>(i)];
      const auto& cj = p.candidates[static_cast<std::size_t>(j)];
      if (ci.group == cj.group) feasible = false;
      for (const int c : ci.conflicts)
        if (c == j) feasible = false;
    }
  }
  CHECK(feasible, "chosen set is conflict free");
}

}  // namespace

int main() {
  {
    SelectProblem shared;
    shared.lambda = 1;
    shared.mu = 0;
    shared.shared_resources = true;
    shared.resource_cost = {1.4};
    shared.candidates = {{0, 1.0, {}, {0, 0}, 0}, {1, 1.0, {}, {0}, 0}};
    const auto solved = openpda::select_candidates(shared);
    CHECK(solved.proven_optimal && solved.chosen.size() == 2 && std::abs(solved.objective - 0.6) < 1e-8,
          "two candidates pay once for the same physical branch");
  }
  {
    // One group, two alternatives: exactly one is chosen.
    SelectProblem p;
    p.resource_cost = {1.0};
    p.candidates.push_back(SelectCandidate{0, 1.0, {}, {}, 0});
    p.candidates.push_back(SelectCandidate{0, 1.0, {}, {}, 0});
    const SelectResult r = openpda::select_candidates(p);
    CHECK(r.chosen.size() == 1, "group yields at most one candidate");
    CHECK(std::fabs(r.objective - 1.0) < 1e-9, "group objective is one connection");
  }
  {
    // Ripping three items costs more than the connection is worth.
    SelectProblem p;
    p.lambda = 0.5;
    p.resource_cost = {1.0, 1.0, 1.0};
    p.candidates.push_back(SelectCandidate{0, 1.0, {}, {}, 0});
    p.candidates.push_back(SelectCandidate{1, 1.0, {}, {}, 0});
    p.candidates.push_back(SelectCandidate{0, 1.0, {}, {0, 1, 2}, 0});
    const SelectResult r = openpda::select_candidates(p);
    CHECK(r.chosen.size() == 2 && r.chosen[0] == 0 && r.chosen[1] == 1,
          "expensive rip candidate loses to the clean one");
    CHECK(std::fabs(r.objective - 2.0) < 1e-9,
          "rip cost decides inside the group");
  }
  {
    // Two good candidates that conflict: the solver keeps one.
    SelectProblem p;
    p.resource_cost = {};
    p.candidates.push_back(SelectCandidate{0, 1.0, {}, {}, 0});
    p.candidates.push_back(SelectCandidate{1, 1.0, {}, {}, 0});
    p.candidates[0].conflicts.push_back(1);
    p.candidates[1].conflicts.push_back(0);
    const SelectResult r = openpda::select_candidates(p);
    CHECK(r.chosen.size() == 1, "conflicting pair keeps exactly one");
  }
  {
    // A nogood forbids the greedy pair; the solver must drop one.
    SelectProblem p;
    p.resource_cost = {};
    p.candidates.push_back(SelectCandidate{0, 1.0, {}, {}, 0});
    p.candidates.push_back(SelectCandidate{1, 1.0, {}, {}, 0});
    p.nogoods.push_back({0, 1});
    const SelectResult r = openpda::select_candidates(p);
    CHECK(r.chosen.size() == 1, "nogood removes one of the pair");
    CHECK(std::fabs(r.objective - 1.0) < 1e-9, "nogood objective is one connection");
    p.exact_nogoods = true;
    p.candidates.push_back({2, 0.5, {}, {}, 0});
    p.nogoods.push_back({1, 2});
    const auto exact = openpda::select_candidates(p);
    CHECK(exact.proven_optimal && (exact.chosen == std::vector<int>{0, 2}),
          "small CEGAR instances retain exact selection after adding nogoods");
  }
  {
    // A ripped item is charged: two clean connections (2.0) plus one that
    // needs a single rip at lambda 0.5 (0.5) -> 2.5, not 3.0.
    SelectProblem p;
    p.resource_cost = {1.0};
    p.lambda = 0.5;
    p.candidates.push_back(SelectCandidate{0, 1.0, {}, {}, 0});
    p.candidates.push_back(SelectCandidate{1, 1.0, {}, {}, 0});
    p.candidates.push_back(SelectCandidate{2, 1.0, {}, {0}, 0});
    const SelectResult r = openpda::select_candidates(p);
    CHECK(std::fabs(r.objective - 2.5) < 1e-9,
          "one ripped item is deducted from the objective");
  }

  cross_check_case(1u, 10, 4, 6);
  cross_check_case(7u, 12, 5, 8);
  cross_check_case(99u, 12, 6, 7);

  std::printf("%d checks, %d failure(s)\n", g_checks, g_failures);
  return g_failures == 0 ? 0 : 1;
}
