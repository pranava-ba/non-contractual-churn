#include <drogon/drogon.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <exception>
#include <iostream>
#include <memory>
#include <string>
#include <thread>

#include "pareto_nbd/api_routes.hpp"
#include "pareto_nbd/db.hpp"
#include "pareto_nbd/queue.hpp"
#include "pareto_nbd/retention.hpp"
#include "pareto_nbd/storage.hpp"

namespace {

// Largest accepted POST /uploads body. Drogon's default (1 MB) rejected a 60k-row CSV
// (~1.6 MB) with 413, but spec §2 targets "hundreds of thousands+ rows" per upload. At the
// ~27 bytes/row of a typical customer_id,transaction_date,amount line, 100 MB is roughly
// 3-4 million rows -- comfortably above that target while still bounding a single request.
// Bodies above Drogon's 64 KB in-memory threshold are spooled to a temp file by Drogon
// itself, so this limit does not mean holding 100 MB in RAM per request before the handler
// runs.
constexpr size_t kMaxUploadBytes = 100 * 1024 * 1024;

// Event-loop (IO) thread count. Drogon defaults to ONE, and POST /uploads does synchronous
// work (ingest_csv parsing + disk writes + Postgres round trips) directly on that thread, so
// a single in-flight upload would stall every other request, /healthz included. Use the
// hardware concurrency, clamped to [2, 8]: at least 2 so one upload can never block the
// whole server even on a 1-core box (or when hardware_concurrency() reports 0, "unknown"),
// and at most 8 because the expensive estimation work lives in the separate worker process,
// not here -- more API threads than that would mostly just queue on Postgres.
size_t ApiThreadCount() {
    const unsigned hw = std::thread::hardware_concurrency();
    return std::clamp<size_t>(hw == 0 ? 2 : hw, 2, 8);
}

// Location of db/schema.sql at runtime. PARETO_NBD_SCHEMA_PATH (env) wins when set -- for a
// deployed binary that no longer sits next to its source tree (e.g. a container image);
// otherwise fall back to the source tree's db/schema.sql, baked in at compile time via the
// PARETO_NBD_DEFAULT_SCHEMA_PATH definition in CMakeLists.txt (the same idea as the test
// binary's PROJECT_ROOT_DIR).
std::string SchemaPath() {
    if (const char* env = std::getenv("PARETO_NBD_SCHEMA_PATH"); env != nullptr && *env != '\0') {
        return env;
    }
    return PARETO_NBD_DEFAULT_SCHEMA_PATH;
}

}  // namespace

int main() {
    const size_t threads = ApiThreadCount();

    // Listen address: loopback by default (the API is meant to be reached only through the
    // SvelteKit proxy on the same host); PARETO_API_HOST / PARETO_API_PORT override it.
    const std::string listen_host = pareto_nbd::ApiListenHostFromEnv();
    uint16_t listen_port = 0;
    try {
        listen_port = pareto_nbd::ApiListenPortFromEnv();
    } catch (const std::exception& e) {
        std::cerr << "api_server: " << e.what() << "\n";
        return 1;
    }

    // Same PARETO_UPLOAD_DIR resolution as the worker, so the two processes always agree on
    // where uploads live regardless of their working directories.
    std::string upload_dir;
    try {
        upload_dir = pareto_nbd::ResolveUploadDir();
    } catch (const std::exception& e) {
        std::cerr << "api_server: " << e.what() << "\n";
        return 1;
    }
    auto storage = std::make_shared<pareto_nbd::LocalDiskStorage>(upload_dir);
    // One Postgres connection per event-loop thread, so concurrent handlers don't serialize
    // on a single connection.
    // PARETO_DB_CONN / PARETO_REDIS_URI override the loopback dev defaults.
    auto db = pareto_nbd::ConnectDb(pareto_nbd::DbConnStringFromEnv(), threads);
    auto redis = pareto_nbd::ConnectRedis(pareto_nbd::RedisUriFromEnv());

    // ConnectDb/ConnectRedis return nullptr when the service is unreachable. Fail fast here
    // (same pattern as worker_main.cpp) instead of booting a server whose first real request
    // would null-dereference -- a crash Drogon's per-handler exception handling can't catch.
    if (!db || !redis) {
        std::cerr << "api_server: Postgres/Redis unreachable, exiting\n";
        return 1;
    }

    // Apply the schema at startup so a fresh `docker compose up -d` works without the test
    // suite having been run first. api_server is the ONLY process that applies it (the worker
    // only checks the version). ApplySchema runs no DDL when schema_version is already current;
    // when it must apply and a table is busy (e.g. a worker's long result transaction), each
    // attempt gives up after a 5 s lock timeout instead of blocking every jobs statement, and is
    // retried up to 6 times with backoff (1, 2, 4, 8, 16 s).
    const std::string schema_path = SchemaPath();
    try {
        pareto_nbd::ApplySchemaWithRetry(db, schema_path, 6, std::chrono::seconds(1), std::cerr);
    } catch (const std::exception& e) {
        // The long-transaction hint only when the failure really was a lock timeout.
        std::cerr << pareto_nbd::SchemaApplyFailureMessage(schema_path, e) << "\n";
        return 1;
    }

    // Uploads validate on the IO threads: leave at least one thread free for everything else
    // (/healthz, polling), and never more than kDefaultMaxConcurrentUploads by default.
    auto upload_limiter = std::make_shared<pareto_nbd::ConcurrencyLimiter>(
        pareto_nbd::MaxConcurrentUploadsFromEnv(pareto_nbd::DefaultMaxConcurrentUploads(threads),
                                                std::cerr));
    // Retention settings (PARETO_UPLOAD_RETENTION_DAYS and friends, see retention.hpp): the API
    // uses the default and maximum retention_days to validate uploads. The worker reads the same
    // variables for its sweep. Printed once so the operator sees what is in force.
    const pareto_nbd::RetentionSettings retention =
        pareto_nbd::RetentionSettingsFromEnv(std::cerr);
    std::cout << "api_server: retention: " << pareto_nbd::DescribeRetentionSettings(retention)
              << std::endl;
    pareto_nbd::RegisterApiRoutes(storage, db, redis, pareto_nbd::kJobQueueKey,
                                   pareto_nbd::kSlowJobQueueKey, upload_limiter, retention);

    drogon::app().setClientMaxBodySize(kMaxUploadBytes);
    drogon::app().setThreadNum(threads);
    // The vcpkg Drogon build logs at DEBUG by default (e.g. a "send stream with
    // transfer-encoding chunked" line for every CSV export); INFO is the default here,
    // PARETO_LOG_LEVEL (trace|debug|info|warn|error) overrides it.
    drogon::app().setLogLevel(pareto_nbd::LogLevelFromEnv());
    drogon::app().addListener(listen_host, listen_port);
    std::cout << "api_server: listening on " << listen_host << ":" << listen_port << " with "
              << threads << " IO threads" << std::endl;
    // Rows written before schema version 3 get their export key in the background, in small
    // batches, once the listener is up: startup never waits for it, and their jobs export
    // through the older join-based page query until it is done (see BackfillExportKeys).
    std::atomic<bool> backfill_stop{false};
    std::thread backfill;
    drogon::app().registerBeginningAdvice([&] {
        backfill = std::thread(
            [&] { pareto_nbd::RunExportKeyBackfill(db, backfill_stop, std::cerr); });
    });
    drogon::app().run();
    backfill_stop = true;
    if (backfill.joinable()) backfill.join();
    return 0;
}
