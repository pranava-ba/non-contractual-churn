#include <catch2/catch_test_macros.hpp>
#include <chrono>
#include <cstdlib>
#include <limits>
#include <string>
#include <string_view>
#include "pareto_nbd/ingest.hpp"
#include "pareto_nbd/mcmc_fit.hpp"
#include "pareto_nbd/storage.hpp"

namespace {
void SetEnv(const char* k, const std::string& v) {
#ifdef _WIN32
    _putenv_s(k, v.c_str());
#else
    setenv(k, v.c_str(), 1);
#endif
}
pareto_nbd::CustomerFeatures TinyCohort() {
    pareto_nbd::CustomerFeatures c;
    c.customer_id = {"A", "B"};
    c.x = {3, 0};
    c.t_x = {10.5, 0};
    c.T_cal = {20, 20};
    return c;
}
const std::string kFake = std::string(PROJECT_ROOT_DIR) + "/cpp/tests/fixtures/fake_mcmc_cli.py";
void ExpectNoMcmcFiles(pareto_nbd::LocalDiskStorage& storage, const std::string& job) {
    REQUIRE_FALSE(storage.Exists("mcmc/" + job + "_cohort.csv"));
    REQUIRE_FALSE(storage.Exists("mcmc/" + job + "_fit.json"));
    REQUIRE_FALSE(storage.Exists("mcmc/" + job + "_draws.npz"));
}
}  // namespace

TEST_CASE("RunMcmcFit returns posterior-mean params from the CLI", "[mcmc_fit]") {
    SetEnv("PARETO_MCMC_CLI", kFake);
    pareto_nbd::LocalDiskStorage storage("./data/test_mcmc_uploads");
    auto r = pareto_nbd::RunMcmcFit("job-ok", TinyCohort(), storage);
    if (!r.ok && r.note.find("could not start") != std::string::npos) { SKIP("python not launchable"); }
    REQUIRE(r.ok);
    REQUIRE(r.params.r == 0.7);
    REQUIRE(r.params.beta == 13.0);
    REQUIRE(r.posterior["r"]["mean"] == 0.7);
    REQUIRE(r.posterior["beta"]["hi"].get<double>() == 13.0 * 1.2);
    REQUIRE(r.draws_key == "mcmc/job-ok_draws.npz");
    REQUIRE(storage.Exists(r.draws_key));
    // Throwaway intermediates are cleaned up; the draws file is kept on purpose.
    REQUIRE_FALSE(storage.Exists("mcmc/job-ok_cohort.csv"));
    REQUIRE_FALSE(storage.Exists("mcmc/job-ok_fit.json"));
}

TEST_CASE("RunMcmcFit reports a note instead of throwing when the CLI fails", "[mcmc_fit]") {
    SetEnv("PARETO_MCMC_CLI", std::string(PROJECT_ROOT_DIR) + "/cpp/tests/fixtures/does_not_exist.py");
    pareto_nbd::LocalDiskStorage storage("./data/test_mcmc_uploads");
    auto r = pareto_nbd::RunMcmcFit("job-bad", TinyCohort(), storage);
    REQUIRE_FALSE(r.ok);
    REQUIRE(r.note.rfind("High-precision refit unavailable", 0) == 0);
    SetEnv("PARETO_MCMC_CLI", kFake);
    ExpectNoMcmcFiles(storage, "job-bad");
}

TEST_CASE("RunMcmcFit reports a timeout note", "[mcmc_fit]") {
    SetEnv("PARETO_MCMC_CLI", std::string(PROJECT_ROOT_DIR) + "/cpp/tests/fixtures/sleepy_mcmc_cli.py");
    SetEnv("PARETO_MCMC_TIMEOUT_S", "1");
    pareto_nbd::LocalDiskStorage storage("./data/test_mcmc_uploads");
    auto r = pareto_nbd::RunMcmcFit("job-slow", TinyCohort(), storage);
    SetEnv("PARETO_MCMC_TIMEOUT_S", "600");
    SetEnv("PARETO_MCMC_CLI", kFake);
    REQUIRE_FALSE(r.ok);
    REQUIRE(r.note.find("timed out") != std::string::npos);
    ExpectNoMcmcFiles(storage, "job-slow");
}

namespace {
void CheckFailurePath(const char* cli, const std::string& job, const char* note_part) {
    SetEnv("PARETO_MCMC_CLI", std::string(PROJECT_ROOT_DIR) + "/cpp/tests/fixtures/" + cli);
    pareto_nbd::LocalDiskStorage storage("./data/test_mcmc_uploads");
    auto r = pareto_nbd::RunMcmcFit(job, TinyCohort(), storage);
    SetEnv("PARETO_MCMC_CLI", kFake);
    if (r.note.find("could not start") != std::string::npos) { SKIP("python not launchable"); }
    REQUIRE_FALSE(r.ok);
    REQUIRE(r.note.find(note_part) != std::string::npos);
    ExpectNoMcmcFiles(storage, job);
}
}  // namespace

TEST_CASE("RunMcmcFit removes all its files when the CLI exits non-zero", "[mcmc_fit]") {
    CheckFailurePath("failing_mcmc_cli.py", "job-exit", "exited with code");
}

TEST_CASE("RunMcmcFit removes all its files when the CLI writes invalid JSON", "[mcmc_fit]") {
    CheckFailurePath("badjson_mcmc_cli.py", "job-json", "internal error");
}

TEST_CASE("RunMcmcFit removes all its files when the CLI produces no output", "[mcmc_fit]") {
    CheckFailurePath("nooutput_mcmc_cli.py", "job-noout", "produced no output");
}

TEST_CASE("McmcTimeoutSeconds defaults, parses and caps PARETO_MCMC_TIMEOUT_S at 24 h",
          "[mcmc][timeout]") {
    SetEnv("PARETO_MCMC_TIMEOUT_S", "");
    REQUIRE(pareto_nbd::McmcTimeoutSeconds() == 600);
    SetEnv("PARETO_MCMC_TIMEOUT_S", "120");
    REQUIRE(pareto_nbd::McmcTimeoutSeconds() == 120);
    SetEnv("PARETO_MCMC_TIMEOUT_S", "5000000");
    REQUIRE(pareto_nbd::McmcTimeoutSeconds() == 86400);
    SetEnv("PARETO_MCMC_TIMEOUT_S", "99999999999999");  // overflows int in atoi
    REQUIRE(pareto_nbd::McmcTimeoutSeconds() == 86400);
    SetEnv("PARETO_MCMC_TIMEOUT_S", "-4");
    REQUIRE(pareto_nbd::McmcTimeoutSeconds() == 600);
    SetEnv("PARETO_MCMC_TIMEOUT_S", "junk");
    REQUIRE(pareto_nbd::McmcTimeoutSeconds() == 600);
    SetEnv("PARETO_MCMC_TIMEOUT_S", "");
}

TEST_CASE("RunMcmcFit removes all its files when the sampler returns invalid parameters",
          "[mcmc_fit]") {
    CheckFailurePath("invalidparams_mcmc_cli.py", "job-invalid", "invalid parameters");
}

namespace {
// Wraps LocalDiskStorage, but ignores the first `stuck` Remove() calls for the draws file, the way
// Windows refuses to delete a file a just-killed child still holds open.
class StickyDrawsStorage : public pareto_nbd::UploadStorage {
public:
    StickyDrawsStorage(const std::string& root, int stuck) : inner_(root), stuck_(stuck) {}
    void Put(const std::string& key, std::string_view bytes) override { inner_.Put(key, bytes); }
    bool Exists(const std::string& key) override { return inner_.Exists(key); }
    std::string GetPath(const std::string& key) override { return inner_.GetPath(key); }
    void Remove(const std::string& key) override {
        if (key.size() >= 10 && key.compare(key.size() - 10, 10, "_draws.npz") == 0) {
            ++draws_removes;
            if (draws_removes <= stuck_) return;
        }
        inner_.Remove(key);
    }
    int draws_removes = 0;

private:
    pareto_nbd::LocalDiskStorage inner_;
    int stuck_;
};
}  // namespace

TEST_CASE("after a timeout kill the draws file is removed with a bounded retry",
          "[mcmc_fit][timeout]") {
    STATIC_REQUIRE(pareto_nbd::kMcmcRemoveTries == 3);
    STATIC_REQUIRE(pareto_nbd::kMcmcRemoveRetryDelay == std::chrono::milliseconds(100));
    SetEnv("PARETO_MCMC_CLI",
           std::string(PROJECT_ROOT_DIR) + "/cpp/tests/fixtures/sleepy_draws_mcmc_cli.py");
    SetEnv("PARETO_MCMC_TIMEOUT_S", "2");
    struct Restore {
        ~Restore() {
            SetEnv("PARETO_MCMC_TIMEOUT_S", "600");
            SetEnv("PARETO_MCMC_CLI", kFake);
        }
    } restore;

    SECTION("a handle released within the retries: the file is gone") {
        StickyDrawsStorage storage("./data/test_mcmc_uploads", 2);
        auto r = pareto_nbd::RunMcmcFit("job-sticky", TinyCohort(), storage);
        if (r.note.find("could not start") != std::string::npos) { SKIP("python not launchable"); }
        REQUIRE_FALSE(r.ok);
        REQUIRE(r.note.find("timed out") != std::string::npos);
        REQUIRE(storage.draws_removes == 3);
        REQUIRE_FALSE(storage.Exists("mcmc/job-sticky_draws.npz"));
        REQUIRE_FALSE(storage.Exists("mcmc/job-sticky_cohort.csv"));
    }
    SECTION("a handle that is never released: three tries, then cleanup gives up") {
        StickyDrawsStorage storage("./data/test_mcmc_uploads", 1000);
        auto r = pareto_nbd::RunMcmcFit("job-stuck", TinyCohort(), storage);
        const int removes = storage.draws_removes;
        // Leave nothing behind for later runs (before any REQUIRE can end the test).
        pareto_nbd::LocalDiskStorage("./data/test_mcmc_uploads").Remove("mcmc/job-stuck_draws.npz");
        if (r.note.find("could not start") != std::string::npos) { SKIP("python not launchable"); }
        REQUIRE_FALSE(r.ok);
        REQUIRE(removes == 3);
    }
}

namespace {
nlohmann::json GoodPosterior() {
    auto p = [](double m) {
        return nlohmann::json{{"mean", m}, {"sd", m / 10}, {"lo", m * 0.8}, {"hi", m * 1.2}};
    };
    return {{"r", p(0.7)}, {"alpha", p(11.0)}, {"s", p(0.6)}, {"beta", p(13.0)}};
}
}  // namespace

TEST_CASE("PosteriorSummaryOrNull passes a well-formed summary and drops extra keys",
          "[mcmc_fit][posterior]") {
    nlohmann::json good = GoodPosterior();
    good["extra"] = 1;
    good["r"]["junk"] = "x";
    auto out = pareto_nbd::PosteriorSummaryOrNull(good);
    REQUIRE(out.is_object());
    REQUIRE(out.size() == 4);
    REQUIRE(out["r"].size() == 4);
    REQUIRE(out["alpha"]["sd"].get<double>() == 1.1);
}

TEST_CASE("PosteriorSummaryOrNull is null for anything malformed", "[mcmc_fit][posterior]") {
    REQUIRE(pareto_nbd::PosteriorSummaryOrNull(nullptr).is_null());
    REQUIRE(pareto_nbd::PosteriorSummaryOrNull(nlohmann::json::array()).is_null());
    REQUIRE(pareto_nbd::PosteriorSummaryOrNull("text").is_null());

    auto missing_param = GoodPosterior();
    missing_param.erase("s");
    REQUIRE(pareto_nbd::PosteriorSummaryOrNull(missing_param).is_null());

    auto missing_field = GoodPosterior();
    missing_field["r"].erase("hi");
    REQUIRE(pareto_nbd::PosteriorSummaryOrNull(missing_field).is_null());

    auto text_number = GoodPosterior();
    text_number["alpha"]["mean"] = "11";
    REQUIRE(pareto_nbd::PosteriorSummaryOrNull(text_number).is_null());

    auto not_object = GoodPosterior();
    not_object["beta"] = 5;
    REQUIRE(pareto_nbd::PosteriorSummaryOrNull(not_object).is_null());

    auto nonpositive_mean = GoodPosterior();
    nonpositive_mean["r"]["mean"] = 0.0;
    REQUIRE(pareto_nbd::PosteriorSummaryOrNull(nonpositive_mean).is_null());

    auto negative_sd = GoodPosterior();
    negative_sd["r"]["sd"] = -0.1;
    REQUIRE(pareto_nbd::PosteriorSummaryOrNull(negative_sd).is_null());

    auto inverted = GoodPosterior();
    inverted["s"]["lo"] = 5.0;  // lo above hi
    REQUIRE(pareto_nbd::PosteriorSummaryOrNull(inverted).is_null());

    auto zero_lo = GoodPosterior();
    zero_lo["s"]["lo"] = 0.0;
    REQUIRE(pareto_nbd::PosteriorSummaryOrNull(zero_lo).is_null());

    auto non_finite = GoodPosterior();
    non_finite["r"]["hi"] = std::numeric_limits<double>::infinity();  // serialises as null
    REQUIRE(pareto_nbd::PosteriorSummaryOrNull(non_finite).is_null());
}
