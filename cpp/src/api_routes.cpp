#include "pareto_nbd/api_routes.hpp"

#include <algorithm>
#include <cctype>
#include <charconv>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <map>
#include <mutex>
#include <stdexcept>
#include <regex>
#include <set>
#include <string>
#include <string_view>
#include <vector>

#include "pareto_nbd/fit_policy.hpp"
#include "pareto_nbd/ingest.hpp"
#include "pareto_nbd/interval.hpp"

namespace pareto_nbd {

// Drogon's HttpResponse::newHttpJsonResponse(...) takes a JsonCpp Json::Value, a different
// JSON library from the nlohmann::json this project uses everywhere else (ingest.cpp,
// tests). Building the response this way -- a plain string body with the JSON content type
// set explicitly -- keeps every handler on one JSON library instead of mixing two.
drogon::HttpResponsePtr JsonResponse(const nlohmann::json& body, drogon::HttpStatusCode code) {
    auto resp = drogon::HttpResponse::newHttpResponse();
    resp->setStatusCode(code);
    resp->setContentTypeCode(drogon::CT_APPLICATION_JSON);
    resp->setBody(body.dump());
    return resp;
}

std::string ApiListenHostFromEnv() {
    const char* env = std::getenv("PARETO_API_HOST");
    return (env != nullptr && *env != '\0') ? std::string(env) : std::string("127.0.0.1");
}

uint16_t ApiListenPortFromEnv() {
    const char* env = std::getenv("PARETO_API_PORT");
    if (env == nullptr || *env == '\0') return 8080;
    const std::string_view s(env);
    unsigned long value = 0;
    auto [ptr, ec] = std::from_chars(s.data(), s.data() + s.size(), value);
    if (ec != std::errc() || ptr != s.data() + s.size() || value < 1 || value > 65535) {
        throw std::invalid_argument("PARETO_API_PORT must be an integer in 1..65535, got '" +
                                    std::string(s) + "'");
    }
    return static_cast<uint16_t>(value);
}

size_t MaxConcurrentUploadsFromEnv(std::ostream& warn) {
    return MaxConcurrentUploadsFromEnv(kDefaultMaxConcurrentUploads, warn);
}

size_t MaxConcurrentUploadsFromEnv(size_t default_value, std::ostream& warn) {
    const char* env = std::getenv("PARETO_MAX_CONCURRENT_UPLOADS");
    if (env == nullptr || *env == '\0') return default_value;
    const std::string_view s(env);
    size_t value = 0;
    auto [ptr, ec] = std::from_chars(s.data(), s.data() + s.size(), value);
    if (ec != std::errc() || ptr != s.data() + s.size() || value == 0) {
        warn << "api_server: warning: PARETO_MAX_CONCURRENT_UPLOADS='" << s
             << "' is not a positive integer; using the default of " << default_value << "\n";
        return default_value;
    }
    return value;
}

size_t DefaultMaxConcurrentUploads(size_t io_threads) {
    const size_t spare = io_threads > 1 ? io_threads - 1 : 1;
    return (std::min)(spare, kDefaultMaxConcurrentUploads);
}

namespace {
bool EqualsIgnoreCase(std::string_view a, std::string_view b) {
    if (a.size() != b.size()) return false;
    for (size_t i = 0; i < a.size(); ++i) {
        if (std::tolower(static_cast<unsigned char>(a[i])) !=
            std::tolower(static_cast<unsigned char>(b[i]))) {
            return false;
        }
    }
    return true;
}
}  // namespace

std::optional<trantor::Logger::LogLevel> ParseLogLevel(std::string_view name) {
    if (EqualsIgnoreCase(name, "trace")) return trantor::Logger::kTrace;
    if (EqualsIgnoreCase(name, "debug")) return trantor::Logger::kDebug;
    if (EqualsIgnoreCase(name, "info")) return trantor::Logger::kInfo;
    if (EqualsIgnoreCase(name, "warn")) return trantor::Logger::kWarn;
    if (EqualsIgnoreCase(name, "error")) return trantor::Logger::kError;
    return std::nullopt;
}

trantor::Logger::LogLevel LogLevelFromEnv(std::ostream& warn) {
    const char* env = std::getenv("PARETO_LOG_LEVEL");
    if (env == nullptr || *env == '\0') return trantor::Logger::kInfo;
    if (const auto level = ParseLogLevel(env)) return *level;
    warn << "api_server: warning: PARETO_LOG_LEVEL='" << env
         << "' is not one of trace|debug|info|warn|error; using info\n";
    return trantor::Logger::kInfo;
}

bool ConnectionHeaderRequestsClose(std::string_view header) {
    while (!header.empty()) {
        const size_t comma = header.find(',');
        std::string_view token = header.substr(0, comma);
        while (!token.empty() && std::isspace(static_cast<unsigned char>(token.front()))) {
            token.remove_prefix(1);
        }
        while (!token.empty() && std::isspace(static_cast<unsigned char>(token.back()))) {
            token.remove_suffix(1);
        }
        if (EqualsIgnoreCase(token, "close")) return true;
        if (comma == std::string_view::npos) break;
        header.remove_prefix(comma + 1);
    }
    return false;
}

namespace {
std::mutex g_export_hooks_mutex;
ExportTestHooks g_export_hooks;  // guarded by g_export_hooks_mutex

ExportTestHooks CurrentExportTestHooks() {
    std::lock_guard<std::mutex> lock(g_export_hooks_mutex);
    return g_export_hooks;
}
}  // namespace

void SetExportTestHooks(const ExportTestHooks& hooks) {
    std::lock_guard<std::mutex> lock(g_export_hooks_mutex);
    g_export_hooks = hooks;
}

bool ConcurrencyLimiter::TryAcquire() {
    size_t current = in_use_.load();
    while (current < limit_) {
        if (in_use_.compare_exchange_weak(current, current + 1)) return true;
    }
    return false;
}

void ConcurrencyLimiter::Release() { in_use_.fetch_sub(1); }

namespace {

// /jobs/{id}/results paging bounds. kMaxPage keeps (page - 1) * page_size inside int64 for any
// page_size up to kMaxPageSize, so the OFFSET can never overflow.
constexpr int64_t kDefaultPageSize = 50;
constexpr int64_t kMaxPageSize = 500;
constexpr int64_t kMaxPage = (std::numeric_limits<int64_t>::max)() / kMaxPageSize;

// Parses a paging parameter: only plain decimal digits with a value >= 1 are accepted (no
// sign, no fraction, no trailing junk). A value too large for int64 saturates to INT64_MAX --
// it is still a positive integer, and the caller clamps it anyway.
bool ParsePositiveInt(std::string_view s, int64_t& out) {
    if (s.empty()) return false;
    for (char c : s) {
        if (c < '0' || c > '9') return false;
    }
    auto [ptr, ec] = std::from_chars(s.data(), s.data() + s.size(), out);
    if (ec == std::errc::result_out_of_range) {
        out = (std::numeric_limits<int64_t>::max)();
        return true;
    }
    return ec == std::errc() && out >= 1;
}

// True when a Content-Type header names text/csv, ignoring letter case, surrounding spaces and
// any parameters ("text/csv; charset=utf-8").
bool IsCsvContentType(std::string_view header) {
    header = header.substr(0, header.find(';'));
    while (!header.empty() && std::isspace(static_cast<unsigned char>(header.front()))) {
        header.remove_prefix(1);
    }
    while (!header.empty() && std::isspace(static_cast<unsigned char>(header.back()))) {
        header.remove_suffix(1);
    }
    constexpr std::string_view kCsv = "text/csv";
    if (header.size() != kCsv.size()) return false;
    for (size_t i = 0; i < kCsv.size(); ++i) {
        if (std::tolower(static_cast<unsigned char>(header[i])) != kCsv[i]) return false;
    }
    return true;
}

// Pushes job_id onto the queue. On failure marks the already-inserted row failed (so
// GET /jobs/{id} tells the truth) and returns the 503 response to send, else nullptr.
drogon::HttpResponsePtr EnqueueOrFailResponse(drogon::orm::DbClientPtr db,
                                               drogon::nosql::RedisClientPtr redis,
                                               const std::string& queue_key,
                                               const std::string& job_id) {
    if (EnqueueJob(redis, job_id, queue_key)) return nullptr;
    db->execSqlSync(
        "UPDATE jobs SET status = 'failed', error_reason = $2, completed_at = now() "
        "WHERE id = $1::uuid",
        job_id, std::string("could not enqueue job for processing (queue unavailable)"));
    return JsonResponse({{"error", "job queue unavailable, please retry"}, {"job_id", job_id}},
                        drogon::k503ServiceUnavailable);
}

// Validates that `id` is syntactically a UUID (standard 8-4-4-4-12 hex format with dashes)
// BEFORE it ever reaches a `::uuid`-cast SQL query. /jobs/{id} is the first route in this
// codebase to pass a user-controlled path parameter into such a cast (see /uploads's
// business_id cast, which uses a hardcoded constant, never user input) -- an id that isn't a
// syntactically valid UUID makes Postgres's cast throw, uncaught, inside the handler. Both
// /jobs/{id} and /jobs/{id}/results share this same user-controlled-id-into-::uuid-cast
// pattern, so both call this helper first and return a clean 400 instead.
bool IsValidUuidFormat(const std::string& id) {
    static const std::regex kUuidRegex(
        "^[0-9a-fA-F]{8}-[0-9a-fA-F]{4}-[0-9a-fA-F]{4}-[0-9a-fA-F]{4}-[0-9a-fA-F]{12}$");
    return std::regex_match(id, kUuidRegex);
}

// Escapes one free-text CSV field (customer_id, data_quality) for /jobs/{id}/export.csv.
//
// 1. Formula-injection guard (OWASP "CSV Injection" mitigation): a field starting with '=',
//    '+', '-', '@', TAB or CR is interpreted as a formula by Excel/LibreOffice/Sheets when the
//    export is opened, so it is prefixed with a single quote, which those tools treat as
//    "this cell is text". Trade-off: a legitimate customer id like "-123" exports as "'-123"
//    -- the standard, accepted cost of this mitigation. Applied ONLY to free-text fields,
//    never to the numeric columns (a negative number there is data, not a formula, and they
//    are produced by FormatDouble below, never from user input).
// 2. RFC 4180 quoting: a field containing a comma, double quote, CR or LF is wrapped in
//    double quotes with each embedded double quote doubled.
std::string EscapeCsvField(std::string_view field) {
    std::string out;
    out.reserve(field.size() + 3);
    if (!field.empty() && (field[0] == '=' || field[0] == '+' || field[0] == '-' ||
                           field[0] == '@' || field[0] == '\t' || field[0] == '\r')) {
        out.push_back('\'');
    }
    out.append(field);
    if (out.find_first_of(",\"\r\n") == std::string::npos) {
        return out;
    }
    std::string quoted;
    quoted.reserve(out.size() + 2);
    quoted.push_back('"');
    for (char c : out) {
        if (c == '"') quoted.push_back('"');
        quoted.push_back(c);
    }
    quoted.push_back('"');
    return quoted;
}

// Formats a double for the CSV export with std::to_chars's shortest round-trip
// representation (C++17 <charconv>, supported by this project's MSVC/C++20 toolchain): the
// shortest decimal string that parses back to the exact same double. Chosen over
// std::setprecision(17), which is also round-trip-safe but prints noise digits for values
// that aren't exactly representable (1477186.37 -> "1477186.3700000001"), and over the
// default ostream precision (6 significant digits), which silently truncated real CLV
// values (1477186.37 -> "1.47719e+06").
std::string FormatDouble(double value) {
    char buf[64];
    auto [ptr, ec] = std::to_chars(buf, buf + sizeof(buf), value);
    if (ec != std::errc()) {
        return "0";  // unreachable for a 64-byte buffer; never emit garbage if it ever is
    }
    return std::string(buf, ptr);
}

// Whether a job's CLV columns are real figures, as SQL over a jobs row aliased `j`. NULL until the
// job is done. A done job normally has the worker's stored jobs.has_clv. LEGACY rows (finished
// before the column existed, has_clv NULL) fall back to "at least one row is data_quality 'ok'",
// which is exactly what the frontend used to infer.
constexpr const char* kHasClvSql =
    "CASE WHEN j.status <> 'done' THEN NULL ELSE COALESCE(j.has_clv, "
    "EXISTS (SELECT 1 FROM forecast_results lr WHERE lr.job_id = j.id "
    "AND lr.data_quality = 'ok')) END";

// Builds {"edges": [...], "counts": [...]} for one forecast_results column of one job.
// `column` and `quality_clause` are TRUSTED string literals supplied by this file's own call
// sites below -- never request data -- so concatenating them into the SQL is safe; the job id
// and numeric parameters are always bound. Bin edges run from 0 to `hi`; width_bucket returns
// bucket `bins + 1` for a value exactly equal to `hi`, so the result is clamped into
// [1, bins] (otherwise the maximum value would silently fall out of the chart).
// $2::float8 / $3::int casts are required, same wire-format reason as /results's LIMIT/OFFSET.
nlohmann::json BuildHistogram(const drogon::orm::DbClientPtr& db, const std::string& job_id,
                              const std::string& column, const std::string& quality_clause,
                              int bins, const double* fixed_hi) {
    double hi = 1.0;
    if (fixed_hi != nullptr) {
        hi = *fixed_hi;
    } else {
        auto max_rows = db->execSqlSync(
            "SELECT COALESCE(max(fr." + column + "), 0)::float8 AS m FROM forecast_results fr "
            "WHERE fr.job_id = $1::uuid AND " + quality_clause,
            job_id);
        hi = max_rows[0]["m"].as<double>();
        if (!(hi > 0.0)) hi = 1.0;  // empty or all-zero column: any positive range will do
    }

    auto rows = db->execSqlSync(
        "SELECT LEAST(GREATEST(width_bucket(fr." + column +
            ", 0::float8, $2::float8, $3::int), 1), $3::int) AS b, count(*)::bigint AS n "
        "FROM forecast_results fr WHERE fr.job_id = $1::uuid AND " + quality_clause +
            " GROUP BY b ORDER BY b",
        job_id, hi, bins);

    std::vector<int64_t> counts(static_cast<size_t>(bins), 0);
    for (const auto& row : rows) {
        counts[static_cast<size_t>(row["b"].as<int>() - 1)] = row["n"].as<int64_t>();
    }
    std::vector<double> edges;
    for (int i = 0; i <= bins; ++i) edges.push_back(hi * i / bins);
    return {{"edges", edges}, {"counts", counts}};
}

// State of one /jobs/{id}/export.csv download. The CSV is produced one keyset page of
// kExportPageRows rows at a time, ordered by (external_customer_id, customer uuid): each page
// starts strictly after the last key of the previous one, so no row is repeated or skipped
// across page boundaries, and only one page (its Result and its CSV text) is ever in memory.
// The uuid tiebreaker keeps the key unique even if an external id ever repeated within a job.
class CsvExportStream {
public:
    static constexpr int kExportPageRows = 10000;

    CsvExportStream(drogon::orm::DbClientPtr db, std::string job_id)
        : db_(std::move(db)), job_id_(std::move(job_id)) {
        buf_ =
            "customer_id,expected_purchases,p_alive,clv_point,clv_lower,clv_upper,"
            "data_quality\n";
        ExportTestHooks hooks = CurrentExportTestHooks();
        page_rows_ = hooks.page_rows > 0 ? hooks.page_rows : kExportPageRows;
        fail_on_page_ = hooks.fail_on_page;
        failure_log_ = std::move(hooks.failure_log);
    }

    // Fetches and formats the next page into the buffer (sets done_ after the last page).
    void FillNextPage() {
        if (++pages_fetched_ == fail_on_page_) {
            throw std::runtime_error("injected export page failure (test hook)");
        }
        static const std::string kSelect =
            "SELECT c.external_customer_id, c.id::text AS cid, fr.expected_purchases, "
            "fr.p_alive, fr.clv_point, fr.clv_lower, fr.clv_upper, fr.data_quality "
            "FROM forecast_results fr JOIN customers c ON c.id = fr.customer_id "
            "WHERE fr.job_id = $1::uuid ";
        const std::string order =
            "ORDER BY c.external_customer_id, c.id LIMIT " + std::to_string(page_rows_);
        const drogon::orm::Result rows =
            first_page_
                ? db_->execSqlSync(kSelect + order, job_id_)
                : db_->execSqlSync(
                      kSelect + "AND (c.external_customer_id, c.id) > ($2::text, $3::uuid) " +
                          order,
                      job_id_, last_external_id_, last_customer_id_);
        first_page_ = false;
        buf_.erase(0, pos_);  // keep anything not yet sent (the header, for the first page)
        pos_ = 0;
        for (const auto& row : rows) {
            buf_ += EscapeCsvField(row["external_customer_id"].as<std::string>());
            for (const char* col :
                 {"expected_purchases", "p_alive", "clv_point", "clv_lower", "clv_upper"}) {
                buf_ += ',';
                buf_ += FormatDouble(row[col].as<double>());
            }
            buf_ += ',';
            buf_ += EscapeCsvField(row["data_quality"].as<std::string>());
            buf_ += '\n';
        }
        if (rows.size() < static_cast<size_t>(page_rows_)) {
            done_ = true;
        } else {
            last_external_id_ = rows[rows.size() - 1]["external_customer_id"].as<std::string>();
            last_customer_id_ = rows[rows.size() - 1]["cid"].as<std::string>();
        }
    }

    // Drogon's stream callback: fills `out` (up to `len` bytes) with the next part of the
    // response body and returns its length; 0 ends the stream, after which Drogon closes the
    // connection (see the export route for why it always does).
    //
    // A database failure after the first page cannot become an HTTP error status any more (the
    // 200 header is already on the wire). In framed mode (HTTP/1.1, chunked) the stream then
    // simply ends WITHOUT the terminating zero-length chunk, and the connection is closed: every
    // HTTP client (curl, browsers, fetch) reports that as a failed/incomplete transfer instead
    // of a complete file. HTTP/1.0 has no framing to cut short, so there the body ends with a
    // visible "#ERROR" line instead.
    size_t Read(char* out, size_t len) {
        if (finished_) return 0;
        if (!framed_) return ReadPayload(out, len);
        // One chunk: "<hex size>\r\n<payload>\r\n". The payload is copied after room for the
        // longest possible size line and moved down once the real size line is known.
        constexpr size_t kMaxSizeLine = 2 * sizeof(size_t) + 2;
        if (len <= kMaxSizeLine + 2) return 0;  // Drogon passes >= 16 KB; never happens
        const size_t n = ReadPayload(out + kMaxSizeLine, len - kMaxSizeLine - 2);
        if (failed_) {
            finished_ = true;
            return 0;  // no terminating chunk: the client sees a cut-short transfer
        }
        if (n == 0) {
            finished_ = true;
            std::memcpy(out, "0\r\n\r\n", 5);  // the terminating chunk: the export is complete
            return 5;
        }
        char size_line[kMaxSizeLine + 1];
        const int h = std::snprintf(size_line, sizeof(size_line), "%zx\r\n", n);
        std::memmove(out + h, out + kMaxSizeLine, n);
        std::memcpy(out, size_line, static_cast<size_t>(h));
        std::memcpy(out + h + n, "\r\n", 2);
        return static_cast<size_t>(h) + n + 2;
    }

    // Frames the body as HTTP/1.1 chunks itself (true) or sends it raw (false, HTTP/1.0).
    void SetFramed(bool framed) { framed_ = framed; }

private:
    // Copies up to `len` bytes of CSV into `out`, fetching the next page when the buffer is
    // drained; 0 at the end of the CSV, or after a failure (failed_ set) in framed mode.
    size_t ReadPayload(char* out, size_t len) {
        try {
            while (pos_ >= buf_.size()) {
                if (done_) return 0;
                FillNextPage();
            }
        } catch (const std::exception& e) {
            const std::string message =
                "export of job " + job_id_ + " interrupted: " + std::string(e.what());
            if (failure_log_) {
                failure_log_(message);
            } else {
                LOG_ERROR << message;
            }
            done_ = true;
            if (framed_) {
                failed_ = true;
                return 0;
            }
            buf_ = "#ERROR: export interrupted, please download again\n";
            pos_ = 0;
        }
        const size_t n = (std::min)(len, buf_.size() - pos_);
        std::memcpy(out, buf_.data() + pos_, n);
        pos_ += n;
        return n;
    }

    drogon::orm::DbClientPtr db_;
    std::string job_id_;
    std::string buf_;
    size_t pos_ = 0;
    bool first_page_ = true;
    bool done_ = false;
    std::string last_external_id_;
    std::string last_customer_id_;
    int page_rows_ = kExportPageRows;
    int fail_on_page_ = 0;
    int pages_fetched_ = 0;
    std::function<void(const std::string&)> failure_log_;
    bool framed_ = true;
    bool failed_ = false;
    bool finished_ = false;
};

// Marks every export response: its connection must be closed after the body (which also makes
// Drogon send an HTTP/1.1 body exactly as CsvExportStream frames it). The pre-sending advice
// registered with the export route acts on it and removes it before the response is sent.
constexpr const char* kCloseAfterExportHeader = "x-pareto-close-after-export";

}  // namespace

nlohmann::json PitSummaryResponse(const nlohmann::json& stored) {
    // Anything but the shape PitSummaryJson writes is reported as null, never passed through.
    if (!stored.is_object()) return nullptr;
    const auto bins = stored.find("bins");
    const auto n = stored.find("n");
    const auto ks_it = stored.find("ks");
    const auto crit_it = stored.find("ks_critical_5pct");
    if (bins == stored.end() || n == stored.end() || ks_it == stored.end() ||
        crit_it == stored.end()) {
        return nullptr;
    }
    if (!bins->is_array() || bins->size() != static_cast<size_t>(kPitBins)) return nullptr;
    for (const auto& b : *bins) {
        if (!b.is_number_integer() || b.get<int64_t>() < 0) return nullptr;
    }
    if (!n->is_number_integer() || n->get<int64_t>() < 0) return nullptr;
    if (!ks_it->is_number() || !crit_it->is_number()) return nullptr;
    const double ks = ks_it->get<double>();
    const double crit = crit_it->get<double>();
    return nlohmann::json{{"bins", stored.at("bins")},
                          {"n", stored.at("n").get<int64_t>()},
                          {"ks", ks},
                          {"ks_critical_5pct", crit},
                          {"calibrated", ks <= crit}};
}

bool IsPendingRefitConflict(drogon::orm::DbClientPtr db, const std::string& source_job_id,
                            const std::string& error_message) {
    // Drogon's Postgres driver reports server errors as a plain Failure carrying only the
    // message, so the violation is first recognised by the index name (Postgres quotes the
    // constraint name in the message whatever the server locale)...
    if (error_message.find(kPendingRefitIndex) != std::string::npos) return true;
    // ...and otherwise by asking the database whether the conflict it would report exists.
    auto rows = db->execSqlSync(
        "SELECT EXISTS (SELECT 1 FROM jobs WHERE source_job_id = $1::uuid "
        "AND status IN ('queued','running')) AS pending",
        source_job_id);
    return rows[0]["pending"].as<bool>();
}

void RegisterApiRoutes(std::shared_ptr<UploadStorage> storage,
                       drogon::orm::DbClientPtr db,
                       drogon::nosql::RedisClientPtr redis,
                       const std::string& queue_key,
                       const std::string& slow_queue_key,
                       std::shared_ptr<ConcurrencyLimiter> upload_limiter) {
    if (!upload_limiter) {
        upload_limiter = std::make_shared<ConcurrencyLimiter>(MaxConcurrentUploadsFromEnv());
    }
    drogon::app().registerHandler(
        "/healthz",
        [](const drogon::HttpRequestPtr&,
           std::function<void(const drogon::HttpResponsePtr&)>&& callback) {
            auto resp = drogon::HttpResponse::newHttpResponse();
            resp->setBody("ok");
            callback(resp);
        },
        {drogon::Get});

    // POST /uploads: the entire request body IS the raw CSV file (no multipart/form-data
    // parsing in this MVP -- that's a Phase-5 frontend-integration concern if the browser's
    // file input ever needs it, not blocking this endpoint's core logic).
    //
    // Flow: validate synchronously via ingest_csv's LoadRawTable path so a bad upload never
    // even reaches the job queue (spec Sec6) -> store the raw bytes under a fresh
    // server-generated key (never derived from the request body or any client-supplied
    // header -- Task 3's review flagged path-traversal risk in UploadStorage if a key were
    // ever attacker-influenced, and this handler is the first real caller of storage->Put)
    // -> insert a `jobs` row (status='queued') -> enqueue the job id in Redis for the worker
    // (Task 6) to pick up -> return the job id.
    //
    // ingest_csv is deliberately called twice across this phase's full flow -- once here
    // (validation only, result discarded) and once for real in the worker. Parsing a CSV is
    // cheap relative to the AmortizedModel/Gamma-Gamma stages, and keeping validation
    // synchronous in the request path matters more than saving one parse pass.
    //
    // Guards (audit I7, M3): the body must be declared Content-Type: text/csv (415 otherwise --
    // a cross-origin page can only send text/plain or a form type without a CORS preflight),
    // and at most upload_limiter->Limit() uploads store and validate at once (429 beyond it).
    // The body is written straight from Drogon's view of it, never copied into a std::string.
    drogon::app().registerHandler(
        "/uploads",
        [storage, db, redis, queue_key, slow_queue_key, upload_limiter](
            const drogon::HttpRequestPtr& req,
            std::function<void(const drogon::HttpResponsePtr&)>&& callback) {
            if (!IsCsvContentType(req->getHeader("content-type"))) {
                callback(JsonResponse(
                    {{"error", "request body must be sent with Content-Type: text/csv"}},
                    drogon::k415UnsupportedMediaType));
                return;
            }
            const std::string_view body = req->getBody();
            if (body.empty()) {
                callback(
                    JsonResponse({{"error", "empty request body"}}, drogon::k400BadRequest));
                return;
            }

            std::string mode_str = req->getParameter("fit_mode");
            if (mode_str.empty()) mode_str = "auto";
            auto mode = pareto_nbd::ParseFitMode(mode_str);
            if (!mode) {
                callback(JsonResponse({{"error", "fit_mode must be one of: auto, fast, mcmc"}},
                                       drogon::k400BadRequest));
                return;
            }

            std::string imode_str = req->getParameter("interval_mode");
            if (imode_str.empty()) imode_str = "auto";
            auto imode = pareto_nbd::ParseIntervalMode(imode_str);
            if (!imode) {
                callback(JsonResponse(
                    {{"error", "interval_mode must be one of: auto, conformal, parametric, none"}},
                    drogon::k400BadRequest));
                return;
            }

            // Held until the response is sent: covers the disk write, the validation parse and
            // the job insert/enqueue.
            ConcurrencyGuard upload_slot(*upload_limiter);
            if (!upload_slot.Acquired()) {
                callback(JsonResponse({{"error", "too many uploads in progress, retry shortly"}},
                                      drogon::k429TooManyRequests));
                return;
            }

            // Server-generated key -- the only caller-controlled input is the raw CSV bytes
            // stored *at* this key, never the key itself.
            std::string key = "uploads/" + drogon::utils::getUuid() + ".csv";
            storage->Put(key, body);
            // Every return below (400, 500) up to the job-row insert must delete the file it
            // just stored, or a stream of rejected 100 MB uploads fills the disk. Disarmed
            // once the jobs row references the file: after that the file is kept even when
            // enqueueing fails (the failed job row still points at it).
            struct UploadFileGuard {
                UploadStorage& storage;
                std::string key;
                bool armed = true;
                // A destructor must not throw (that would std::terminate the server): Remove is
                // documented best-effort, but this guard does not rely on every implementation.
                ~UploadFileGuard() {
                    if (!armed) return;
                    try {
                        storage.Remove(key);
                    } catch (...) {
                    }
                }
            } file_guard{*storage, key};

            // The validation parse also tells us the cohort size, which is all the lane routing
            // needs (the worker re-decides the method itself via ChooseFitMethod).
            size_t n_customers = 0;
            try {
                n_customers = pareto_nbd::ingest_csv(storage->GetPath(key)).x.size();
            } catch (const pareto_nbd::IngestError& e) {
                // Remove before responding (not left to the guard's destructor) so the file is
                // already gone when the client sees the 400.
                file_guard.armed = false;
                storage->Remove(key);
                callback(JsonResponse({{"error", std::string(e.what())}},
                                       drogon::k400BadRequest));
                return;
            }

            // n_customers (from the validation parse) lets the refit handler and GET /jobs/{id}
            // refuse an MCMC refit that could never run (above kMcmcMaxCustomers).
            auto rows = db->execSqlSync(
                "INSERT INTO jobs (business_id, status, upload_path, fit_mode, interval_mode, "
                "n_customers) VALUES ($1::uuid, 'queued', $2, $3, $4, $5::bigint) RETURNING id",
                pareto_nbd::kDefaultBusinessId, key, pareto_nbd::ToString(*mode),
                pareto_nbd::ToString(*imode), static_cast<int64_t>(n_customers));
            file_guard.armed = false;
            std::string job_id = rows[0]["id"].as<std::string>();

            // If the push to Redis fails, no worker will ever see this job: see
            // EnqueueOrFailResponse (marks the row failed and answers 503 with the job id).
            const std::string& lane_key =
                pareto_nbd::IsSlowLane(*mode, n_customers) ? slow_queue_key : queue_key;
            if (auto fail = EnqueueOrFailResponse(db, redis, lane_key, job_id)) {
                callback(fail);
                return;
            }

            callback(JsonResponse({{"job_id", job_id}}, drogon::k200OK));
        },
        {drogon::Post});

    // GET /jobs/{id}: status lookup for a previously-created job. `{id}` is a Drogon
    // path-parameter placeholder -- any non-numeric name in braces binds positionally to the
    // handler's trailing parameter (here, the id itself; see HttpControllersRouter::addHttpPath
    // in the Drogon sources -- a bare name like `{id}` isn't looked up by name, it just has to
    // be the first/only placeholder to line up with this handler's one trailing std::string).
    drogon::app().registerHandler(
        "/jobs/{id}",
        [db](const drogon::HttpRequestPtr&,
             std::function<void(const drogon::HttpResponsePtr&)>&& callback,
             const std::string& id) {
            if (!IsValidUuidFormat(id)) {
                callback(
                    JsonResponse({{"error", "invalid job id format"}}, drogon::k400BadRequest));
                return;
            }
            auto rows = db->execSqlSync(
                "SELECT j.status, j.error_reason, j.fit_mode, j.fit_method, j.fit_note, "
                "j.interval_mode, j.interval_method, j.interval_note, "
                "j.source_job_id::text AS source_job_id, j.n_customers, " +
                std::string(kHasClvSql) + " AS has_clv, "
                "EXISTS (SELECT 1 FROM jobs r WHERE r.source_job_id = j.id "
                "        AND r.status IN ('queued','running')) AS refit_pending "
                "FROM jobs j WHERE j.id = $1::uuid",
                id);
            if (rows.empty()) {
                callback(JsonResponse({{"error", "job not found"}}, drogon::k404NotFound));
                return;
            }
            nlohmann::json body{{"id", id}, {"status", rows[0]["status"].as<std::string>()}};
            body["error_reason"] = rows[0]["error_reason"].isNull()
                                        ? nlohmann::json(nullptr)
                                        : nlohmann::json(rows[0]["error_reason"].as<std::string>());
            auto nullable = [&](const char* col) {
                return rows[0][col].isNull() ? nlohmann::json(nullptr)
                                             : nlohmann::json(rows[0][col].as<std::string>());
            };
            body["fit_mode"] = rows[0]["fit_mode"].as<std::string>();
            body["fit_method"] = nullable("fit_method");
            body["fit_note"] = nullable("fit_note");
            body["interval_mode"] = rows[0]["interval_mode"].as<std::string>();
            body["interval_method"] = nullable("interval_method");
            body["interval_note"] = nullable("interval_note");
            body["source_job_id"] = nullable("source_job_id");
            // Additive: whether the CLV figures are real. null while the job is not done.
            body["has_clv"] = rows[0]["has_clv"].isNull()
                                  ? nlohmann::json(nullptr)
                                  : nlohmann::json(rows[0]["has_clv"].as<bool>());
            // n_customers is NULL for jobs created before it was stored; such a job is treated as
            // within the MCMC size limit (the refit handler does the same).
            const bool has_size = !rows[0]["n_customers"].isNull();
            const int64_t n_customers = has_size ? rows[0]["n_customers"].as<int64_t>() : 0;
            body["n_customers"] = has_size ? nlohmann::json(n_customers) : nlohmann::json(nullptr);
            // Mirrors the refit handler's checks (except the upload-still-exists one, which the
            // handler still reports as a 409).
            body["can_refit"] =
                rows[0]["status"].as<std::string>() == "done" &&
                (rows[0]["fit_method"].isNull() ||
                 rows[0]["fit_method"].as<std::string>() != "mcmc") &&
                (!has_size || n_customers <= static_cast<int64_t>(pareto_nbd::kMcmcMaxCustomers)) &&
                !rows[0]["refit_pending"].as<bool>();
            callback(JsonResponse(body, drogon::k200OK));
        },
        {drogon::Get});

    // POST /jobs/{id}/refit: queue a new high-precision (MCMC) job over the same upload as a
    // finished job. The new job's source_job_id points back at the original so the two can be
    // compared. Only a 'done' job can be refit (a queued/running one has no result to improve on
    // and a failed one failed for reasons a refit won't fix).
    //
    // Requires the header X-Pareto-Client: ui (403 otherwise, audit I7). The frontend sends it
    // on every request; a cross-origin page cannot add a custom header without a CORS
    // preflight, so it can no longer queue refits through a simple POST.
    drogon::app().registerHandler(
        "/jobs/{id}/refit",
        [db, redis, slow_queue_key, storage](
            const drogon::HttpRequestPtr& req,
            std::function<void(const drogon::HttpResponsePtr&)>&& callback,
            const std::string& id) {
            if (req->getHeader("x-pareto-client") != "ui") {
                callback(JsonResponse({{"error", "missing or invalid X-Pareto-Client header"}},
                                      drogon::k403Forbidden));
                return;
            }
            if (!IsValidUuidFormat(id)) {
                callback(
                    JsonResponse({{"error", "invalid job id format"}}, drogon::k400BadRequest));
                return;
            }
            auto rows = db->execSqlSync(
                "SELECT status, upload_path, fit_method, interval_mode, n_customers "
                "FROM jobs WHERE id = $1::uuid",
                id);
            if (rows.empty()) {
                callback(JsonResponse({{"error", "job not found"}}, drogon::k404NotFound));
                return;
            }
            if (rows[0]["status"].as<std::string>() != "done") {
                callback(JsonResponse({{"error", "only a finished job can be refit"}},
                                       drogon::k409Conflict));
                return;
            }
            if (!rows[0]["fit_method"].isNull() &&
                rows[0]["fit_method"].as<std::string>() == "mcmc") {
                callback(JsonResponse(
                    {{"error", "this job was already fitted with high-precision MCMC"}},
                    drogon::k409Conflict));
                return;
            }
            // Above the hard MCMC ceiling the refit would only fall back to the same amortized
            // fit (with a note) after occupying the slow lane, and the UI would offer it again.
            // A job without a stored size (created before n_customers existed) is allowed.
            if (!rows[0]["n_customers"].isNull() &&
                rows[0]["n_customers"].as<int64_t>() >
                    static_cast<int64_t>(pareto_nbd::kMcmcMaxCustomers)) {
                callback(JsonResponse(
                    {{"error", "this cohort is too large for the high-precision fit"}},
                    drogon::k409Conflict));
                return;
            }
            // The refit re-reads the original upload, so fail fast (before inserting a job that
            // is certain to fail in the worker) if that file is gone.
            if (!storage->Exists(rows[0]["upload_path"].as<std::string>())) {
                callback(JsonResponse({{"error", "the original upload is no longer available"}},
                                       drogon::k409Conflict));
                return;
            }
            // One pending refit per source job, so repeated clicks (or two tabs) cannot pile
            // refits up on the slow lane. Enforced by the partial unique index
            // kPendingRefitIndex (db/schema.sql) rather than a check-then-insert, which two
            // concurrent requests could both pass: the losing INSERT raises a unique violation.
            std::string new_id;
            try {
                auto ins = db->execSqlSync(
                    "INSERT INTO jobs (business_id, status, upload_path, fit_mode, interval_mode, "
                    "source_job_id, n_customers) "
                    "SELECT $1::uuid, 'queued', upload_path, 'mcmc', interval_mode, id, "
                    "n_customers FROM jobs WHERE id = $2::uuid RETURNING id",
                    pareto_nbd::kDefaultBusinessId, id);
                if (ins.empty()) {
                    // The source row vanished between the SELECT above and this INSERT.
                    callback(JsonResponse({{"error", "job not found"}}, drogon::k404NotFound));
                    return;
                }
                new_id = ins[0]["id"].as<std::string>();
            } catch (const drogon::orm::Failure& e) {
                if (!IsPendingRefitConflict(db, id, e.what())) throw;
                callback(JsonResponse({{"error", "a refit of this job is already in progress"}},
                                      drogon::k409Conflict));
                return;
            }
            if (auto fail = EnqueueOrFailResponse(db, redis, slow_queue_key, new_id)) {
                callback(fail);
                return;
            }
            callback(JsonResponse({{"job_id", new_id}}, drogon::k200OK));
        },
        {drogon::Post});

    // GET /jobs/{id}/results: paginated per-customer forecasts for a completed job. Same
    // id-into-::uuid-cast pattern as /jobs/{id} above, so the same format check runs first.
    // Per spec Sec4.2's documented polling flow, a client calls GET /jobs/{id} first to learn
    // a job is 'done' before ever calling this endpoint -- so this route collapses "unknown
    // job id" and "job exists but isn't done yet (queued/running/failed, no results to page
    // through)" into the same 404, distinguishable only via that prior /jobs/{id} call.
    drogon::app().registerHandler(
        "/jobs/{id}/results",
        [db](const drogon::HttpRequestPtr& req,
             std::function<void(const drogon::HttpResponsePtr&)>&& callback,
             const std::string& id) {
            if (!IsValidUuidFormat(id)) {
                callback(
                    JsonResponse({{"error", "invalid job id format"}}, drogon::k400BadRequest));
                return;
            }

            // Paging (audit I5): an omitted parameter means its default; anything else must be a
            // positive integer (400 otherwise, never a silent default). page_size is clamped to
            // kMaxPageSize so one request can never materialise a whole cohort, and page to
            // kMaxPage so the int64 offset below cannot overflow. Both clamped values are echoed.
            int64_t page = 1;
            int64_t page_size = kDefaultPageSize;
            const std::string page_param = req->getParameter("page");
            const std::string page_size_param = req->getParameter("page_size");
            if ((!page_param.empty() && !ParsePositiveInt(page_param, page)) ||
                (!page_size_param.empty() && !ParsePositiveInt(page_size_param, page_size))) {
                callback(JsonResponse({{"error", "page and page_size must be positive integers"}},
                                      drogon::k400BadRequest));
                return;
            }
            page_size = (std::min)(page_size, kMaxPageSize);
            page = (std::min)(page, kMaxPage);
            const int64_t offset = (page - 1) * page_size;

            // Sort/filter params. `sort` is mapped through a fixed whitelist -- the ORDER BY
            // clause is the only part of this query built by string concatenation, and only
            // ever from these literals, never from request text.
            static const std::map<std::string, std::string> kSortColumns = {
                {"customer_id", "c.external_customer_id"},
                {"expected_purchases", "fr.expected_purchases"},
                {"p_alive", "fr.p_alive"},
                {"clv_point", "fr.clv_point"},
                {"data_quality", "fr.data_quality"}};
            static const std::set<std::string> kQualities = {
                "ok", "insufficient_history", "forecast_unavailable", "clv_unavailable"};

            std::string sort = req->getParameter("sort");
            if (sort.empty()) sort = "customer_id";
            auto sort_it = kSortColumns.find(sort);
            if (sort_it == kSortColumns.end()) {
                callback(JsonResponse({{"error", "invalid sort column"}}, drogon::k400BadRequest));
                return;
            }
            std::string order = req->getParameter("order");
            if (order.empty()) order = "asc";
            if (order != "asc" && order != "desc") {
                callback(JsonResponse({{"error", "order must be asc or desc"}},
                                       drogon::k400BadRequest));
                return;
            }
            const std::string quality = req->getParameter("quality");
            if (!quality.empty() && kQualities.count(quality) == 0) {
                callback(JsonResponse({{"error", "invalid quality filter"}},
                                       drogon::k400BadRequest));
                return;
            }
            const std::string search = req->getParameter("q");

            auto job_rows = db->execSqlSync("SELECT status FROM jobs WHERE id = $1::uuid", id);
            if (job_rows.empty() || job_rows[0]["status"].as<std::string>() != "done") {
                callback(
                    JsonResponse({{"error", "job not found or not done"}}, drogon::k404NotFound));
                return;
            }

            // $2 = quality, $3 = search; an empty string means "no filter". position(lower(x) in
            // lower(y)) is a plain substring test, so no LIKE-wildcard escaping to get wrong.
            const std::string where =
                "fr.job_id = $1::uuid AND ($2::text = '' OR fr.data_quality = $2::text) "
                "AND position(lower($3::text) in lower(c.external_customer_id)) > 0";

            auto count_rows = db->execSqlSync(
                "SELECT count(*) FROM forecast_results fr "
                "JOIN customers c ON c.id = fr.customer_id WHERE " + where,
                id, quality, search);
            int64_t total = count_rows[0]["count"].as<int64_t>();

            // $4/$5 are cast explicitly to match the 8-byte int64 parameters drogon sends
            // (LIMIT/OFFSET are Postgres `bigint`; a width mismatch makes libpq fail to parse
            // the bound message, "insufficient data left in message"). The offset is computed in
            // int64 from clamped values, so it can never wrap negative. `order` is safe to
            // concatenate: it was validated above to be exactly "asc" or "desc".
            auto rows = db->execSqlSync(
                "SELECT c.external_customer_id, fr.expected_purchases, fr.p_alive, "
                "fr.clv_point, fr.clv_lower, fr.clv_upper, fr.data_quality "
                "FROM forecast_results fr JOIN customers c ON c.id = fr.customer_id "
                "WHERE " + where + " ORDER BY " + sort_it->second + " " + order +
                    ", c.external_customer_id ASC LIMIT $4::bigint OFFSET $5::bigint",
                id, quality, search, page_size, offset);

            nlohmann::json customers = nlohmann::json::array();
            for (const auto& row : rows) {
                customers.push_back({
                    {"customer_id", row["external_customer_id"].as<std::string>()},
                    {"expected_purchases", row["expected_purchases"].as<double>()},
                    {"p_alive", row["p_alive"].as<double>()},
                    {"clv_point", row["clv_point"].as<double>()},
                    {"clv_lower", row["clv_lower"].as<double>()},
                    {"clv_upper", row["clv_upper"].as<double>()},
                    // Per spec Sec6, every row carries its data-quality flag: 'ok',
                    // 'insufficient_history', 'forecast_unavailable' (numbers are 0.0
                    // placeholders) or 'clv_unavailable' (clv_* are 0.0 placeholders).
                    // Without it a placeholder row is indistinguishable from a real
                    // p_alive=0 churn prediction.
                    {"data_quality", row["data_quality"].as<std::string>()},
                });
            }
            nlohmann::json body{{"job_id", id}, {"page", page}, {"page_size", page_size},
                                 {"total", total}, {"customers", customers}};
            callback(JsonResponse(body, drogon::k200OK));
        },
        {drogon::Get});

    // GET /jobs/{id}/summary: cohort-level aggregates and histograms for the dashboard (Phase 5
    // frontend). Computed in SQL so the browser never has to download every customer row.
    // Same id validation and 404-until-done gate as /results. Placeholder rows (see
    // data_quality in worker.cpp) are excluded from every statistic they would corrupt:
    // forecast statistics use every row except forecast_unavailable, CLV statistics use ok rows only
    // and are null when the job has no CLV (has_clv false).
    drogon::app().registerHandler(
        "/jobs/{id}/summary",
        [db](const drogon::HttpRequestPtr&,
             std::function<void(const drogon::HttpResponsePtr&)>&& callback,
             const std::string& id) {
            if (!IsValidUuidFormat(id)) {
                callback(
                    JsonResponse({{"error", "invalid job id format"}}, drogon::k400BadRequest));
                return;
            }
            auto job_rows = db->execSqlSync(
                "SELECT j.status, " + std::string(kHasClvSql) +
                    " AS has_clv, j.pit_summary::text AS pit_summary "
                    "FROM jobs j WHERE j.id = $1::uuid",
                id);
            if (job_rows.empty() || job_rows[0]["status"].as<std::string>() != "done") {
                callback(
                    JsonResponse({{"error", "job not found or not done"}}, drogon::k404NotFound));
                return;
            }
            // Done, so has_clv is never NULL here (kHasClvSql falls back for legacy rows).
            const bool has_clv = job_rows[0]["has_clv"].as<bool>();

            // A row's forecast (P(alive), expected purchases) is real for everything except
            // forecast_unavailable: clv_unavailable only means the spend side is undefined.
            // The CLV total and histogram count 'ok' rows only (repeat customers with a usable
            // spend estimate), so one-time buyers' CLV is deliberately not in that total.
            const std::string kValidForecast =
                "fr.data_quality IN ('ok','insufficient_history','clv_unavailable')";
            const std::string kValidClv = "fr.data_quality = 'ok'";

            auto agg = db->execSqlSync(
                "SELECT count(*)::bigint AS n, "
                "COALESCE(avg(fr.p_alive) FILTER (WHERE " + kValidForecast +
                    "), 0)::float8 AS mean_p, "
                "COALESCE(sum(fr.expected_purchases) FILTER (WHERE " + kValidForecast +
                    "), 0)::float8 AS sum_ep, "
                "COALESCE(sum(fr.clv_point) FILTER (WHERE " + kValidClv +
                    "), 0)::float8 AS sum_clv, "
                "COALESCE(bool_or(fr.clv_upper > fr.clv_lower), false) AS has_interval "
                "FROM forecast_results fr WHERE fr.job_id = $1::uuid",
                id);

            nlohmann::json quality_counts = nlohmann::json::object();
            auto q_rows = db->execSqlSync(
                "SELECT data_quality, count(*)::bigint AS n FROM forecast_results "
                "WHERE job_id = $1::uuid GROUP BY data_quality",
                id);
            for (const auto& row : q_rows) {
                quality_counts[row["data_quality"].as<std::string>()] = row["n"].as<int64_t>();
            }

            const double p_alive_hi = 1.0;
            nlohmann::json body{
                {"job_id", id},
                {"n_customers", agg[0]["n"].as<int64_t>()},
                {"quality_counts", quality_counts},
                {"mean_p_alive", agg[0]["mean_p"].as<double>()},
                {"total_expected_purchases", agg[0]["sum_ep"].as<double>()},
                {"has_clv", has_clv},
                // Without CLV the figures are 0.0 placeholders, not a real $0: null, not 0.
                {"total_clv", has_clv ? nlohmann::json(agg[0]["sum_clv"].as<double>())
                                      : nlohmann::json(nullptr)},
                // No CLV means no CLV range either, whatever the stored rows say.
                {"has_clv_interval", has_clv && agg[0]["has_interval"].as<bool>()},
                {"histograms",
                 {{"p_alive", BuildHistogram(db, id, "p_alive", kValidForecast, 10, &p_alive_hi)},
                  {"expected_purchases",
                   BuildHistogram(db, id, "expected_purchases", kValidForecast, 20, nullptr)},
                  {"clv_point", has_clv ? BuildHistogram(db, id, "clv_point", kValidClv, 20, nullptr)
                                        : nlohmann::json(nullptr)}}}};
            // Calibration diagnostic (raw backtest PITs): null when the backtest did not run,
            // and for jobs finished before jobs.pit_summary existed. A stored value of the wrong
            // shape (only the worker writes it) is reported as null rather than failing the page.
            body["pit"] = nullptr;
            if (!job_rows[0]["pit_summary"].isNull()) {
                try {
                    body["pit"] = PitSummaryResponse(
                        nlohmann::json::parse(job_rows[0]["pit_summary"].as<std::string>()));
                } catch (const nlohmann::json::exception&) {
                }
            }
            callback(JsonResponse(body, drogon::k200OK));
        },
        {drogon::Get});

    // GET /jobs/{id}/export.csv: the full (unpaginated) forecast_results for a job as CSV.
    // Same id-into-::uuid-cast pattern as /jobs/{id} and /jobs/{id}/results above, so the same
    // format check runs first, and the same job-status gate as /jobs/{id}/results: an unknown
    // or not-yet-'done' job is a 404, never a 200 with a header-only (or, for a job that
    // failed partway through writing forecast_results, a silently partial) CSV.
    //
    // Columns: customer_id, the five numeric forecast columns, and data_quality (spec Sec6's
    // per-row flag -- see /jobs/{id}/results). Free-text fields go through EscapeCsvField
    // (RFC 4180 quoting + formula-injection guard); numeric fields through FormatDouble
    // (shortest round-trip, no precision loss).
    //
    // Streamed (audit M2): Drogon's newStreamResponse pulls bytes from CsvExportStream as the
    // socket drains, and CsvExportStream fetches keyset pages of 10,000 rows on demand, so
    // neither the whole Result nor the whole CSV is ever held in memory. The first page is
    // fetched here, before the response starts, so a database failure up front is still a
    // plain 500.
    //
    // Failure contract after the first page (Task 6b): the download must FAIL, not look
    // complete. Drogon 1.9.13 offers no way to abort its own chunked stream -- returning 0 from
    // the stream callback always appends the terminating chunk, an exception escaping the
    // callback terminates the event loop, and forceClose() from inside the callback still lets
    // that terminating chunk be written to the still-open socket. So for HTTP/1.1 the export
    // frames its own chunks (CsvExportStream::Read) and the response is marked close-connection,
    // which makes Drogon pass the bytes through unwrapped and shut the connection down when the
    // stream ends (see the handler for why the response header still says keep-alive). A
    // failure then ends the stream without the terminating chunk: a truncated chunked body,
    // which clients report as an error. HTTP/1.0 responses are never chunked; there a failure
    // still ends the body with an "#ERROR" line, and closing the connection is what ends the
    // (length-less) body at all, also for an HTTP/1.0 keep-alive client. Drogon resets the
    // response's close flag from the request's keep-alive state after this handler returns, so
    // a pre-sending advice (registered below) sets it again for every response carrying
    // kCloseAfterExportHeader, i.e. every export.
    drogon::app().registerPreSendingAdvice(
        [](const drogon::HttpRequestPtr&, const drogon::HttpResponsePtr& resp) {
            if (!resp->getHeader(kCloseAfterExportHeader).empty()) {
                resp->removeHeader(kCloseAfterExportHeader);
                resp->setCloseConnection(true);
            }
        });
    drogon::app().registerHandler(
        "/jobs/{id}/export.csv",
        [db](const drogon::HttpRequestPtr& req,
             std::function<void(const drogon::HttpResponsePtr&)>&& callback,
             const std::string& id) {
            if (!IsValidUuidFormat(id)) {
                callback(
                    JsonResponse({{"error", "invalid job id format"}}, drogon::k400BadRequest));
                return;
            }

            auto job_rows = db->execSqlSync("SELECT status FROM jobs WHERE id = $1::uuid", id);
            if (job_rows.empty() || job_rows[0]["status"].as<std::string>() != "done") {
                callback(
                    JsonResponse({{"error", "job not found or not done"}}, drogon::k404NotFound));
                return;
            }

            auto stream = std::make_shared<CsvExportStream>(db, id);
            stream->FillNextPage();
            const bool framed = req->getVersion() != drogon::Version::kHttp10;
            stream->SetFramed(framed);

            // Drogon's ContentType enum has no CSV entry, so the type is passed as a custom
            // string. It sets the response's single content-type line (addHeader would add a
            // second one next to Drogon's own default). The callback is called with nullptr when
            // the send finishes or is interrupted; the shared state is released with it.
            auto resp = drogon::HttpResponse::newStreamResponse(
                [stream](char* out, std::size_t len) -> std::size_t {
                    if (out == nullptr) return 0;
                    return stream->Read(out, len);
                },
                "", drogon::CT_CUSTOM, "text/csv", req);
            // Drogon adds "transfer-encoding: chunked" itself (no content-length is known);
            // with the connection closing it sends the chunks Read() frames unchanged.
            resp->setCloseConnection(true);
            resp->addHeader(kCloseAfterExportHeader, "1");
            // The connection is closed after the export all the same, but an HTTP/1.1 response
            // must not SAY "connection: close" unless the client asked for that: Node's fetch
            // (undici, used by the SvelteKit proxy) then treats the server's close as the end of
            // the body and accepts a cut-short chunked export as complete. Without that header it
            // reports the missing terminating chunk as an error (verified against undici in Node
            // 24; curl reports both cases as error 18). A server may close a persistent
            // connection after any complete response, so this is still valid HTTP. Trade-off: a
            // pooling client (undici) may try to reuse that socket for its next request before it
            // has seen the close; such a request fails on the dead socket (undici retries only
            // some idempotent cases), so an occasional follow-up request can error spuriously.
            if (framed && !ConnectionHeaderRequestsClose(req->getHeader("connection"))) {
                resp->addHeader("connection", "keep-alive");
            }
            callback(resp);
        },
        {drogon::Get});
}

}  // namespace pareto_nbd
