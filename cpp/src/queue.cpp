#include "pareto_nbd/queue.hpp"

#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <functional>
#include <future>

namespace pareto_nbd {

std::string RedisUriFromEnv() {
    const char* env = std::getenv("PARETO_REDIS_URI");
    return (env != nullptr && *env != '\0') ? std::string(env) : kTestRedisUri;
}

RedisEndpoint ParseRedisUri(const std::string& redis_uri) {
    RedisEndpoint out;
    std::string rest = redis_uri;
    const std::string scheme = "redis://";
    if (rest.rfind(scheme, 0) == 0) {
        rest = rest.substr(scheme.size());
    }
    // Optional "[user]:password@" (or "password@") credentials before the host.
    if (auto at = rest.rfind('@'); at != std::string::npos) {
        const std::string userinfo = rest.substr(0, at);
        rest = rest.substr(at + 1);
        const auto colon = userinfo.find(':');
        out.password = colon == std::string::npos ? userinfo : userinfo.substr(colon + 1);
    }

    auto colon_pos = rest.find(':');
    if (colon_pos == std::string::npos) {
        out.host = rest;
    } else {
        out.host = rest.substr(0, colon_pos);
        out.port = static_cast<uint16_t>(std::stoi(rest.substr(colon_pos + 1)));
    }
    return out;
}

drogon::nosql::RedisClientPtr ConnectRedis(const std::string& redis_uri) {
    try {
        const RedisEndpoint ep = ParseRedisUri(redis_uri);

        auto redis = drogon::nosql::RedisClient::newRedisClient(
            trantor::InetAddress(ep.host, ep.port), 1 /* connection pool size */, ep.password);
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

// Runs one Redis command and hands its reply to `read` on the Redis loop thread. The result says
// whether Redis answered (`read` produced a value), rejected the command with an error reply (or
// answered with something `read` cannot interpret), or did not answer at all: a broken
// connection or the 5-second timeout.
template <typename Read, typename... Args>
QueueQuery QueryQueue(const drogon::nosql::RedisClientPtr& redis, Read read, const char* format,
                      Args... args) {
    auto promise = std::make_shared<std::promise<QueueQuery>>();
    auto future = promise->get_future();
    redis->execCommandAsync(
        [promise, read](const drogon::nosql::RedisResult& r) {
            try {
                const std::optional<bool> v = read(r);
                promise->set_value(v ? QueueQuery{RedisReplyKind::Answer, *v}
                                     : QueueQuery{RedisReplyKind::ErrorReply, false});
            } catch (...) {
                promise->set_value(QueueQuery{RedisReplyKind::ErrorReply, false});
            }
        },
        [promise](const drogon::nosql::RedisException& e) {
            promise->set_value(QueueQuery{e.code() == drogon::nosql::RedisErrorCode::kRedisError
                                              ? RedisReplyKind::ErrorReply
                                              : RedisReplyKind::NoReply,
                                          false});
        },
        format, args...);
    if (future.wait_for(std::chrono::seconds(5)) != std::future_status::ready) {
        return QueueQuery{RedisReplyKind::NoReply, false};
    }
    return future.get();
}

}  // namespace

std::optional<bool> ResolveQueueMembership(const std::function<QueueQuery()>& lpos,
                                           const std::function<QueueQuery()>& lrange) {
    const QueueQuery first = lpos();
    if (first.kind == RedisReplyKind::Answer) return first.found;
    // Only a command Redis rejected (LPOS is unknown before 6.0.6) is worth retrying another way.
    // No reply at all means Redis is unreachable or stalled: a second 5-second round trip would
    // only double the wait, so the membership is simply unknown.
    if (first.kind == RedisReplyKind::NoReply) return std::nullopt;
    const QueueQuery second = lrange();
    if (second.kind == RedisReplyKind::Answer) return second.found;
    return std::nullopt;
}

std::optional<bool> IsInQueue(drogon::nosql::RedisClientPtr redis, const std::string& job_id,
                              const std::string& queue_key) {
    if (!redis) { return std::nullopt; }
    return ResolveQueueMembership(
        [&] {
            // LPOS replies with the index (integer) or nil.
            return QueryQueue(
                redis,
                [](const drogon::nosql::RedisResult& r) -> std::optional<bool> {
                    if (r.type() == drogon::nosql::RedisResultType::kNil) return false;
                    if (r.type() == drogon::nosql::RedisResultType::kInteger) return true;
                    return std::nullopt;
                },
                "LPOS %s %s", queue_key.c_str(), job_id.c_str());
        },
        [&] {
            // Fallback for a Redis without LPOS (before 6.0.6): scan the whole list.
            return QueryQueue(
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
        });
}

}  // namespace pareto_nbd
