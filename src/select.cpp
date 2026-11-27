#include "openpda/select.hpp"

#include <algorithm>
#include <cmath>
#include <map>
#include <numeric>
#include <queue>

namespace openpda {
namespace {

double resource_cost(const SelectProblem& p, int id) {
  const auto index = static_cast<std::size_t>(id);
  return index < p.resource_cost.size() ? p.resource_cost[index] : 1.0;
}

[[nodiscard]] double gain_of(const SelectProblem& p, int i) {
  const SelectCandidate& c = p.candidates[static_cast<std::size_t>(i)];
  double cost = 0.0;
  for (std::size_t k = 0; !p.shared_resources && k < c.uses.size(); ++k) {
    if (k != 0 && c.uses[k] == c.uses[k - 1]) continue;  // uses is sorted by caller
    cost += resource_cost(p, c.uses[k]);
  }
  return c.value - p.lambda * cost - p.mu * static_cast<double>(c.vias);
}

double claim(const SelectProblem& p, const SelectCandidate& candidate, std::map<int, int>& use) {
  double cost = 0;
  for (const int id : candidate.uses)
    if (!use[id]++) cost += resource_cost(p, id);
  return cost * p.lambda;
}

struct Bits {
  std::vector<std::uint64_t> w;
  void init(int n) { w.assign(static_cast<std::size_t>((n + 63) / 64), 0); }
  void set(int i) { w[static_cast<std::size_t>(i >> 6)] |= 1ull << (i & 63); }
  [[nodiscard]] bool get(int i) const {
    return (w[static_cast<std::size_t>(i >> 6)] >> (i & 63)) & 1ull;
  }
};

[[nodiscard]] bool nogood_hit(const std::vector<std::vector<int>>& nogoods,
                              const std::vector<char>& chosen) {
  for (const auto& g : nogoods) {
    if (g.empty()) continue;
    bool all = true;
    for (const int c : g)
      if (c < 0 || static_cast<std::size_t>(c) >= chosen.size() || !chosen[static_cast<std::size_t>(c)]) {
        all = false;
        break;
      }
    if (all) return true;
  }
  return false;
}

/// Branch and bound over one conflict component.  `nodes` are global indices
/// ordered by descending gain.
class ComponentSolver {
 public:
  ComponentSolver(const SelectProblem& p, std::vector<int> nodes,
                  const std::vector<double>& gain, long long node_limit)
      : p_(p), nodes_(std::move(nodes)), node_limit_(node_limit) {
    const int n = static_cast<int>(nodes_.size());
    gain_.resize(static_cast<std::size_t>(n));
    for (int i = 0; i < n; ++i)
      gain_[static_cast<std::size_t>(i)] = gain[static_cast<std::size_t>(nodes_[i])];
    conflict_.assign(static_cast<std::size_t>(n), std::vector<char>(static_cast<std::size_t>(n), 0));
    suffix_.assign(static_cast<std::size_t>(n) + 1, 0.0);
    for (int i = n - 1; i >= 0; --i)
      suffix_[static_cast<std::size_t>(i)] =
          suffix_[static_cast<std::size_t>(i) + 1] + std::max(0.0, gain_[static_cast<std::size_t>(i)]);
    local_of_.assign(p.candidates.size(), -1);
    for (int i = 0; i < n; ++i) local_of_[static_cast<std::size_t>(nodes_[i])] = i;
    for (int i = 0; i < n; ++i) {
      for (const int g : p.candidates[static_cast<std::size_t>(nodes_[i])].conflicts) {
        const int j = g >= 0 && static_cast<std::size_t>(g) < local_of_.size()
                          ? local_of_[static_cast<std::size_t>(g)]
                          : -1;
        if (j >= 0) {
          conflict_[static_cast<std::size_t>(i)][static_cast<std::size_t>(j)] = 1;
          conflict_[static_cast<std::size_t>(j)][static_cast<std::size_t>(i)] = 1;
        }
      }
    }
    chosen_.assign(static_cast<std::size_t>(p.candidates.size()), 0);
  }

  void run() {
    dfs(0, 0.0);
  }

  [[nodiscard]] const std::vector<int>& best() const { return best_; }
  [[nodiscard]] double best_value() const { return best_value_; }
  [[nodiscard]] bool proven() const { return !capped_; }
  [[nodiscard]] long long visited() const { return visited_; }

 private:
  void dfs(int i, double value) {
    if (capped_) return;
    if (++visited_ > node_limit_) {
      capped_ = true;
      return;
    }
    if (value + suffix_[static_cast<std::size_t>(i)] <= best_value_ + 1e-9) return;
    if (i == static_cast<int>(nodes_.size())) {
      if (nogood_hit(p_.nogoods, chosen_)) return;
      if (value > best_value_ + 1e-9) {
        best_value_ = value;
        best_ = cur_;
      }
      return;
    }

    const int g = nodes_[static_cast<std::size_t>(i)];
    const SelectCandidate& c = p_.candidates[static_cast<std::size_t>(g)];
    bool ok = gain_[static_cast<std::size_t>(i)] > 0.0;
    if (ok) {
      for (std::size_t k = 0; k < cur_.size(); ++k)
        if (p_.candidates[static_cast<std::size_t>(cur_[k])].group == c.group) {
          ok = false;
          break;
        }
      if (ok)
        for (std::size_t k = 0; k < cur_.size(); ++k)
          if (conflict_[static_cast<std::size_t>(i)][local_of_[static_cast<std::size_t>(cur_[k])]]) {
            ok = false;
            break;
          }
    }
    if (ok) {
      cur_.push_back(g);
      chosen_[static_cast<std::size_t>(g)] = 1;
      const double extra = p_.shared_resources ? claim(p_, c, resources_) : 0;
      dfs(i + 1, value + gain_[static_cast<std::size_t>(i)] - extra);
      if (p_.shared_resources)
        for (const int resource : c.uses) --resources_[resource];
      chosen_[static_cast<std::size_t>(g)] = 0;
      cur_.pop_back();
    }
    dfs(i + 1, value);
  }

  const SelectProblem& p_;
  std::vector<int> nodes_;
  std::vector<double> gain_;
  std::vector<std::vector<char>> conflict_;
  std::vector<double> suffix_;
  std::vector<int> local_of_;
  std::vector<char> chosen_;
  std::vector<int> cur_;
  std::vector<int> best_;
  std::map<int, int> resources_;
  double best_value_ = 0.0;
  long long node_limit_ = 0;
  long long visited_ = 0;
  bool capped_ = false;
};

/// Gain-ordered greedy with a 1-opt pass.  Used for instances that are too
/// large for the exact solver and whenever nogoods are present (a nogood can
/// span components, which makes per-component optimality meaningless).
SelectResult greedy_solve(const SelectProblem& p, const std::vector<double>& gain) {
  SelectResult out;
  const int n = static_cast<int>(p.candidates.size());
  std::vector<int> order(static_cast<std::size_t>(n));
  std::iota(order.begin(), order.end(), 0);
  std::stable_sort(order.begin(), order.end(), [&](int a, int b) {
    const double ga = gain[static_cast<std::size_t>(a)];
    const double gb = gain[static_cast<std::size_t>(b)];
    if (ga != gb) return ga > gb;
    return a < b;
  });

  std::vector<char> chosen(static_cast<std::size_t>(n), 0);
  std::map<int, int> resources;
  auto can_add = [&](int c) {
    if (gain[static_cast<std::size_t>(c)] <= 0.0) return false;
    for (int j = 0; j < n; ++j) {
      if (!chosen[static_cast<std::size_t>(j)]) continue;
      const SelectCandidate& cj = p.candidates[static_cast<std::size_t>(j)];
      if (cj.group == p.candidates[static_cast<std::size_t>(c)].group) return false;
      if (std::find(cj.conflicts.begin(), cj.conflicts.end(), c) != cj.conflicts.end())
        return false;
      const SelectCandidate& cc = p.candidates[static_cast<std::size_t>(c)];
      if (std::find(cc.conflicts.begin(), cc.conflicts.end(), j) != cc.conflicts.end())
        return false;
    }
    chosen[static_cast<std::size_t>(c)] = 1;
    const bool bad = nogood_hit(p.nogoods, chosen);
    chosen[static_cast<std::size_t>(c)] = 0;
    return !bad;
  };

  for (const int c : order) {
    if (!can_add(c)) continue;
    if (p.shared_resources) {
      const double extra = claim(p, p.candidates[c], resources);
      if (extra >= gain[c]) {
        for (const int resource : p.candidates[c].uses) --resources[resource];
        continue;
      }
      out.objective -= extra;
    }
    chosen[static_cast<std::size_t>(c)] = 1;
  }

  // 1-opt: replace one chosen candidate with a better one that still fits.
  for (int pass = 0; !p.shared_resources && pass < 3; ++pass) {
    bool improved = false;
    for (int c = 0; c < n && !improved; ++c) {
      if (!chosen[static_cast<std::size_t>(c)]) continue;
      chosen[static_cast<std::size_t>(c)] = 0;
      for (const int j : order) {
        if (chosen[static_cast<std::size_t>(j)]) continue;
        if (gain[static_cast<std::size_t>(j)] <= gain[static_cast<std::size_t>(c)] + 1e-9) continue;
        if (!can_add(j)) continue;
        chosen[static_cast<std::size_t>(j)] = 1;
        improved = true;
        break;
      }
      if (!improved) chosen[static_cast<std::size_t>(c)] = 1;
    }
    if (!improved) break;
  }

  for (int i = 0; i < n; ++i)
    if (chosen[static_cast<std::size_t>(i)]) {
      out.chosen.push_back(i);
      out.objective += gain[static_cast<std::size_t>(i)];
    }
  out.proven_optimal = false;
  return out;
}

}  // namespace

SelectResult select_candidates(const SelectProblem& problem) {
  const int n = static_cast<int>(problem.candidates.size());
  std::vector<double> gain(static_cast<std::size_t>(n));
  for (int i = 0; i < n; ++i) gain[static_cast<std::size_t>(i)] = gain_of(problem, i);

  if (n == 0) return {};

  // Adjacency: explicit conflicts plus nogood members (so a nogood can never
  // straddle two components).  Uses/rips never join two candidates: two paths
  // may rip the same item without being alternatives.
  std::vector<std::vector<int>> adj(static_cast<std::size_t>(n));
  auto link = [&](int a, int b) {
    if (a == b || a < 0 || b < 0 || a >= n || b >= n) return;
    adj[static_cast<std::size_t>(a)].push_back(b);
    adj[static_cast<std::size_t>(b)].push_back(a);
  };
  for (int i = 0; i < n; ++i)
    for (const int j : problem.candidates[static_cast<std::size_t>(i)].conflicts) link(i, j);
  for (const auto& g : problem.nogoods)
    for (std::size_t k = 1; k < g.size(); ++k) link(g[0], g[k]);
  // Alternatives of one connection must land in the same component: the group
  // constraint ("at most one") is enforced inside a component, so separate
  // components would each pick their own alternative and both would be chosen.
  for (int i = 0; i < n; ++i)
    for (int j = i + 1; j < n; ++j)
      if (problem.candidates[static_cast<std::size_t>(i)].group ==
          problem.candidates[static_cast<std::size_t>(j)].group)
        link(i, j);

  if (problem.shared_resources) {
    std::map<int, int> first;
    for (int i = 0; i < n; ++i) {
      if (gain[i] <= 0) continue;
      for (const int resource : problem.candidates[i].uses) {
        const auto [it, inserted] = first.try_emplace(resource, i);
        if (!inserted) link(it->second, i);
      }
    }
  }
  for (auto& v : adj) {
    std::sort(v.begin(), v.end());
    v.erase(std::unique(v.begin(), v.end()), v.end());
  }

  // Connected components.
  std::vector<char> seen(static_cast<std::size_t>(n), 0);
  std::vector<std::vector<int>> comps;
  for (int i = 0; i < n; ++i) {
    if (seen[static_cast<std::size_t>(i)] || gain[static_cast<std::size_t>(i)] <= 0.0) continue;
    std::vector<int> comp{i};
    seen[static_cast<std::size_t>(i)] = 1;
    for (std::size_t head = 0; head < comp.size(); ++head) {
      for (const int j : adj[static_cast<std::size_t>(comp[head])]) {
        if (seen[static_cast<std::size_t>(j)] || gain[static_cast<std::size_t>(j)] <= 0.0) continue;
        seen[static_cast<std::size_t>(j)] = 1;
        comp.push_back(j);
      }
    }
    comps.push_back(std::move(comp));
  }

  const bool exact_allowed = problem.nogoods.empty() ||
      (problem.exact_nogoods && std::ranges::all_of(comps, [](const auto& group) {
        return group.size() <= 64;
      }));
  if (!exact_allowed) {
    SelectResult r = greedy_solve(problem, gain);
    r.components = static_cast<int>(comps.size());
    return r;
  }

  SelectResult out;
  out.proven_optimal = true;
  out.components = static_cast<int>(comps.size());
  for (auto& comp : comps) {
    std::stable_sort(comp.begin(), comp.end(), [&](int a, int b) {
      if (gain[static_cast<std::size_t>(a)] != gain[static_cast<std::size_t>(b)])
        return gain[static_cast<std::size_t>(a)] > gain[static_cast<std::size_t>(b)];
      return a < b;
    });
    ComponentSolver solver(problem, comp, gain, 200'000);
    solver.run();
    out.nodes += static_cast<int>(solver.visited());
    if (!solver.proven()) out.proven_optimal = false;
    for (const int c : solver.best()) out.chosen.push_back(c);
    out.objective += solver.best_value();
  }
  std::sort(out.chosen.begin(), out.chosen.end());
  return out;
}

}  // namespace openpda
