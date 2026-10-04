#include "pareto_nbd/mcmc_fit.hpp"

#include <cerrno>
#include <cmath>
#include <cstdlib>
#include <fstream>
#include <iomanip>
#include <nlohmann/json.hpp>
#include <sstream>
#include <thread>

#include "pareto_nbd/subprocess.hpp"

namespace pareto_nbd {
namespace {

std::string EnvOr(const char* name, const std::string& fallback) {
    const char* v = std::getenv(name);
    return (v && *v) ? std::string(v) : fallback;
}

McmcFitResult Unavailable(const std::string& reason) {
    McmcFitResult r;
    r.note = "High-precision refit unavailable (" + reason + ") - used the fast estimator instead.";
    return r;
}

// Deletes the throwaway intermediates (cohort CSV, fit JSON) when it goes out of scope, so
// every exit path of RunMcmcFit cleans up. Unless disarmed via keep_draws(), it also deletes the
// draws file: on any failure a partial draws file is useless, so only the success path keeps it.
// Remove failures are swallowed -- cleanup must never turn a fit (or its fallback) into an error.
// A file that is still there after a remove is retried (kMcmcRemoveTries attempts,
// kMcmcRemoveRetryDelay apart): on Windows a child killed after a timeout can keep its handle on
// the draws file open for a moment, and the delete fails until the handle is released.
class McmcFileCleanup {
public:
    McmcFileCleanup(UploadStorage& storage, std::string cohort_key, std::string fit_key,
                    std::string draws_key)
        : storage_(storage), cohort_key_(std::move(cohort_key)), fit_key_(std::move(fit_key)),
          draws_key_(std::move(draws_key)) {}
    ~McmcFileCleanup() {
        SafeRemove(cohort_key_);
        SafeRemove(fit_key_);
        if (!keep_draws_) SafeRemove(draws_key_);
    }
    McmcFileCleanup(const McmcFileCleanup&) = delete;
    McmcFileCleanup& operator=(const McmcFileCleanup&) = delete;
    void keep_draws() { keep_draws_ = true; }

private:
    void SafeRemove(const std::string& key) noexcept {
        for (int attempt = 1; attempt <= kMcmcRemoveTries; ++attempt) {
            try {
                storage_.Remove(key);
                if (!storage_.Exists(key)) return;
            } catch (...) {
            }
            if (attempt < kMcmcRemoveTries) {
                try {
                    std::this_thread::sleep_for(kMcmcRemoveRetryDelay);
                } catch (...) {
                }
            }
        }
    }
    UploadStorage& storage_;
    std::string cohort_key_, fit_key_, draws_key_;
    bool keep_draws_ = false;
};

}  // namespace

nlohmann::json PosteriorSummaryOrNull(const nlohmann::json& stored) {
    if (!stored.is_object()) return nullptr;
    nlohmann::json out = nlohmann::json::object();
    for (const char* name : {"r", "alpha", "s", "beta"}) {
        const auto it = stored.find(name);
        if (it == stored.end() || !it->is_object()) return nullptr;
        double v[4];
        int k = 0;
        for (const char* field : {"mean", "sd", "lo", "hi"}) {
            const auto f = it->find(field);
            if (f == it->end() || !f->is_number()) return nullptr;
            v[k] = f->get<double>();
            if (!std::isfinite(v[k])) return nullptr;
            ++k;
        }
        if (!(v[0] > 0.0) || v[1] < 0.0 || !(v[2] > 0.0) || v[2] > v[3]) return nullptr;
        out[name] = {{"mean", v[0]}, {"sd", v[1]}, {"lo", v[2]}, {"hi", v[3]}};
    }
    return out;
}

int McmcTimeoutSeconds() {
    constexpr long kDefault = 600;
    constexpr long kMax = 86400;  // 24 h: "effectively no limit" without wrapping any OS timer
    const char* v = std::getenv("PARETO_MCMC_TIMEOUT_S");
    if (v == nullptr || *v == '\0') return static_cast<int>(kDefault);
    char* end = nullptr;
    errno = 0;
    const long parsed = std::strtol(v, &end, 10);
    if (end == v || *end != '\0') return static_cast<int>(kDefault);
    if (errno == ERANGE) return parsed > 0 ? static_cast<int>(kMax) : static_cast<int>(kDefault);
    if (parsed <= 0) return static_cast<int>(kDefault);
    return static_cast<int>(parsed < kMax ? parsed : kMax);
}

McmcFitResult RunMcmcFit(const std::string& job_id, const CustomerFeatures& cohort,
                         UploadStorage& storage) {
    try {
        std::ostringstream csv;
        csv << std::setprecision(17) << "x,t_x,T_cal\n";
        for (size_t i = 0; i < cohort.x.size(); ++i) {
            csv << cohort.x[i] << ',' << cohort.t_x[i] << ',' << cohort.T_cal[i] << '\n';
        }
        const std::string cohort_key = "mcmc/" + job_id + "_cohort.csv";
        const std::string fit_key = "mcmc/" + job_id + "_fit.json";
        const std::string draws_key = "mcmc/" + job_id + "_draws.npz";
        // Declared before Put so a partially written cohort file is cleaned up too.
        McmcFileCleanup cleanup(storage, cohort_key, fit_key, draws_key);
        storage.Put(cohort_key, csv.str());

        const std::string py = EnvOr("PARETO_PYTHON", "python");
        const std::string cli =
            EnvOr("PARETO_MCMC_CLI", std::string(PROJECT_ROOT_DIR) + "/src/mcmc_cli.py");
        const int timeout = McmcTimeoutSeconds();

        auto res = RunWithTimeout({py, cli, "--cohort", storage.GetPath(cohort_key), "--out",
                                   storage.GetPath(fit_key), "--draws", storage.GetPath(draws_key)},
                                  timeout);
        if (!res.launched) return Unavailable("could not start Python");
        if (res.timed_out) return Unavailable("timed out after " + std::to_string(timeout) + " s");
        if (res.exit_code != 0)
            return Unavailable("sampler exited with code " + std::to_string(res.exit_code));
        if (!storage.Exists(fit_key)) return Unavailable("sampler produced no output");

        std::ifstream in(storage.GetPath(fit_key));
        auto j = nlohmann::json::parse(in);
        McmcFitResult out;
        out.params = ParetoNbdParams{j.at("r").get<double>(), j.at("alpha").get<double>(),
                                     j.at("s").get<double>(), j.at("beta").get<double>()};
        for (double v : {out.params.r, out.params.alpha, out.params.s, out.params.beta}) {
            if (!std::isfinite(v) || v <= 0.0)
                return Unavailable("sampler returned invalid parameters");
        }
        out.posterior = PosteriorSummaryOrNull(j.value("posterior", nlohmann::json(nullptr)));
        out.ok = true;
        if (storage.Exists(draws_key)) {
            out.draws_key = draws_key;
            cleanup.keep_draws();
        }
        return out;
    } catch (const std::exception& e) {
        return Unavailable(std::string("internal error: ") + e.what());
    }
}

}  // namespace pareto_nbd
