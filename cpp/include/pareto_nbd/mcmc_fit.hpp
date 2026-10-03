#pragma once
#include <chrono>
#include <string>
#include "pareto_nbd/forecast.hpp"
#include "pareto_nbd/ingest.hpp"
#include "pareto_nbd/storage.hpp"

namespace pareto_nbd {

struct McmcFitResult {
    bool ok = false;
    ParetoNbdParams params{};
    std::string draws_key;  // storage key of the saved posterior draws (.npz), empty if none
    std::string note;       // user-facing reason, set when !ok
};

// Cleanup of RunMcmcFit's files tries a delete this many times, this far apart, while the file is
// still there (a child killed on timeout can briefly keep a Windows handle on the draws file).
inline constexpr int kMcmcRemoveTries = 3;
inline constexpr std::chrono::milliseconds kMcmcRemoveRetryDelay{100};

// PARETO_MCMC_TIMEOUT_S in seconds: default 600, non-positive/junk -> 600, capped at 86400.
int McmcTimeoutSeconds();

// Fits Pareto/NBD with the Python Gibbs sampler (src/mcmc_cli.py) in a subprocess. Never
// throws for an MCMC-side problem (no Python, timeout, non-zero exit, unparsable or
// non-finite output): returns ok=false with a note so the caller can fall back to the
// amortized fit. Files live under storage keys mcmc/<job_id>_{cohort.csv,fit.json,draws.npz}.
// Env overrides: PARETO_PYTHON, PARETO_MCMC_CLI, PARETO_MCMC_TIMEOUT_S.
McmcFitResult RunMcmcFit(const std::string& job_id, const CustomerFeatures& cohort,
                         UploadStorage& storage);

}  // namespace pareto_nbd
