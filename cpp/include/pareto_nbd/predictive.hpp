#pragma once
#include <cstddef>
#include <random>
#include <vector>
#include "pareto_nbd/forecast.hpp"

namespace pareto_nbd {

// Draws n_draws samples of ONE customer's purchase count in (T, T + horizon], given the
// population parameters and the customer's history (x repeat purchases, observed for T weeks).
// p_alive_value is the customer's closed-form P(alive) (forecast.hpp) so the alive/dead split is
// exact. If alive, lambda ~ Gamma(r + x, rate alpha + T) and mu ~ Gamma(s, rate beta + T)
// (independent -- the posterior of the "still alive at T" branch), the residual lifetime is
// Exp(mu) (memoryless), and N ~ Poisson(lambda * min(life, horizon)). A dead customer makes no
// further purchases, so no (lambda, mu) draw is needed for that branch.
std::vector<double> SimulatePredictiveCounts(const ParetoNbdParams& params, double x, double T,
                                             double horizon, double p_alive_value,
                                             size_t n_draws, std::mt19937_64& rng);

}  // namespace pareto_nbd
