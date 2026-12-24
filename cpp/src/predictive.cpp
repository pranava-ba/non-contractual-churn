#include "pareto_nbd/predictive.hpp"

#include <algorithm>
#include <cmath>
#include <cstdint>

namespace pareto_nbd {

namespace {

// Largest Poisson mean drawn. Far beyond any real purchase count, and small enough that the
// int64_t draw can never overflow.
constexpr double kMaxPoissonMean = 1e15;

}  // namespace

std::vector<double> SimulatePredictiveCounts(const ParetoNbdParams& params, double x, double T,
                                             double horizon, double p_alive_value,
                                             size_t n_draws, std::mt19937_64& rng) {
    std::vector<double> out(n_draws, 0.0);
    // Every distribution below has a precondition (finite inputs, strictly positive shape and
    // rate); violating one is undefined behaviour in <random>, not an exception. Inputs that
    // cannot describe a customer yield no purchases instead. `!(v > 0.0)` is also true for NaN.
    const double lambda_shape = params.r + x;
    const double lambda_rate = params.alpha + T;
    const double mu_shape = params.s;
    const double mu_rate = params.beta + T;
    if (!std::isfinite(x) || !std::isfinite(T) || !std::isfinite(horizon) ||
        !std::isfinite(p_alive_value) || !std::isfinite(lambda_shape) ||
        !std::isfinite(lambda_rate) || !std::isfinite(mu_shape) || !std::isfinite(mu_rate) ||
        !(lambda_shape > 0.0) || !(lambda_rate > 0.0) || !(mu_shape > 0.0) ||
        !(mu_rate > 0.0) || horizon < 0.0) {
        return out;
    }
    std::bernoulli_distribution alive(std::clamp(p_alive_value, 0.0, 1.0));
    // std::gamma_distribution takes (shape, SCALE); our posteriors are parameterised by rate.
    std::gamma_distribution<double> lambda_dist(lambda_shape, 1.0 / lambda_rate);
    std::gamma_distribution<double> mu_dist(mu_shape, 1.0 / mu_rate);
    for (double& o : out) {
        if (!alive(rng)) continue;
        const double lambda = lambda_dist(rng);
        const double mu = mu_dist(rng);
        double life = horizon;
        if (mu > 0.0 && std::isfinite(mu)) {
            life = std::min(std::exponential_distribution<double>(mu)(rng), horizon);
        }
        const double mean = lambda * life;
        if (!std::isfinite(mean) || !(mean > 0.0)) continue;
        o = static_cast<double>(
            std::poisson_distribution<int64_t>(std::min(mean, kMaxPoissonMean))(rng));
    }
    return out;
}

}  // namespace pareto_nbd
