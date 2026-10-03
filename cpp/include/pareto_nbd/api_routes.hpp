#pragma once
#include <drogon/drogon.h>
#include <nlohmann/json.hpp>

#include <memory>

#include "pareto_nbd/db.hpp"
#include "pareto_nbd/queue.hpp"
#include "pareto_nbd/storage.hpp"

namespace pareto_nbd {

// Builds a Drogon JSON response from an nlohmann::json body (this project uses nlohmann
// everywhere else; Drogon's own newHttpJsonResponse expects JsonCpp, a different library).
drogon::HttpResponsePtr JsonResponse(const nlohmann::json& body, drogon::HttpStatusCode code);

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
// fixture passes kTestSlowJobQueueKey).
void RegisterApiRoutes(std::shared_ptr<UploadStorage> storage,
                        drogon::orm::DbClientPtr db,
                        drogon::nosql::RedisClientPtr redis,
                        const std::string& queue_key = kJobQueueKey,
                        const std::string& slow_queue_key = kSlowJobQueueKey);

}  // namespace pareto_nbd
