#pragma once
#include <drogon/nosql/RedisClient.h>
#include <cstdint>
#include <optional>
#include <string>

namespace pareto_nbd {

// Local dev Redis URI, matching docker-compose.yml's redis service (Task 1). The test binary
// always uses it; the api_server and worker binaries use RedisUriFromEnv().
inline const std::string kTestRedisUri = "redis://127.0.0.1:6379";

// The Redis URI for api_server and worker: PARETO_REDIS_URI when set and non-empty, else the
// dev default kTestRedisUri. The dev Redis has no password, so it must stay on loopback; any
// other deployment should set `requirepass` (see CHANGELOG).
std::string RedisUriFromEnv();

// "redis://[[user]:password@]host[:port]" (scheme optional, port default 6379) split into the
// parts RedisClient::newRedisClient takes. host must be an IP address (trantor::InetAddress
// does not resolve names). Not a general URI parser.
struct RedisEndpoint {
    std::string host;
    uint16_t port = 6379;
    std::string password;
};
RedisEndpoint ParseRedisUri(const std::string& redis_uri);

// The production job queue: POST /uploads pushes here and the real `worker` binary consumes
// from here. Every production caller uses this key via EnqueueJob/DequeueJob's defaults.
inline const std::string kJobQueueKey = "pareto_nbd:jobs:queue";

// A separate queue key for the test binary (the shared test server fixture's /uploads route,
// and the queue/upload/integration tests that dequeue from it). Kept distinct from
// kJobQueueKey so running the test suite while a real `worker` process is live can never have
// that worker steal a test's job (or a test steal a real job) -- both share one Redis.
inline const std::string kTestJobQueueKey = "pareto_nbd:jobs:test_queue";

// The production slow lane: every job whose fit will be MCMC (explicit/auto high-precision fits
// and all refits) is pushed here, so a long MCMC run (up to PARETO_MCMC_TIMEOUT_S) never blocks
// quick jobs waiting on kJobQueueKey. The real `worker` runs separate loops per lane.
inline const std::string kSlowJobQueueKey = "pareto_nbd:jobs:slow_queue";

// The slow-lane counterpart of kTestJobQueueKey, isolated for the same reason: a live `worker`
// consuming kSlowJobQueueKey must never steal a test's job (or vice versa).
inline const std::string kTestSlowJobQueueKey = "pareto_nbd:jobs:test_slow_queue";

// Connects synchronously (a short-timeout PING) so callers can detect "Redis isn't running"
// up front and SKIP their test, rather than hanging on Drogon's async retry loop. Returns
// nullptr on failure instead of throwing -- this is a reachability probe, not a runtime
// connection (the returned RedisClientPtr, once obtained, is used for real async calls).
// redis_uri must look like "redis://host:port"; the scheme and port are optional.
drogon::nosql::RedisClientPtr ConnectRedis(const std::string& redis_uri);

// Pushes job_id onto the tail of queue_key (RPUSH; the production queue unless a caller
// explicitly passes another key). Blocks the calling thread until the write is acknowledged,
// fails, or a 5-second deadline passes. Returns true only when Redis acknowledged the push;
// false on any failure (Redis error reply, broken connection, timeout) -- the caller must
// treat false as "this job will never be picked up". Returns a bool rather than throwing,
// matching ConnectDb/ConnectRedis's existing report-failure-by-return-value convention.
[[nodiscard]] bool EnqueueJob(drogon::nosql::RedisClientPtr redis, const std::string& job_id,
                              const std::string& queue_key = kJobQueueKey);

// Blocking pop (Redis BLPOP) with a timeout in seconds; std::nullopt on timeout, the job id
// string otherwise. A timeout, not an infinite block, is what lets the worker's loop (Task
// 6) periodically check for a shutdown signal between dequeue attempts.
// queue_key defaults to the production queue (see kTestJobQueueKey for tests).
std::optional<std::string> DequeueJob(drogon::nosql::RedisClientPtr redis, int timeout_seconds,
                                      const std::string& queue_key = kJobQueueKey);

// Whether job_id is currently an entry of the Redis list queue_key: true / false, or nullopt
// when Redis could not answer (error reply, broken connection, 5-second timeout). Uses LPOS
// (Redis >= 6.0.6) and falls back to scanning the list with LRANGE if LPOS is rejected.
std::optional<bool> IsInQueue(drogon::nosql::RedisClientPtr redis, const std::string& job_id,
                              const std::string& queue_key);

}  // namespace pareto_nbd
