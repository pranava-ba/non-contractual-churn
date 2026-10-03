#include "pareto_nbd/queue.hpp"

// inet_pton. queue.hpp's Drogon/trantor headers already include these (trantor/net/
// InetAddress.h), so on Windows <ws2tcpip.h> is in the right place relative to <windows.h>.
#ifdef _WIN32
#include <ws2tcpip.h>
#else
#include <arpa/inet.h>
#include <netinet/in.h>
#endif

#include <charconv>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <functional>
#include <future>
#include <iostream>
#include <stdexcept>
#include <string_view>

namespace pareto_nbd {

std::string RedisUriFromEnv() {
    const char* env = std::getenv("PARETO_REDIS_URI");
    return (env != nullptr && *env != '\0') ? std::string(env) : kTestRedisUri;
}

namespace {

int HexValue(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

// Decodes %XX escapes. The input is a password, so the error never quotes it.
std::string PercentDecodePassword(std::string_view s) {
    std::string out;
    out.reserve(s.size());
    for (size_t i = 0; i < s.size(); ++i) {
        if (s[i] != '%') {
            out.push_back(s[i]);
            continue;
        }
        const int hi = i + 1 < s.size() ? HexValue(s[i + 1]) : -1;
        const int lo = i + 2 < s.size() ? HexValue(s[i + 2]) : -1;
        if (hi < 0 || lo < 0) {
            throw std::invalid_argument(
                "invalid Redis URI: the password has a malformed percent escape (each '%' must "
                "be followed by two hex digits; write a literal '%' as %25)");
        }
        out.push_back(static_cast<char>(hi * 16 + lo));
        i += 2;
    }
    return out;
}

uint16_t ParseRedisPort(std::string_view s) {
    unsigned long value = 0;
    const auto [ptr, ec] = std::from_chars(s.data(), s.data() + s.size(), value);
    if (s.empty() || ec != std::errc() || ptr != s.data() + s.size() || value < 1 ||
        value > 65535) {
        throw std::invalid_argument("invalid Redis URI: port must be an integer in 1..65535, got '" +
                                    std::string(s) + "'");
    }
    return static_cast<uint16_t>(value);
}

}  // namespace

RedisEndpoint ParseRedisUri(const std::string& redis_uri) {
    RedisEndpoint out;
    std::string_view rest = redis_uri;
    constexpr std::string_view kScheme = "redis://";
    if (rest.substr(0, kScheme.size()) == kScheme) {
        rest.remove_prefix(kScheme.size());
    } else if (rest.find("://") != std::string_view::npos) {
        throw std::invalid_argument("invalid Redis URI: only the redis:// scheme is supported");
    }
    // Optional "[user]:password@" (or "password@") credentials before the host. The last '@'
    // separates them: a literal '@' in the password should be written %40, but an unencoded one
    // still parses.
    if (const auto at = rest.rfind('@'); at != std::string_view::npos) {
        const std::string_view userinfo = rest.substr(0, at);
        rest.remove_prefix(at + 1);
        const auto colon = userinfo.find(':');
        out.password = PercentDecodePassword(
            colon == std::string_view::npos ? userinfo : userinfo.substr(colon + 1));
    }

    std::string_view port;
    bool has_port = false;
    if (!rest.empty() && rest.front() == '[') {
        // Bracketed IPv6 literal: "[::1]" or "[::1]:6380".
        const auto close = rest.find(']');
        if (close == std::string_view::npos) {
            throw std::invalid_argument("invalid Redis URI: '[' without a closing ']' in the host");
        }
        out.host = std::string(rest.substr(1, close - 1));
        out.ipv6 = true;
        const std::string_view after = rest.substr(close + 1);
        if (!after.empty()) {
            if (after.front() != ':') {
                throw std::invalid_argument(
                    "invalid Redis URI: expected ':<port>' after the bracketed host, got '" +
                    std::string(after) + "'");
            }
            port = after.substr(1);
            has_port = true;
        }
    } else {
        const auto colon = rest.find(':');
        if (colon != std::string_view::npos && rest.find(':', colon + 1) != std::string_view::npos) {
            throw std::invalid_argument(
                "invalid Redis URI: an IPv6 host must be in brackets, e.g. redis://[::1]:6379");
        }
        out.host = std::string(rest.substr(0, colon));
        if (colon != std::string_view::npos) {
            port = rest.substr(colon + 1);
            has_port = true;
        }
    }
    if (out.host.empty()) {
        throw std::invalid_argument("invalid Redis URI: the host is empty");
    }
    // trantor::InetAddress does not resolve names: a host inet_pton cannot parse silently
    // becomes 0.0.0.0 (possibly the LOCAL Redis), so anything but an IP literal is an error.
    in6_addr addr_buf{};
    if (inet_pton(out.ipv6 ? AF_INET6 : AF_INET, out.host.c_str(), &addr_buf) != 1) {
        throw std::invalid_argument(
            "invalid Redis URI: host '" + out.host + "' is not an " +
            (out.ipv6 ? "IPv6" : "IPv4") +
            " address (host names are not resolved; use an IP literal, IPv6 in brackets)");
    }
    if (has_port) out.port = ParseRedisPort(port);
    return out;
}

std::string RedactRedisUri(const std::string& redis_uri) {
    const auto at = redis_uri.rfind('@');
    if (at == std::string::npos) return redis_uri;
    constexpr std::string_view kScheme = "redis://";
    const std::string_view uri = redis_uri;
    const size_t start = uri.substr(0, kScheme.size()) == kScheme ? kScheme.size() : 0;
    return redis_uri.substr(0, start) + "***" + redis_uri.substr(at);
}

drogon::nosql::RedisClientPtr ConnectRedis(const std::string& redis_uri, std::ostream& err) {
    RedisEndpoint ep;
    try {
        ep = ParseRedisUri(redis_uri);
    } catch (const std::invalid_argument& e) {
        err << e.what() << "\n";
        return nullptr;
    }
    try {
        auto redis = drogon::nosql::RedisClient::newRedisClient(
            trantor::InetAddress(ep.host, ep.port, ep.ipv6), 1 /* connection pool size */,
            ep.password);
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
    if (!redis) return QueueQuery{RedisReplyKind::NoReply, false};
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

QueueQuery QueryQueuePosition(const drogon::nosql::RedisClientPtr& redis,
                              const std::string& job_id, const std::string& queue_key) {
    // LPOS replies with the index (integer) or nil.
    return QueryQueue(
        redis,
        [](const drogon::nosql::RedisResult& r) -> std::optional<bool> {
            if (r.type() == drogon::nosql::RedisResultType::kNil) return false;
            if (r.type() == drogon::nosql::RedisResultType::kInteger) return true;
            return std::nullopt;
        },
        "LPOS %s %s", queue_key.c_str(), job_id.c_str());
}

QueueQuery QueryQueueScan(const drogon::nosql::RedisClientPtr& redis, const std::string& job_id,
                          const std::string& queue_key) {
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
}

std::optional<bool> IsInQueue(drogon::nosql::RedisClientPtr redis, const std::string& job_id,
                              const std::string& queue_key) {
    if (!redis) { return std::nullopt; }
    return ResolveQueueMembership(
        [&] { return QueryQueuePosition(redis, job_id, queue_key); },
        // Fallback for a Redis without LPOS (before 6.0.6): scan the whole list.
        [&] { return QueryQueueScan(redis, job_id, queue_key); });
}

}  // namespace pareto_nbd
