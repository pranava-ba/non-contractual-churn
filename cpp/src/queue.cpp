#include "pareto_nbd/queue.hpp"

#include <chrono>
#include <cstdint>
#include <future>

namespace pareto_nbd {

namespace {

// Splits a "redis://host:port" (or bare "host:port", or bare "host") URI into its host and
// port parts. RedisClient::newRedisClient takes a trantor::InetAddress, not a URI string
// directly, so this is the glue between the two. Not a general URI parser -- adequate for
// this project's own kTestRedisUri and docker-compose-style host:port strings only.
void ParseRedisUri(const std::string& redis_uri, std::string* host, uint16_t* port) {
    std::string rest = redis_uri;
    const std::string scheme = "redis://";
    if (rest.rfind(scheme, 0) == 0) {
        rest = rest.substr(scheme.size());
    }

    auto colon_pos = rest.find(':');
    if (colon_pos == std::string::npos) {
        *host = rest;
        *port = 6379;
    } else {
        *host = rest.substr(0, colon_pos);
        *port = static_cast<uint16_t>(std::stoi(rest.substr(colon_pos + 1)));
    }
}

}  // namespace

drogon::nosql::RedisClientPtr ConnectRedis(const std::string& redis_uri) {
    try {
        std::string host;
        uint16_t port = 6379;
        ParseRedisUri(redis_uri, &host, &port);

        auto redis = drogon::nosql::RedisClient::newRedisClient(
            trantor::InetAddress(host, port), 1 /* connection pool size */);
        // newRedisClient connects asynchronously; force a real round trip with a short
        // deadline so an unreachable Redis fails fast instead of hanging.
        auto promise = std::make_shared<std::promise<bool>>();
        auto future = promise->get_future();
        redis->execCommandAsync(
            [promise](const drogon::nosql::RedisResult&) { promise->set_value(true); },
            [promise](const drogon::nosql::RedisException&) { promise->set_value(false); },
            "PING");
        if (future.wait_for(std::chrono::seconds(2)) != std::future_status::ready ||
            !future.get()) {
            return nullptr;
        }
        return redis;
    } catch (...) {
        return nullptr;
    }
}

bool EnqueueJob(drogon::nosql::RedisClientPtr redis, const std::string& job_id,
                const std::string& queue_key) {
    if (!redis) { return false; }
    auto promise = std::make_shared<std::promise<bool>>();
    auto future = promise->get_future();
    redis->execCommandAsync(
        [promise](const drogon::nosql::RedisResult&) { promise->set_value(true); },
        // An error reply (e.g. WRONGTYPE) or a broken connection both land here -- previously
        // this completed the promise exactly like success, so a failed RPUSH was invisible.
        [promise](const drogon::nosql::RedisException&) { promise->set_value(false); },
        "RPUSH %s %s", queue_key.c_str(), job_id.c_str());
    // Bounded wait: a Redis that silently stops responding must not hang the request thread
    // forever. The promise is shared_ptr-owned, so a late callback after this returns is safe.
    if (future.wait_for(std::chrono::seconds(5)) != std::future_status::ready) {
        return false;
    }
    return future.get();
}

std::optional<std::string> DequeueJob(drogon::nosql::RedisClientPtr redis, int timeout_seconds,
                                      const std::string& queue_key) {
    auto promise = std::make_shared<std::promise<std::optional<std::string>>>();
    auto future = promise->get_future();
    redis->execCommandAsync(
        [promise](const drogon::nosql::RedisResult& r) {
            // BLPOP replies with a 2-element array [key, value] on success, nil on timeout.
            // Anything else unexpected is treated like a timeout rather than letting
            // asArray()/asString() throw on Redis's own loop thread (which would leave this
            // promise unset and block the caller forever).
            if (r.type() != drogon::nosql::RedisResultType::kArray) {
                promise->set_value(std::nullopt);
                return;
            }
            auto arr = r.asArray();
            if (arr.size() < 2 || arr[1].type() != drogon::nosql::RedisResultType::kString) {
                promise->set_value(std::nullopt);
                return;
            }
            promise->set_value(arr[1].asString());
        },
        [promise](const drogon::nosql::RedisException&) { promise->set_value(std::nullopt); },
        "BLPOP %s %d", queue_key.c_str(), timeout_seconds);
    return future.get();
}

namespace {

// Runs one Redis command and hands its reply to `read` on the Redis loop thread; returns what
// `read` produced, or nullopt on an error reply, a broken connection or a 5-second timeout.
template <typename Read, typename... Args>
std::optional<bool> QueryBool(const drogon::nosql::RedisClientPtr& redis, Read read,
                              const char* format, Args... args) {
    auto promise = std::make_shared<std::promise<std::optional<bool>>>();
    auto future = promise->get_future();
    redis->execCommandAsync(
        [promise, read](const drogon::nosql::RedisResult& r) {
            try {
                promise->set_value(read(r));
            } catch (...) {
                promise->set_value(std::nullopt);
            }
        },
        [promise](const drogon::nosql::RedisException&) { promise->set_value(std::nullopt); },
        format, args...);
    if (future.wait_for(std::chrono::seconds(5)) != std::future_status::ready) {
        return std::nullopt;
    }
    return future.get();
}

}  // namespace

std::optional<bool> IsInQueue(drogon::nosql::RedisClientPtr redis, const std::string& job_id,
                              const std::string& queue_key) {
    if (!redis) { return std::nullopt; }
    // LPOS replies with the index (integer) or nil.
    auto found = QueryBool(
        redis,
        [](const drogon::nosql::RedisResult& r) -> std::optional<bool> {
            if (r.type() == drogon::nosql::RedisResultType::kNil) return false;
            if (r.type() == drogon::nosql::RedisResultType::kInteger) return true;
            return std::nullopt;
        },
        "LPOS %s %s", queue_key.c_str(), job_id.c_str());
    if (found) { return found; }
    // Fallback for a Redis without LPOS (before 6.0.6): scan the whole list.
    return QueryBool(
        redis,
        [job_id](const drogon::nosql::RedisResult& r) -> std::optional<bool> {
            if (r.type() != drogon::nosql::RedisResultType::kArray) return std::nullopt;
            for (const auto& item : r.asArray()) {
                if (item.type() == drogon::nosql::RedisResultType::kString &&
                    item.asString() == job_id) {
                    return true;
                }
            }
            return false;
        },
        "LRANGE %s 0 -1", queue_key.c_str());
}

}  // namespace pareto_nbd
