#include "pareto_nbd/worker.hpp"

#include "pareto_nbd/amortized_model.hpp"
#include "pareto_nbd/clv.hpp"
#include "pareto_nbd/fit_policy.hpp"
#include "pareto_nbd/mcmc_fit.hpp"
#include "pareto_nbd/cohort_features.hpp"
#include "pareto_nbd/db.hpp"
#include "pareto_nbd/forecast.hpp"
#include "pareto_nbd/ingest.hpp"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <atomic>
#include <charconv>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <future>
#include <iostream>
#include <memory>
#include <mutex>
#include <optional>
#include <stdexcept>

namespace pareto_nbd {
namespace {

// Forecast horizon for E[repeat purchases in (T, T+horizon]]. Not yet job-configurable --
// this is a single hardcoded default for this phase. 26 weeks (~half a year) is a
// reasonable general-purpose planning horizon and matches the horizon used throughout
// models/forecast_golden.json's non-degenerate cases. A later phase is expected to make
// this a per-job parameter (e.g. supplied on upload) rather than a library-wide constant.
constexpr double kForecastHorizonWeeks = 26.0;

// Seed of the interval simulations (ComputeCountIntervals' default).
constexpr uint64_t kIntervalSeed = 12345;

// How many AmortizedModel instances ProcessOneJob has loaded in this process (test hook).
std::atomic<uint64_t> g_amortized_model_loads{0};

// Parses a whole decimal integer (the entire string, optional leading '-'). nullopt for
// nullptr, "", trailing junk ("3x", "2.5") or out-of-range input.
std::optional<long long> ParseWholeNumber(const char* v) {
    if (v == nullptr || *v == '\0') return std::nullopt;
    const char* end = v + std::strlen(v);
    long long out = 0;
    auto [ptr, ec] = std::from_chars(v, end, out);
    if (ec != std::errc() || ptr != end) return std::nullopt;
    return out;
}

// An env var holding a whole number of seconds in [1, max]; `fallback` otherwise.
int EnvSeconds(const char* name, int fallback, int max) {
    auto n = ParseWholeNumber(std::getenv(name));
    if (!n || *n < 1 || *n > max) return fallback;
    return static_cast<int>(*n);
}

int ParseLaneCount(const char* value, int fallback) {
    auto n = ParseWholeNumber(value);
    if (!n) return fallback;
    return static_cast<int>((std::min)(16LL, (std::max)(1LL, *n)));
}

// Best-effort: marking a job failed can itself fail -- e.g. job_id isn't even a syntactically
// valid UUID (a malformed id pushed onto the queue makes the ::uuid cast throw), or the DB
// connection is the very thing that broke. Either way, the failure is logged and swallowed
// here: ProcessOneJob's contract is that it never throws, and a worker process that exits
// over one bad job stops processing every other job too. The wait is bounded (MarkJobFailed),
// so a stalled database cannot hold the lane thread forever either. Only a job this worker
// still holds ('running') is marked: a job the reaper already failed keeps the reaper's reason.
void MarkFailedBestEffort(drogon::orm::DbClientPtr db, const std::string& job_id,
                          const std::string& reason) noexcept {
    (void)MarkJobFailed(std::move(db), job_id, reason);
}

// Refreshes jobs.heartbeat_at every interval while a job is being processed, from its own
// thread. Each beat is fired asynchronously and never waited on, so the thread never blocks on
// the database: Stop() (and the destructor) returns promptly even while the job's own
// transaction holds the only pooled connection. A beat only touches a job that is still
// 'running', so a late beat can never revive a finished or reaped job.
class JobHeartbeat {
public:
    JobHeartbeat(drogon::orm::DbClientPtr db, std::string job_id, int interval_seconds)
        : db_(std::move(db)), job_id_(std::move(job_id)), interval_(interval_seconds) {
        thread_ = std::thread([this] { Run(); });
    }
    JobHeartbeat(const JobHeartbeat&) = delete;
    JobHeartbeat& operator=(const JobHeartbeat&) = delete;
    ~JobHeartbeat() { Stop(); }

    // Idempotent; after it returns no further beat is sent.
    void Stop() noexcept {
        {
            std::lock_guard<std::mutex> lock(mutex_);
            stop_ = true;
        }
        cv_.notify_all();
        if (thread_.joinable()) thread_.join();
    }

private:
    // The whole body is guarded: nothing may escape a std::thread (that calls std::terminate).
    // Handlers only call LogLine inside their own try, since building a message can throw too.
    void Run() noexcept {
        try {
            std::unique_lock<std::mutex> lock(mutex_);
            while (!cv_.wait_for(lock, interval_, [this] { return stop_; })) {
                try {
                    const std::string id = job_id_;
                    db_->execSqlAsync(
                        "UPDATE jobs SET heartbeat_at = now() "
                        "WHERE id = $1::uuid AND status = 'running'",
                        [](const drogon::orm::Result&) {},
                        // Runs on Drogon's loop thread: must not throw either.
                        [id](const drogon::orm::DrogonDbException& e) {
                            try {
                                LogLine("worker: heartbeat for job '" + id +
                                        "' failed: " + e.base().what());
                            } catch (...) {
                            }
                        },
                        id);
                } catch (...) {
                    try {
                        LogLine("worker: heartbeat for job '" + job_id_ + "' could not be sent");
                    } catch (...) {
                    }
                }
            }
        } catch (...) {
            // A failing wait/lock (std::system_error) ends the heartbeat, never the process. The
            // job then simply stops beating and the reaper judges it by its last beat.
        }
    }

    drogon::orm::DbClientPtr db_;
    std::string job_id_;
    std::chrono::seconds interval_;
    std::mutex mutex_;
    std::condition_variable cv_;
    bool stop_ = false;
    std::thread thread_;
};

// Thrown inside the result transaction when the job is no longer 'running' (the reaper failed
// it while this worker was still busy): the transaction rolls back, so the job keeps no results.
class JobNoLongerRunning : public std::runtime_error {
public:
    using std::runtime_error::runtime_error;
};

// Thrown when COMMIT was sent but its outcome never came back in time: the results may or may
// not have been saved. ProcessOneJob only marks the job failed if it is still 'running' (an
// uncommitted transaction left it so); a job that did commit is already 'done' and kept.
class CommitResultUnknown : public std::runtime_error {
public:
    using std::runtime_error::runtime_error;
};

// A Postgres array literal ({"a","b"}) of v[begin, end), every element quoted with '"' and '\'
// escaped, bound as one text parameter and cast to text[] in SQL.
std::string PgTextArray(const std::vector<std::string>& v, size_t begin, size_t end) {
    std::string out = "{";
    for (size_t i = begin; i < end; ++i) {
        if (i > begin) out.push_back(',');
        out.push_back('"');
        for (char c : v[i]) {
            if (c == '"' || c == '\\') out.push_back('\\');
            out.push_back(c);
        }
        out.push_back('"');
    }
    out.push_back('}');
    return out;
}

// A float8[] literal of one ForecastRow field. Shortest round-trip formatting, so every value
// arrives in Postgres bit-for-bit identical to the double the per-row binary binding used to send.
std::string PgFloatArray(const std::vector<ForecastRow>& rows, double ForecastRow::*field,
                         size_t begin, size_t end) {
    std::string out = "{";
    char buf[64];
    for (size_t i = begin; i < end; ++i) {
        if (i > begin) out.push_back(',');
        const double value = rows[i].*field;
        if (std::isnan(value)) {
            out += "NaN";
        } else if (std::isinf(value)) {
            out += value > 0 ? "Infinity" : "-Infinity";
        } else {
            auto [ptr, ec] = std::to_chars(buf, buf + sizeof(buf), value);
            if (ec != std::errc()) throw std::runtime_error("could not format a result value");
            out.append(buf, ptr);
        }
    }
    out.push_back('}');
    return out;
}

std::string PgQualityArray(const std::vector<ForecastRow>& rows, size_t begin, size_t end) {
    std::vector<std::string> q;
    q.reserve(end - begin);
    for (size_t i = begin; i < end; ++i) q.push_back(rows[i].data_quality);
    return PgTextArray(q, 0, q.size());
}

// One round trip per chunk: upsert the chunk's customers (RETURNING their ids) and insert their
// forecast_results joined on the external id. $1 business, $2 job, $3 external ids, $4 the shared
// model_params, $5-$9 the numeric columns, $10 data_quality -- arrays aligned by position.
// NO-DEADLOCK DEPENDENCY: the upsert row-locks existing customers rows in array order, and the
// array is in ingest's order (ingest.cpp SortByCustomerThenDate sorts by customer_id, byte-wise
// ascending), chunked in that order inside one transaction. Two concurrent jobs whose cohorts
// overlap therefore lock their shared customers in the same order and cannot deadlock. Keep the
// rows sorted by external customer id if ingest or the chunking ever changes.
constexpr const char* kWriteChunkSql =
    "WITH up AS ("
    " INSERT INTO customers (business_id, external_customer_id, first_seen_job_id)"
    " SELECT $1::uuid, ext, $2::uuid FROM unnest($3::text[]) AS ext"
    " ON CONFLICT (business_id, external_customer_id)"
    " DO UPDATE SET external_customer_id = EXCLUDED.external_customer_id"
    " RETURNING external_customer_id, id) "
    "INSERT INTO forecast_results (job_id, customer_id, external_customer_id, expected_purchases,"
    " p_alive, clv_point, clv_lower, clv_upper, model_params, data_quality) "
    "SELECT $2::uuid, up.id, up.external_customer_id, u.ep, u.pa, u.cp, u.cl, u.cu, $4::jsonb,"
    " u.dq "
    "FROM unnest($3::text[], $5::float8[], $6::float8[], $7::float8[], $8::float8[],"
    " $9::float8[], $10::text[]) AS u(ext, ep, pa, cp, cl, cu, dq) "
    "JOIN up ON up.external_customer_id = u.ext "
    "ON CONFLICT (job_id, customer_id) DO NOTHING";

// Writes a computed cohort forecast for job_id inside one transaction, kResultWriteChunkSize
// customers per statement. `before_commit` (optional) runs inside the same transaction after the
// last chunk; if it or any chunk throws, everything is rolled back and the exception propagates.
// Returns only once the COMMIT is acknowledged.
void WriteCohortForecast(const std::string& job_id, drogon::orm::DbClientPtr db,
                         const CustomerFeatures& cohort, const CohortForecast& forecast,
                         const std::function<void(drogon::orm::DbClient&)>& before_commit) {
    const size_t n = cohort.customer_id.size();
    if (forecast.rows.size() != n) {
        throw std::logic_error("forecast rows do not match the cohort");
    }
    auto trans = db->newTransaction();
    auto committed = std::make_shared<std::promise<bool>>();
    auto commit_result = committed->get_future();
    trans->setCommitCallback([committed](bool ok) { committed->set_value(ok); });
    try {
        for (size_t begin = 0; begin < n; begin += kResultWriteChunkSize) {
            const size_t end = (std::min)(n, begin + kResultWriteChunkSize);
            const auto& rows = forecast.rows;
            trans->execSqlSync(kWriteChunkSql, kDefaultBusinessId, job_id,
                               PgTextArray(cohort.customer_id, begin, end),
                               forecast.model_params_json,
                               PgFloatArray(rows, &ForecastRow::expected_purchases, begin, end),
                               PgFloatArray(rows, &ForecastRow::p_alive, begin, end),
                               PgFloatArray(rows, &ForecastRow::clv_point, begin, end),
                               PgFloatArray(rows, &ForecastRow::clv_lower, begin, end),
                               PgFloatArray(rows, &ForecastRow::clv_upper, begin, end),
                               PgQualityArray(rows, begin, end));
        }
        if (before_commit) before_commit(*trans);
    } catch (...) {
        trans->rollback();
        throw;
    }
    trans.reset();  // the last reference: Drogon sends COMMIT now
    if (commit_result.wait_for(std::chrono::minutes(5)) != std::future_status::ready) {
        throw CommitResultUnknown(
            "commit result unknown: no confirmation within 5 minutes that the forecast results "
            "were saved");
    }
    if (!commit_result.get()) {
        throw std::runtime_error("could not commit the forecast results");
    }
}

// `retention_mode` receives the claimed job's retention_mode ("" when nothing was claimed).
void ProcessOneJobUnguarded(const std::string& job_id, drogon::orm::DbClientPtr db,
                            UploadStorage& storage, std::string& retention_mode);

}  // namespace

int HeartbeatIntervalSeconds() { return EnvSeconds("PARETO_HEARTBEAT_S", kHeartbeatSeconds, 3600); }

int JobLeaseSeconds() { return EnvSeconds("PARETO_JOB_LEASE_S", kJobLeaseSeconds, 86400); }

int RequeueAfterSeconds() {
    return EnvSeconds("PARETO_REQUEUE_AFTER_S", kRequeueAfterSeconds, 86400);
}

uint64_t AmortizedModelLoadCount() { return g_amortized_model_loads.load(); }

bool MarkJobFailed(drogon::orm::DbClientPtr db, const std::string& job_id,
                   const std::string& reason, std::chrono::milliseconds wait) noexcept {
    try {
        // Asynchronous with a bounded wait: a lock held on the row, or a database that stopped
        // answering, must not park the calling lane thread forever. The promise is
        // shared_ptr-owned, so a reply that arrives after the wait gave up is harmless. Giving up
        // does not cancel the UPDATE: it keeps its pooled DB connection until the row lock clears.
        auto done = std::make_shared<std::promise<std::string>>();  // "" = success
        auto result = done->get_future();
        // files_expire_at in the same statement: a 'delete' job's upload is due at once.
        db->execSqlAsync(
            "UPDATE jobs SET status = 'failed', error_reason = $2, completed_at = now(), "
            "files_expire_at = " + FilesExpireAtSql("now()") + " "
            "WHERE id = $1::uuid AND status = 'running'",
            [done](const drogon::orm::Result&) {
                try {
                    done->set_value(std::string());
                } catch (...) {
                }
            },
            [done](const drogon::orm::DrogonDbException& e) {
                try {
                    const std::string what = e.base().what();
                    done->set_value(what.empty() ? std::string("database error") : what);
                } catch (...) {
                }
            },
            job_id, reason);
        if (result.wait_for(wait) != std::future_status::ready) {
            LogLine("worker: could not mark job '" + job_id + "' failed within " +
                    std::to_string(wait.count()) +
                    " ms (database busy or unreachable); original failure: " + reason);
            return false;
        }
        const std::string error = result.get();
        if (!error.empty()) {
            LogLine("worker: could not mark job '" + job_id + "' failed (" + error +
                    "); original failure: " + reason);
            return false;
        }
        return true;
    } catch (const std::exception& e) {
        LogLine("worker: could not mark job '" + job_id + "' failed (" + e.what() +
                "); original failure: " + reason);
    } catch (...) {
        LogLine("worker: could not mark job '" + job_id +
                "' failed (unknown error); original failure: " + reason);
    }
    return false;
}

void LogLine(const std::string& line) noexcept {
    static std::mutex log_mutex;
    try {
        std::lock_guard<std::mutex> lock(log_mutex);
        std::cerr << line << '\n';
        std::cerr.flush();
    } catch (...) {
    }
}

LaneCounts ParseLaneCounts(const char* fast_value, const char* slow_value) {
    const LaneCounts defaults;
    return {ParseLaneCount(fast_value, defaults.fast), ParseLaneCount(slow_value, defaults.slow)};
}

CohortForecast ComputeCohortForecast(const CustomerFeatures& cohort, const ParetoNbdParams& params,
                                     const CountIntervals* intervals,
                                     const std::vector<double>* alive) {
    // A precomputed P(alive) of the wrong length is ignored (computed here instead).
    if (alive != nullptr && alive->size() != cohort.customer_id.size()) alive = nullptr;
    // Checked ONCE per cohort, not per customer. alpha/beta are population-level
    // parameters (identical for every customer in this cohort); t_x=0 is the
    // hardest-to-converge case for the hypergeometric series inside p_alive, and every
    // customer with x==0 repeat purchases has t_x==0 (no repeat purchase means no
    // recency beyond the first). If this is true, every x==0 customer in the cohort
    // would independently burn the full ~1e6-iteration series cap before throwing
    // ForecastOverflowError -- up to 1-2 hours of wasted compute at 1M customers for an
    // extreme alpha/beta ratio. Checking once here and skipping the full p_alive call
    // for those customers directly avoids that cost entirely. See forecast.hpp's
    // WouldOverflow doc for why this is a sound (never-false-negative) pre-filter.
    const bool zero_repeat_would_overflow = WouldOverflow(params, /*t_x=*/0.0);

    GammaGammaParams gg{};
    std::vector<double> nu;
    bool have_clv = false;
    if (cohort.has_monetary) {
        try {
            gg = fit_gamma_gamma(cohort.x, cohort.m_bar);
            nu = posterior_mean_nu(cohort.x, cohort.m_bar, gg);
            have_clv = true;
        } catch (const std::exception&) {
            // A cohort with no x>0 customers at all can't fit Gamma-Gamma (see clv.hpp)
            // -- per spec §6 this is a per-row/per-cohort limitation, not a hard job
            // failure: fall through and write purchase/P(alive) forecasts without a CLV
            // figure.
        }
    }

    CohortForecast out;
    nlohmann::json model_params{{"r", params.r}, {"alpha", params.alpha},
                                 {"s", params.s}, {"beta", params.beta}};
    if (have_clv) {
        model_params["gamma_gamma"] = {{"p", gg.p}, {"q", gg.q}, {"v", gg.v}};
    }
    out.model_params_json = model_params.dump();
    out.has_clv = have_clv;
    out.rows.reserve(cohort.customer_id.size());

    for (size_t i = 0; i < cohort.customer_id.size(); ++i) {
        // p_alive and expected_purchases are the real closed-form Pareto/NBD quantities
        // (forecast.hpp, Task 6b, independently verified to ~1e-12 relative accuracy). A
        // customer can still fail to score if this particular (alpha, beta, t_x)
        // combination is beyond the fast series path's reach (ForecastOverflowError) -- a
        // genuine NUMERICAL failure where the closed-form math cannot be evaluated. Per
        // Task 10 / spec §6, every customer still gets exactly one forecast_results row:
        // this case is flagged 'forecast_unavailable' with placeholder 0.0 figures (never
        // fabricated/meaningful numbers -- data_quality is the signal to ignore them)
        // rather than silently omitting the row. This is distinct from the
        // 'insufficient_history' flag below, which is a STATISTICAL data-sufficiency
        // signal for x==0 customers whose forecast CAN be computed.
        double p_alive_value = 0.0;
        double expected_purchases_value = 0.0;
        bool scored = false;
        if (alive != nullptr) {
            // Precomputed by the caller with the same rule (AliveProbabilities): NaN marks a
            // customer whose forecast is unavailable.
            if (!std::isnan((*alive)[i])) {
                try {
                    p_alive_value = (*alive)[i];
                    expected_purchases_value =
                        expected_purchases(params, cohort.x[i], cohort.t_x[i], cohort.T_cal[i],
                                           kForecastHorizonWeeks, p_alive_value);
                    scored = true;
                } catch (const ForecastOverflowError&) {
                }
            }
        } else if (cohort.x[i] == 0.0 && zero_repeat_would_overflow) {
            // Pre-filtered: this customer is known (via the single cohort-level check
            // above) to overflow without paying the full series cap individually.
        } else {
            try {
                p_alive_value = p_alive(params, cohort.x[i], cohort.t_x[i], cohort.T_cal[i]);
                expected_purchases_value =
                    expected_purchases(params, cohort.x[i], cohort.t_x[i], cohort.T_cal[i],
                                       kForecastHorizonWeeks, p_alive_value);
                scored = true;
            } catch (const ForecastOverflowError&) {
                // Same documented, intentional 'forecast_unavailable' flag as the
                // pre-filtered branch above.
            }
        }

        // data_quality: 'ok' for a normal, fully-scored forecast; 'insufficient_history'
        // for a scored-but-low-confidence x==0 (single-transaction) customer per spec §6;
        // 'forecast_unavailable' when the closed-form math itself could not be evaluated
        // (ForecastOverflowError, including the cohort-level pre-filtered case above) --
        // no real forecast numbers exist for this customer, so p_alive/expected_purchases/
        // clv_point are 0.0 placeholders, not real figures.
        std::string data_quality;
        if (!scored) {
            data_quality = "forecast_unavailable";
            p_alive_value = 0.0;
            expected_purchases_value = 0.0;
        } else if (cohort.x[i] == 0.0) {
            data_quality = "insufficient_history";
        } else {
            data_quality = "ok";
        }

        // A repeat customer whose mean spend is <= 0 (refund-heavy) was excluded from the
        // Gamma-Gamma fit, yet posterior_mean_nu would still return a (possibly negative) number
        // for it from the raw m_bar. Never use that number: placeholders and 'clv_unavailable'.
        const bool non_positive_spend =
            have_clv && cohort.x[i] > 0.0 && !(cohort.m_bar[i] > 0.0);

        double clv_point =
            (scored && have_clv && !non_positive_spend) ? nu[i] * expected_purchases_value : 0.0;
        // Without an interval (mode none, or it could not be computed) lower/upper collapse to
        // the point. Otherwise the range is the count band scaled by the posterior-mean spend nu,
        // widened to contain the point estimate (E[N] can sit above a skewed count's upper
        // quantile).
        double clv_lower = clv_point;
        double clv_upper = clv_point;
        if (scored && have_clv && !non_positive_spend && intervals != nullptr &&
            intervals->method != IntervalMethod::None) {
            clv_lower = (std::min)(nu[i] * intervals->lower[i], clv_point);
            clv_upper = (std::max)(nu[i] * intervals->upper[i], clv_point);
        }

        // posterior_mean_nu returns NaN when the fitted Gamma-Gamma posterior shape is <= 1
        // (q <= 1 for an x==0 customer, p*x+q <= 1 for an x>0 one -- the Inverse-Gamma mean
        // is undefined there, see clv.hpp). NaN must never reach forecast_results: Postgres
        // accepts it into DOUBLE PRECISION, after which it serializes as JSON null (breaking
        // clients reading a number) and as the literal "nan" in the CSV export. Write 0.0
        // placeholders instead and flag the row 'clv_unavailable' -- but only when it would
        // otherwise be 'ok': 'insufficient_history'/'forecast_unavailable' are more specific
        // reasons (and already tell the client not to trust the row), so they are kept.
        if (non_positive_spend || !std::isfinite(clv_point) || !std::isfinite(clv_lower) ||
            !std::isfinite(clv_upper)) {
            clv_point = 0.0;
            clv_lower = 0.0;
            clv_upper = 0.0;
            if (data_quality == "ok") {
                data_quality = "clv_unavailable";
            }
        }

        out.rows.push_back({expected_purchases_value, p_alive_value, clv_point, clv_lower,
                            clv_upper, std::move(data_quality)});
    }
    return out;
}

void ScoreCohortAndWriteResults(const std::string& job_id, drogon::orm::DbClientPtr db,
                                 const CustomerFeatures& cohort, const ParetoNbdParams& params,
                                 const CountIntervals* intervals) {
    WriteCohortForecast(job_id, db, cohort, ComputeCohortForecast(cohort, params, intervals),
                        nullptr);
}

void ProcessOneJob(const std::string& job_id, drogon::orm::DbClientPtr db, UploadStorage& storage) {
    if (!db) {
        LogLine("worker: no database client, cannot process job '" + job_id + "'");
        return;
    }
    // EVERY step -- the claim, ingestion, model load/inference, forecasting, CLV and the
    // Postgres writes -- runs inside this one try/catch. A malformed job id on the queue
    // (::uuid cast error) must never escape and kill the whole worker process. Per spec Sec6 an
    // unexpected exception marks the job failed with a reason (best-effort -- see
    // MarkFailedBestEffort), never crashes the worker. The heartbeat (a local of
    // ProcessOneJobUnguarded) is already stopped and joined when a handler below runs.
    std::string retention_mode;
    try {
    try {
        ProcessOneJobUnguarded(job_id, db, storage, retention_mode);
    } catch (const CommitResultUnknown& e) {
        LogLine("worker: job '" + job_id + "': " + e.what() +
                "; marking it failed only if it is still running");
        MarkFailedBestEffort(db, job_id,
                             "the worker could not confirm the results were saved, please resubmit");
    } catch (const std::exception& e) {
        LogLine("worker: job '" + job_id + "' failed: " + e.what());
        MarkFailedBestEffort(db, job_id, e.what());
    } catch (...) {
        LogLine("worker: job '" + job_id + "' failed with a non-standard exception");
        MarkFailedBestEffort(db, job_id, "internal error");
    }
    // retention=delete: the files go as soon as the job has ended, done or failed. Only after
    // the done flip (or the failure) committed: ReleaseJobFiles touches only a done/failed job,
    // so a job still 'running' here (its failure could not be recorded) keeps its files until
    // the reaper ends it and the retention sweep deletes them. A deletion that fails is logged
    // and never fails the job: files_deleted_at stays NULL and the sweep retries.
    if (retention_mode == "delete") (void)ReleaseJobFiles(db, storage, job_id);
    } catch (...) {
        // Only reachable if a handler above could not even build its log message (out of
        // memory): the never-throws contract still holds.
    }
}

namespace {

void ProcessOneJobUnguarded(const std::string& job_id, drogon::orm::DbClientPtr db,
                            UploadStorage& storage, std::string& retention_mode) {
    // Atomic claim: only a 'queued' job flips to 'running'. A duplicate delivery of the same id,
    // a job the API already marked failed (e.g. a late RPUSH after an enqueue timeout), a job
    // another lane is running, or a finished one all come back empty and are left untouched.
    auto job_rows = db->execSqlSync(
        "UPDATE jobs SET status = 'running', started_at = now(), heartbeat_at = now() "
        "WHERE id = $1::uuid AND status = 'queued' "
        "RETURNING upload_path, fit_mode, interval_mode, retention_mode",
        job_id);
    if (job_rows.empty()) {
        LogLine("worker: job '" + job_id +
                "' is not queued (unknown, already claimed, finished or failed), skipping");
        return;
    }
    retention_mode = job_rows[0]["retention_mode"].as<std::string>();
    JobHeartbeat heartbeat(db, job_id, HeartbeatIntervalSeconds());

    std::string csv_path = storage.GetPath(job_rows[0]["upload_path"].as<std::string>());
    const FitMode mode =
        ParseFitMode(job_rows[0]["fit_mode"].as<std::string>()).value_or(FitMode::Auto);
    const IntervalMode interval_mode =
        ParseIntervalMode(job_rows[0]["interval_mode"].as<std::string>()).value_or(IntervalMode::Auto);

    CustomerFeatures cohort;
    try {
        cohort = ingest_csv(csv_path);
    } catch (const IngestError& e) {
        // A bad upload is an expected, user-facing failure -- recorded with ingest's own
        // message. Anything else thrown from here on propagates to ProcessOneJob's catch-all.
        heartbeat.Stop();
        MarkFailedBestEffort(db, job_id, e.what());
        return;
    }

    FitDecision decision = ChooseFitMethod(mode, cohort.x.size());
    std::string fit_method = "amortized";
    std::string fit_note = decision.note;
    std::string draws_key;
    std::string posterior_json;  // "" -> NULL: only an MCMC fit has one
    ParetoNbdParams params{};
    bool have_params = false;

    // The ONNX session is loaded at most once per job, on first use (an MCMC job whose
    // intervals are skipped never needs it), and shared by the cohort fit and the interval
    // backtest's calibration fit.
    const auto model = std::make_shared<std::unique_ptr<AmortizedModel>>();
    const ParamFitter fit_amortized = [model](const CustomerFeatures& c) {
        if (!*model) {
            // PARETO_MODELS_DIR lets a packaged install keep the models next to its binaries
            // (the compile-time directory is the source tree of the machine that built it).
            const char* env_dir = std::getenv("PARETO_MODELS_DIR");
            const std::string dir =
                (env_dir != nullptr && *env_dir != '\0') ? env_dir : PROJECT_MODELS_DIR;
            *model = std::make_unique<AmortizedModel>(dir + "/amortizer_mlp.onnx",
                                                      dir + "/amortizer_scalers.json");
            g_amortized_model_loads.fetch_add(1);
        }
        auto a = (*model)->predict(cohort_features(c.x, c.t_x, c.T_cal));
        return ParetoNbdParams{a.r, a.alpha, a.s, a.beta};
    };

    if (decision.method == FitMethod::Mcmc) {
        // Optional high-precision path (spec phase 6). Any failure degrades to the amortized
        // fit with a user-facing note -- MCMC must never fail a job.
        McmcFitResult mcmc = RunMcmcFit(job_id, cohort, storage);
        if (mcmc.ok) {
            params = mcmc.params;
            have_params = true;
            fit_method = "mcmc";
            draws_key = mcmc.draws_key;
            if (!mcmc.posterior.is_null()) posterior_json = mcmc.posterior.dump();
        } else {
            fit_note = mcmc.note;
        }
    }
    if (!have_params) {
        params = fit_amortized(cohort);
    }

    // Intervals only make sense for a CLV figure: skip them (and their simulations) when the
    // cohort has no monetary column, or when the spend model cannot be fitted.
    IntervalMode effective_mode = interval_mode;
    std::string no_clv_note;
    if (!cohort.has_monetary) {
        effective_mode = IntervalMode::None;
    } else if (effective_mode != IntervalMode::None) {
        try {
            (void)fit_gamma_gamma(cohort.x, cohort.m_bar);
        } catch (const std::exception&) {
            effective_mode = IntervalMode::None;
            no_clv_note = "No CLV figures (spend model could not be fitted) - no CLV range.";
        }
    }
    // P(alive) for the final cohort is evaluated once and shared by the interval simulation
    // and the scoring below (the backtest's calibration cohort computes its own).
    const std::vector<double> alive = AliveProbabilities(params, cohort);
    CountIntervals intervals =
        ComputeCountIntervals(effective_mode, csv_path, cohort, params, fit_amortized,
                              kForecastHorizonWeeks, kIntervalSeed, &alive);
    if (!no_clv_note.empty()) intervals.note = no_clv_note;

    const CohortForecast forecast = ComputeCohortForecast(cohort, params, &intervals, &alive);
    // The backtest's PIT summary (calibration diagnostic), "" -> NULL when the backtest did not
    // run. Only a conformal result carries one.
    const std::string pit_json = PitSummaryJson(intervals.pit);
    // The results and the 'done' flip commit together, and only if this worker still holds the
    // job: if the reaper failed it meanwhile, the transaction rolls back and nothing is kept.
    WriteCohortForecast(job_id, db, cohort, forecast, [&](drogon::orm::DbClient& tx) {
        heartbeat.Stop();
        auto updated = tx.execSqlSync(
            // clock_timestamp(), not now(): now() is the transaction's start, before the chunks
            // were written, while a heartbeat during the write would carry a later time. Read
            // once (t.ts), so files_expire_at is computed from exactly the stored completed_at.
            "UPDATE jobs SET status = 'done', completed_at = t.ts, fit_method = $2, "
            "fit_note = NULLIF($3, ''), mcmc_draws_path = NULLIF($4, ''), "
            "interval_method = NULLIF($5, ''), interval_note = NULLIF($6, ''), has_clv = $7, "
            "pit_summary = NULLIF($8, '')::jsonb, param_summary = NULLIF($9, '')::jsonb, "
            // When the files are due (retention), in the same statement as the done flip.
            "files_expire_at = " + FilesExpireAtSql("t.ts") + " "
            "FROM (SELECT clock_timestamp() AS ts) t "
            "WHERE id = $1::uuid AND status = 'running'",
            job_id, fit_method, fit_note, draws_key, ToString(intervals.method), intervals.note,
            forecast.has_clv, pit_json, posterior_json);
        if (updated.affectedRows() == 0) {
            throw JobNoLongerRunning("job is no longer running (reaped after its lease expired); "
                                     "results discarded");
        }
    });
}

}  // namespace

std::string PitSummaryJson(const std::optional<PitSummary>& pit) {
    if (!pit) return "";
    return nlohmann::json{{"bins", pit->bins},
                          {"n", pit->n},
                          {"ks", pit->ks},
                          {"ks_critical_5pct", pit->ks_critical_5pct}}
        .dump();
}

int ReapStaleJobs(drogon::orm::DbClientPtr db, int lease_seconds) {
    // One statement: the status flip and the cleanup of any partial results happen together.
    // GREATEST ignores NULLs, so a job that has not beaten yet is judged by started_at, and a
    // job is never reaped before it is at least a lease old.
    auto r = db->execSqlSync(
        "WITH reaped AS ("
        " UPDATE jobs SET status = 'failed', error_reason = $2, completed_at = now(),"
        " files_expire_at = " + FilesExpireAtSql("now()") +
        " WHERE status = 'running'"
        " AND COALESCE(GREATEST(heartbeat_at, started_at), created_at)"
        "     < now() - $1::int * interval '1 second'"
        " RETURNING id), "
        "cleared AS (DELETE FROM forecast_results WHERE job_id IN (SELECT id FROM reaped)) "
        "SELECT count(*)::int AS n FROM reaped",
        lease_seconds, kWorkerInterruptedReason);
    return r[0]["n"].as<int>();
}

int RequeueLostJobs(drogon::orm::DbClientPtr db, drogon::nosql::RedisClientPtr redis,
                    const std::string& fast_queue_key, const std::string& slow_queue_key,
                    int after_seconds, size_t limit) {
    RequeueOptions options;
    options.limit = limit;
    return RequeueLostJobs(std::move(db), std::move(redis), fast_queue_key, slow_queue_key,
                           after_seconds, options);
}

int RequeueLostJobs(drogon::orm::DbClientPtr db, drogon::nosql::RedisClientPtr redis,
                    const std::string& fast_queue_key, const std::string& slow_queue_key,
                    int after_seconds, const RequeueOptions& options) {
    if (!redis) return 0;
    std::string only = "{";
    for (size_t i = 0; i < options.only_job_ids.size(); ++i) {
        if (i > 0) only += ',';
        only += options.only_job_ids[i];
    }
    only += '}';
    auto rows = db->execSqlSync(
        "SELECT id::text AS id, fit_mode, n_customers FROM jobs "
        "WHERE status = 'queued' AND created_at < now() - $1::int * interval '1 second' "
        "AND (requeued_at IS NULL OR requeued_at < now() - $1::int * interval '1 second') "
        "AND (cardinality($3::uuid[]) = 0 OR id = ANY($3::uuid[])) "
        "ORDER BY created_at, id LIMIT $2::bigint",
        after_seconds, static_cast<int64_t>(options.limit), only);
    const QueueProbe probe =
        options.probe ? options.probe
                      : QueueProbe([&redis](const std::string& id, const std::string& key) {
                            return IsInQueue(redis, id, key);
                        });
    int pushed = 0;
    for (const auto& row : rows) {
        if (options.stop != nullptr && options.stop->load()) break;
        const std::string id = row["id"].as<std::string>();
        // Waiting on either list already: a worker will get to it. Unknown means Redis is
        // timing out or failing: end the sweep (the next one retries) rather than spend up to
        // two more timeouts on every remaining row.
        const auto on_fast = probe(id, fast_queue_key);
        if (!on_fast) break;
        if (*on_fast) continue;
        const auto on_slow = probe(id, slow_queue_key);
        if (!on_slow) break;
        if (*on_slow) continue;

        const std::string fit_mode = row["fit_mode"].as<std::string>();
        bool slow = false;
        if (row["n_customers"].isNull()) {
            slow = fit_mode == "mcmc";  // legacy row: no cohort size to route by
        } else {
            const auto n = row["n_customers"].as<int64_t>();
            slow = IsSlowLane(ParseFitMode(fit_mode).value_or(FitMode::Auto),
                              static_cast<size_t>((std::max)(int64_t{0}, n)));
        }
        // A failed push is the same Redis trouble as an unanswered check: end the sweep.
        if (!EnqueueJob(redis, id, slow ? slow_queue_key : fast_queue_key)) break;
        db->execSqlSync(
            "UPDATE jobs SET requeued_at = now() WHERE id = $1::uuid AND status = 'queued'", id);
        ++pushed;
    }
    return pushed;
}

void RunReaperLoop(drogon::orm::DbClientPtr db, const ReaperConfig& cfg,
                   const std::atomic<bool>& stop) {
    // The first retention sweep runs right away, then every retention->sweep_seconds.
    auto next_retention_sweep = std::chrono::steady_clock::now();
    while (!stop.load()) {
        try {
            const int n = ReapStaleJobs(db, cfg.lease_seconds);
            if (n > 0) {
                LogLine("worker: reaper failed " + std::to_string(n) +
                        " job(s) whose worker stopped heartbeating");
            }
        } catch (const std::exception& e) {
            LogLine(std::string("worker: reaper sweep failed (continuing): ") + e.what());
        } catch (...) {
            LogLine("worker: reaper sweep failed with a non-standard error (continuing)");
        }
        if (cfg.storage != nullptr && cfg.retention &&
            std::chrono::steady_clock::now() >= next_retention_sweep) {
            next_retention_sweep = std::chrono::steady_clock::now() +
                                   std::chrono::seconds(cfg.retention->sweep_seconds);
            try {
                RetentionSweepOptions options;
                options.only_job_ids = cfg.retention_only_job_ids;
                options.stop = &stop;
                const RetentionSweepResult r =
                    RunRetentionSweep(db, *cfg.storage, *cfg.retention, std::nullopt, options);
                if (r.files_released + r.files_failed + r.jobs_purged + r.purge_failed > 0) {
                    LogLine("worker: retention sweep deleted the files of " +
                            std::to_string(r.files_released) + " job(s) (" +
                            std::to_string(r.files_failed) + " to retry) and purged " +
                            std::to_string(r.jobs_purged) + " job(s) (" +
                            std::to_string(r.purge_failed) + " failed)");
                }
            } catch (const std::exception& e) {
                LogLine(std::string("worker: retention sweep failed (continuing): ") + e.what());
            } catch (...) {
                LogLine("worker: retention sweep failed with a non-standard error (continuing)");
            }
        }
        if (cfg.redis) {
            try {
                RequeueOptions options;
                options.stop = &stop;
                options.only_job_ids = cfg.requeue_only_job_ids;
                const int n = RequeueLostJobs(db, cfg.redis, cfg.fast_queue_key,
                                              cfg.slow_queue_key, cfg.requeue_after_seconds,
                                              options);
                if (n > 0) {
                    LogLine("worker: re-enqueued " + std::to_string(n) +
                            " queued job(s) missing from both queues");
                }
            } catch (const std::exception& e) {
                LogLine(std::string("worker: requeue sweep failed (continuing): ") + e.what());
            } catch (...) {
                LogLine("worker: requeue sweep failed with a non-standard error (continuing)");
            }
        }
        const auto deadline =
            std::chrono::steady_clock::now() + std::chrono::seconds(cfg.interval_seconds);
        while (!stop.load() && std::chrono::steady_clock::now() < deadline) {
            std::this_thread::sleep_for(std::chrono::milliseconds(200));
        }
    }
}

WorkerSchemaGate::WorkerSchemaGate(Reader reader, int worker_version,
                                   std::chrono::milliseconds recheck)
    : reader_(std::move(reader)), worker_version_(worker_version), recheck_(recheck) {}

bool WorkerSchemaGate::MayClaim() {
    std::lock_guard<std::mutex> lock(mutex_);
    const auto now = std::chrono::steady_clock::now();
    if (checked_ && now - checked_at_ < recheck_) return allowed_;
    checked_ = true;
    checked_at_ = now;
    try {
        const SchemaVersions versions = reader_();
        allowed_ = WorkerSchemaCompatible(versions, worker_version_);
        if (!allowed_) {
            LogLine("worker: " + WorkerSchemaIncompatibility(versions, worker_version_) +
                    " (rechecking in " + std::to_string(recheck_.count() / 1000) + " s)");
        }
    } catch (const std::exception& e) {
        allowed_ = false;
        LogLine(std::string("worker: could not check the schema version, not claiming jobs: ") +
                e.what());
    }
    return allowed_;
}

void RunWorkerLoop(drogon::nosql::RedisClientPtr redis, drogon::orm::DbClientPtr db,
                   UploadStorage& storage, const std::string& queue_key,
                   const std::atomic<bool>& stop, int poll_timeout_seconds,
                   WorkerSchemaGate* gate) {
    while (!stop.load()) {
        // Last line of defence: ProcessOneJob is documented never to throw, but an unexpected
        // exception from any iteration (dequeue included) must cost at most that one job,
        // never the thread.
        try {
            if (gate != nullptr && !gate->MayClaim()) {
                // Incompatible schema: claim nothing, the job stays queued for a worker that
                // matches the database.
                for (int i = 0; i < poll_timeout_seconds * 5 && !stop.load(); ++i) {
                    std::this_thread::sleep_for(std::chrono::milliseconds(200));
                }
                continue;
            }
            auto job_id = DequeueJob(redis, poll_timeout_seconds, queue_key);
            if (!job_id) { continue; }
            LogLine("worker[" + queue_key + "]: processing job " + *job_id);
            ProcessOneJob(*job_id, db, storage);
        } catch (const std::exception& e) {
            LogLine(std::string("worker: unexpected error in job loop (continuing): ") + e.what());
        } catch (...) {
            LogLine("worker: unexpected non-standard error in job loop (continuing)");
        }
    }
}

std::vector<std::thread> StartLanes(const LaneCounts& counts, drogon::orm::DbClientPtr db,
                                    UploadStorage& storage, const std::string& fast_queue_key,
                                    const std::string& slow_queue_key,
                                    const std::atomic<bool>& stop, const std::string& redis_uri,
                                    int poll_timeout_seconds) {
    std::vector<std::thread> threads;
    StartLanesInto(threads, counts, std::move(db), storage, fast_queue_key, slow_queue_key, stop,
                   redis_uri, poll_timeout_seconds);
    return threads;
}

bool StartLanesInto(std::vector<std::thread>& out, const LaneCounts& counts,
                    drogon::orm::DbClientPtr db, UploadStorage& storage,
                    const std::string& fast_queue_key, const std::string& slow_queue_key,
                    const std::atomic<bool>& stop, const std::string& redis_uri,
                    int poll_timeout_seconds) {
    // Each lane thread blocks in BLPOP, so each owns its own Redis client. Connect them all
    // before starting any thread, so a failure leaves nothing running.
    const int total = counts.fast + counts.slow;
    std::vector<drogon::nosql::RedisClientPtr> clients;
    for (int i = 0; i < total; ++i) {
        auto redis = ConnectRedis(redis_uri);
        if (!redis) {
            LogLine("worker: Redis unreachable at " + RedactRedisUri(redis_uri));
            return false;
        }
        clients.push_back(redis);
    }
    // One mixed-version guard for all lanes (one schema_version read per 30 s at most).
    auto gate = std::make_shared<WorkerSchemaGate>([db] { return ReadSchemaVersions(db); });
    out.reserve(out.size() + static_cast<size_t>(total));  // emplace_back then never reallocates
    for (int i = 0; i < total; ++i) {
        std::string queue = i < counts.fast ? fast_queue_key : slow_queue_key;
        out.emplace_back([redis = clients[static_cast<size_t>(i)], db, &storage,
                          queue = std::move(queue), &stop, poll_timeout_seconds, gate] {
            RunWorkerLoop(redis, db, storage, queue, stop, poll_timeout_seconds, gate.get());
        });
    }
    return true;
}

}  // namespace pareto_nbd
