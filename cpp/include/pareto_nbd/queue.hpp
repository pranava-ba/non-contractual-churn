#pragma once
#include <drogon/nosql/RedisClient.h>
#include <cstdint>
#include <functional>
#include <iostream>
#include <ostream>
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
// parts RedisClient::newRedisClient takes. host must be an IP literal, checked with inet_pton
// (trantor::InetAddress does not resolve names and would silently turn one into 0.0.0.0, i.e.
// possibly the local Redis); an IPv6 address must be bracketed ("redis://[::1]:6379"). The
// password is percent-decoded (write '@' as %40, ':' as %3A, '%' as %25); a user name is
// accepted and ignored. The port must be a plain integer in 1..65535 with nothing after it (no
// "/db" path). Anything else -- another scheme, an empty host, a malformed port or percent
// escape -- throws std::invalid_argument with a message saying what is wrong (never echoing the
// password). Not a general URI parser.
struct RedisEndpoint {
    std::string host;
    uint16_t port = 6379;
    std::string password;
    bool ipv6 = false;  // host was a bracketed IPv6 literal
};
RedisEndpoint ParseRedisUri(const std::string& redis_uri);

// redis_uri with everything before the host's '@' (user name and password) replaced by "***",
// for logging: "redis://:pw@10.0.0.5:6379" -> "redis://***@10.0.0.5:6379". A URI without
// credentials is returned unchanged.
std::string RedactRedisUri(const std::string& redis_uri);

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
// redis_uri is parsed by ParseRedisUri; an invalid one also yields nullptr, after the reason is
// written to `err` (stderr by default).
drogon::nosql::RedisClientPtr ConnectRedis(const std::string& redis_uri,
                                           std::ostream& err = std::cerr);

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
// when Redis could not answer. Uses LPOS (Redis >= 6.0.6) and falls back to scanning the list
// with LRANGE only when Redis rejects LPOS with an error reply; a timeout or broken connection is
// nullopt straight away (see ResolveQueueMembership).
std::optional<bool> IsInQueue(drogon::nosql::RedisClientPtr redis, const std::string& job_id,
                              const std::string& queue_key);

// How one Redis membership query ended: Redis answered, Redis rejected the command (an error
// reply, or a reply of an unexpected shape), or no reply arrived (timeout, broken connection).
enum class RedisReplyKind { Answer, ErrorReply, NoReply };
struct QueueQuery {
    RedisReplyKind kind = RedisReplyKind::NoReply;
    bool found = false;  // meaningful only for Answer
};

// The two Redis queries IsInQueue combines, exposed so the classification of real replies can
// be tested: LPOS queue_key job_id (Answer: found = an index came back, not found = nil) and
// LRANGE queue_key 0 -1 scanned for job_id. A Redis error reply (e.g. WRONGTYPE, or LPOS on a
// Redis older than 6.0.6) is ErrorReply; a broken connection or the 5-second timeout is NoReply.
QueueQuery QueryQueuePosition(const drogon::nosql::RedisClientPtr& redis,
                              const std::string& job_id, const std::string& queue_key);
QueueQuery QueryQueueScan(const drogon::nosql::RedisClientPtr& redis, const std::string& job_id,
                          const std::string& queue_key);

// IsInQueue's decision rule, split out so it can be tested without a misbehaving Redis: runs
// `lpos`; an Answer is final; only an ErrorReply runs `lrange` (whose Answer is final, anything
// else nullopt); a NoReply returns nullopt without running `lrange`.
std::optional<bool> ResolveQueueMembership(const std::function<QueueQuery()>& lpos,
                                           const std::function<QueueQuery()>& lrange);

}  // namespace pareto_nbd
