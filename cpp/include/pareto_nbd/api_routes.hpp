#pragma once
#include <drogon/drogon.h>
#include <nlohmann/json.hpp>

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <iostream>
#include <memory>
#include <optional>
#include <ostream>
#include <string_view>
#include <string>

#include "pareto_nbd/db.hpp"
#include "pareto_nbd/queue.hpp"
#include "pareto_nbd/retention.hpp"
#include "pareto_nbd/storage.hpp"

namespace pareto_nbd {

// Address api_server listens on: PARETO_API_HOST (default 127.0.0.1, loopback only -- the
// API is meant to sit behind the SvelteKit proxy on the same host). It must be an IP literal
// (e.g. 127.0.0.1, 0.0.0.0, ::1): Drogon's listener does not resolve host names.
std::string ApiListenHostFromEnv();
// Port api_server listens on: PARETO_API_PORT (default 8080). Throws std::invalid_argument
// when it is set but not an integer in 1..65535.
uint16_t ApiListenPortFromEnv();

// Default number of POST /uploads requests that may store and validate a CSV at the same time.
inline constexpr size_t kDefaultMaxConcurrentUploads = 4;
// PARETO_MAX_CONCURRENT_UPLOADS when it is a positive integer, else kDefaultMaxConcurrentUploads.
// A set but invalid value (junk, 0, negative) also falls back to the default, and a warning
// naming the bad value is written to `warn` (stderr by default).
size_t MaxConcurrentUploadsFromEnv(std::ostream& warn = std::cerr);
// The same with a caller-chosen default (api_server passes DefaultMaxConcurrentUploads(threads)).
size_t MaxConcurrentUploadsFromEnv(size_t default_value, std::ostream& warn);
// api_server's default upload cap for `io_threads` event-loop threads: io_threads - 1 (uploads
// validate on the IO threads, so one always stays free for /healthz and polling), at least 1
// and at most kDefaultMaxConcurrentUploads.
size_t DefaultMaxConcurrentUploads(size_t io_threads);

// api_server's log level: PARETO_LOG_LEVEL (trace|debug|info|warn|error, any letter case),
// default info. Any other value falls back to info and a warning naming it is written to `warn`.
// ParseLogLevel is the parser behind it (nullopt for anything else).
std::optional<trantor::Logger::LogLevel> ParseLogLevel(std::string_view name);
trantor::Logger::LogLevel LogLevelFromEnv(std::ostream& warn = std::cerr);

// True when an HTTP Connection header value lists the "close" token (comma-separated tokens,
// any letter case, surrounding spaces ignored): "close", "Keep-Alive, Close", ...
bool ConnectionHeaderRequestsClose(std::string_view header);

// Test seam for GET /jobs/{id}/export.csv (never set in production). page_rows > 0 replaces
// the 10,000-row keyset page size; fail_on_page > 0 makes the fetch of that 1-based page throw,
// as a database failure would; failure_log, when set, receives the "export interrupted" message
// instead of the server log (LOG_ERROR); after_page, when set, is called with the 1-based page
// number once that page has been handed to the connection and before the next page is fetched
// (on a server thread: tests use it to change the database mid-export); on_path, when set, is
// called once per export with true when it uses the legacy join-based page query (the job still
// has rows without forecast_results.external_customer_id); page_delay_ms > 0 makes every page
// query wait that long in the database (a pg_sleep in the page statement: a slow database). Applies to exports started
// after the call.
struct ExportTestHooks {
    int page_rows = 0;
    int fail_on_page = 0;
    std::function<void(const std::string&)> failure_log;
    std::function<void(int)> after_page;
    std::function<void(bool)> on_path;
    int page_delay_ms = 0;
};
void SetExportTestHooks(const ExportTestHooks& hooks);

// Rows per page of GET /jobs/{id}/export.csv.
inline constexpr int kExportPageRows = 10000;

// The SQL of one export page (for a job whose rows all have their export key), exactly as the
// export runs it (tests EXPLAIN it): one call of db/schema.sql's pareto_export_page, an ordered
// range scan of the export index. $1 is the job id, $2/$3 the (external customer id, customer
// uuid) key of the last row already sent -- kExportStartExternalId/kExportStartCustomerId for
// the first page, which sort before every real key.
std::string ExportPageSql(int page_rows);

// A user's forecast name made safe to store: control characters dropped, surrounding spaces
// trimmed, cut to kMaxJobNameBytes on a character boundary. "" (meaning: use the dated default)
// for an empty result or for bytes that are not valid UTF-8.
inline constexpr size_t kMaxJobNameBytes = 120;
std::string CleanJobName(std::string_view raw);
inline constexpr const char* kExportStartExternalId = "";
inline constexpr const char* kExportStartCustomerId = "00000000-0000-0000-0000-000000000000";

// Counts in-flight holders of a scarce resource (here: upload validations) against a fixed
// limit. Lock-free; safe to share between IO threads. Use it through ConcurrencyGuard.
class ConcurrencyLimiter {
public:
    explicit ConcurrencyLimiter(size_t limit) : limit_(limit) {}
    // Takes a slot if fewer than Limit() are in use; false (and nothing taken) otherwise.
    bool TryAcquire();
    // Returns a slot taken by a successful TryAcquire.
    void Release();
    size_t InUse() const { return in_use_.load(); }
    size_t Limit() const { return limit_; }

private:
    const size_t limit_;
    std::atomic<size_t> in_use_{0};
};

// RAII slot: tries to acquire on construction and releases on destruction if it got one.
class ConcurrencyGuard {
public:
    explicit ConcurrencyGuard(ConcurrencyLimiter& limiter)
        : limiter_(limiter), acquired_(limiter.TryAcquire()) {}
    ~ConcurrencyGuard() {
        if (acquired_) limiter_.Release();
    }
    ConcurrencyGuard(const ConcurrencyGuard&) = delete;
    ConcurrencyGuard& operator=(const ConcurrencyGuard&) = delete;
    bool Acquired() const { return acquired_; }

private:
    ConcurrencyLimiter& limiter_;
    const bool acquired_;
};

// Builds a Drogon JSON response from an nlohmann::json body (this project uses nlohmann
// everywhere else; Drogon's own newHttpJsonResponse expects JsonCpp, a different library).
drogon::HttpResponsePtr JsonResponse(const nlohmann::json& body, drogon::HttpStatusCode code);

// The "pit" object of GET /jobs/{id}/summary from a stored jobs.pit_summary (PitSummaryJson):
// bins, n, ks and ks_critical_5pct copied through, plus calibrated = ks <= ks_critical_5pct.
// JSON null when `stored` is not that shape: bins must be an array of exactly kPitBins
// non-negative integers, n a non-negative integer, ks and ks_critical_5pct numbers.
nlohmann::json PitSummaryResponse(const nlohmann::json& stored);

// Decides whether a failed refit INSERT for source_job_id means "a refit is already pending"
// (the caller answers 409) or a real error (the caller rethrows). True when error_message names
// kPendingRefitIndex. Otherwise -- e.g. a reworded or truncated server message, since Drogon's
// Postgres driver exposes only the message and no SQLSTATE -- the database is asked whether a
// queued/running refit of source_job_id exists. Throws if that lookup itself fails.
bool IsPendingRefitConflict(drogon::orm::DbClientPtr db, const std::string& source_job_id,
                            const std::string& error_message);

// Registers every API route (/healthz, /uploads, and any added by later tasks) onto
// drogon::app(). Called exactly once per process by api_main.cpp's main(), and exactly
// once per test binary by the shared test server fixture -- never call this twice against
// the same drogon::app() instance. queue_key is the Redis list POST /uploads pushes job ids
// onto: production (api_main.cpp) uses the default kJobQueueKey -- the key the real `worker`
// consumes -- while the test fixture passes kTestJobQueueKey so test runs never interfere
// with a live worker process. slow_queue_key is the slow lane: jobs whose fit will be MCMC
// (IsSlowLane) and every refit go there instead, defaulting to kSlowJobQueueKey (the test
// fixture passes kTestSlowJobQueueKey). upload_limiter caps concurrent upload validations
// (429 beyond it); nullptr means a limiter of MaxConcurrentUploadsFromEnv() slots.
//
// `retention` supplies POST /uploads' default and maximum retention_days (api_server passes
// RetentionSettingsFromEnv).
//
// Request guards: POST /uploads requires Content-Type: text/csv (415 otherwise), and
// POST /jobs/{id}/refit and DELETE /jobs/{id} require X-Pareto-Client: ui (403 otherwise). None
// of these can be sent by a cross-origin page without a CORS preflight, which this API never
// answers.
void RegisterApiRoutes(std::shared_ptr<UploadStorage> storage,
                       drogon::orm::DbClientPtr db,
                       drogon::nosql::RedisClientPtr redis,
                       const std::string& queue_key = kJobQueueKey,
                       const std::string& slow_queue_key = kSlowJobQueueKey,
                       std::shared_ptr<ConcurrencyLimiter> upload_limiter = nullptr,
                       const RetentionSettings& retention = RetentionSettings());

}  // namespace pareto_nbd
