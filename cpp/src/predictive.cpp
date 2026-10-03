#include "pareto_nbd/predictive.hpp"

#include <algorithm>

namespace pareto_nbd {

std::vector<double> SimulatePredictiveCounts(const ParetoNbdParams& params, double x, double T,
                                             double horizon, double p_alive_value,
                                             size_t n_draws, std::mt19937_64& rng) {
    std::vector<double> out(n_draws, 0.0);
    std::bernoulli_distribution alive(std::clamp(p_alive_value, 0.0, 1.0));
    // std::gamma_distribution takes (shape, SCALE); our posteriors are parameterised by rate.
    std::gamma_distribution<double> lambda_dist(params.r + x, 1.0 / (params.alpha + T));
    std::gamma_distribution<double> mu_dist(params.s, 1.0 / (params.beta + T));
    for (double& o : out) {
        if (!alive(rng)) continue;
        const double lambda = lambda_dist(rng);
        const double mu = mu_dist(rng);
        double life = horizon;
        if (mu > 0.0) {
            life = std::min(std::exponential_distribution<double>(mu)(rng), horizon);
        }
        const double mean = lambda * life;
        if (mean <= 0.0) continue;
        o = static_cast<double>(std::poisson_distribution<long>(mean)(rng));
    }
    return out;
}

}  // namespace pareto_nbd
