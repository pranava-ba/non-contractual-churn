#include <catch2/catch_test_macros.hpp>

#include <optional>
#include <sstream>
#include <stdexcept>
#include <string>

#include "pareto_nbd/queue.hpp"
#include "scoped_env.hpp"

// Every test here targets kTestJobQueueKey (or a key derived from it), never the production
// kJobQueueKey: a real `worker` process consuming the production queue while the suite runs
// would otherwise steal the test's pushed job, or the test would steal a real one.

TEST_CASE("EnqueueJob then DequeueJob round-trips a job id", "[queue]") {
    auto redis = pareto_nbd::ConnectRedis(pareto_nbd::kTestRedisUri);
    if (!redis) { SKIP("Redis not reachable at " + pareto_nbd::kTestRedisUri); }

    const std::string key = pareto_nbd::kTestJobQueueKey + ":roundtrip";
    REQUIRE(pareto_nbd::EnqueueJob(redis, "job-abc-123", key));
    auto got = pareto_nbd::DequeueJob(redis, 2, key);
    REQUIRE(got.has_value());
    REQUIRE(*got == "job-abc-123");
}

TEST_CASE("DequeueJob times out on an empty queue", "[queue]") {
    auto redis = pareto_nbd::ConnectRedis(pareto_nbd::kTestRedisUri);
    if (!redis) { SKIP("Redis not reachable at " + pareto_nbd::kTestRedisUri); }

    auto got = pareto_nbd::DequeueJob(redis, 1, pareto_nbd::kTestJobQueueKey + ":always-empty");
    REQUIRE_FALSE(got.has_value());
}

TEST_CASE("The test queue key is distinct from the production queue key", "[queue]") {
    REQUIRE(pareto_nbd::kTestJobQueueKey != pareto_nbd::kJobQueueKey);
}

TEST_CASE("EnqueueJob reports failure (false) when Redis rejects the push", "[queue]") {
    auto redis = pareto_nbd::ConnectRedis(pareto_nbd::kTestRedisUri);
    if (!redis) { SKIP("Redis not reachable at " + pareto_nbd::kTestRedisUri); }

    // A key holding a plain string makes RPUSH fail with a WRONGTYPE error reply -- a real
    // Redis-side failure, the same exception path a dropped connection takes.
    const std::string key = pareto_nbd::kTestJobQueueKey + ":wrongtype";
    redis->execCommandSync<std::string>(
        [](const drogon::nosql::RedisResult& r) { return r.getStringForDisplaying(); },
        "SET %s %s", key.c_str(), "not-a-list");
    const bool ok = pareto_nbd::EnqueueJob(redis, "job-should-fail", key);
    redis->execCommandSync<std::string>(
        [](const drogon::nosql::RedisResult& r) { return r.getStringForDisplaying(); },
        "DEL %s", key.c_str());
    REQUIRE_FALSE(ok);
}

TEST_CASE("EnqueueJob returns false for a null Redis client", "[queue]") {
    REQUIRE_FALSE(pareto_nbd::EnqueueJob(nullptr, "job-x", pareto_nbd::kTestJobQueueKey));
}

TEST_CASE("RedisUriFromEnv defaults to the dev URI and follows PARETO_REDIS_URI", "[queue][i7]") {
    {
        pareto_nbd::test::ScopedEnv env("PARETO_REDIS_URI", std::nullopt);
        REQUIRE(pareto_nbd::RedisUriFromEnv() == pareto_nbd::kTestRedisUri);
    }
    {
        pareto_nbd::test::ScopedEnv env("PARETO_REDIS_URI", "redis://10.20.30.40:6380");
        REQUIRE(pareto_nbd::RedisUriFromEnv() == "redis://10.20.30.40:6380");
    }
}

TEST_CASE("ParseRedisUri splits host, port and an optional password", "[queue][i7]") {
    auto plain = pareto_nbd::ParseRedisUri("redis://127.0.0.1:6379");
    REQUIRE(plain.host == "127.0.0.1");
    REQUIRE(plain.port == 6379);
    REQUIRE(plain.password.empty());

    auto bare = pareto_nbd::ParseRedisUri("10.0.0.5");
    REQUIRE(bare.host == "10.0.0.5");
    REQUIRE(bare.port == 6379);

    auto auth = pareto_nbd::ParseRedisUri("redis://:s3cret@10.0.0.5:6380");
    REQUIRE(auth.host == "10.0.0.5");
    REQUIRE(auth.port == 6380);
    REQUIRE(auth.password == "s3cret");

    auto user = pareto_nbd::ParseRedisUri("redis://default:pw@10.0.0.5");
    REQUIRE(user.password == "pw");
    REQUIRE(user.port == 6379);
    REQUIRE_FALSE(user.ipv6);
}

// Hardening Task 6b: strict parsing. A typo used to become a silently wrong endpoint
// ("6379abc" -> 6379, "99999" -> 34463 after the uint16_t cast).
TEST_CASE("ParseRedisUri accepts a port only when it is an integer in 1..65535",
          "[queue][6b]") {
    REQUIRE(pareto_nbd::ParseRedisUri("redis://10.0.0.5:1").port == 1);
    REQUIRE(pareto_nbd::ParseRedisUri("redis://10.0.0.5:65535").port == 65535);
    for (const char* bad :
         {"redis://10.0.0.5:6379abc", "redis://10.0.0.5:99999", "redis://10.0.0.5:65536",
          "redis://10.0.0.5:0", "redis://10.0.0.5:", "redis://10.0.0.5:-1",
          "redis://10.0.0.5:+6379", "redis://10.0.0.5: 6379", "redis://10.0.0.5:6379/0"}) {
        INFO(bad);
        REQUIRE_THROWS_AS(pareto_nbd::ParseRedisUri(bad), std::invalid_argument);
    }
}

TEST_CASE("ParseRedisUri percent-decodes the password", "[queue][6b]") {
    // '@', ':' and '%' in a password must be percent-encoded in a URI.
    auto ep = pareto_nbd::ParseRedisUri("redis://:p%40ss%3Aw%25rd@10.0.0.5:6380");
    REQUIRE(ep.password == "p@ss:w%rd");
    REQUIRE(ep.host == "10.0.0.5");
    REQUIRE(ep.port == 6380);
    REQUIRE(pareto_nbd::ParseRedisUri("redis://user:%7e%7E@10.0.0.5").password == "~~");
    for (const char* bad : {"redis://:bad%zz@10.0.0.5", "redis://:bad%4@10.0.0.5",
                            "redis://:bad%@10.0.0.5"}) {
        INFO(bad);
        REQUIRE_THROWS_AS(pareto_nbd::ParseRedisUri(bad), std::invalid_argument);
    }
}

TEST_CASE("ParseRedisUri handles bracketed IPv6 hosts", "[queue][6b]") {
    auto v6 = pareto_nbd::ParseRedisUri("redis://[::1]:6380");
    REQUIRE(v6.host == "::1");
    REQUIRE(v6.port == 6380);
    REQUIRE(v6.ipv6);
    auto v6_default = pareto_nbd::ParseRedisUri("redis://:pw@[fd00::5]");
    REQUIRE(v6_default.host == "fd00::5");
    REQUIRE(v6_default.port == 6379);
    REQUIRE(v6_default.password == "pw");
    REQUIRE(v6_default.ipv6);
    // Unbracketed IPv6 is ambiguous (which colon starts the port?), and a bracket must close.
    for (const char* bad : {"redis://::1:6379", "redis://[::1", "redis://[::1]x",
                            "redis://[]:6379", "redis://[::1]:"}) {
        INFO(bad);
        REQUIRE_THROWS_AS(pareto_nbd::ParseRedisUri(bad), std::invalid_argument);
    }
}

TEST_CASE("ParseRedisUri rejects empty hosts and foreign schemes with a clear message",
          "[queue][6b]") {
    for (const char* bad : {"", "redis://", "redis://:pw@", "redis://:6379", "http://10.0.0.5",
                            "rediss://10.0.0.5"}) {
        INFO(bad);
        REQUIRE_THROWS_AS(pareto_nbd::ParseRedisUri(bad), std::invalid_argument);
    }
    try {
        pareto_nbd::ParseRedisUri("redis://10.0.0.5:6379abc");
        FAIL("no exception");
    } catch (const std::invalid_argument& e) {
        const std::string msg = e.what();
        INFO(msg);
        REQUIRE(msg.find("port") != std::string::npos);
        REQUIRE(msg.find("6379abc") != std::string::npos);
    }
    // The password is never echoed in an error message.
    try {
        pareto_nbd::ParseRedisUri("redis://:topsecret@10.0.0.5:bad");
        FAIL("no exception");
    } catch (const std::invalid_argument& e) {
        REQUIRE(std::string(e.what()).find("topsecret") == std::string::npos);
    }
}

// 6b review fix: trantor::InetAddress silently turns a host it cannot parse into 0.0.0.0 --
// possibly the LOCAL Redis -- so a host that is not an IP literal must be rejected up front.
TEST_CASE("ParseRedisUri accepts only IP-literal hosts", "[queue][6b]") {
    REQUIRE(pareto_nbd::ParseRedisUri("redis://127.0.0.1:6379").host == "127.0.0.1");
    REQUIRE(pareto_nbd::ParseRedisUri("redis://[::1]:6379").host == "::1");
    REQUIRE(pareto_nbd::ParseRedisUri("redis://[fd00::5]").host == "fd00::5");
    for (const char* bad : {"redis://10.0.0.5/0", "redis://localhost", "redis://cache.internal:6379",
                            "redis://300.1.1.1", "redis://10.0.0", "redis://[10.0.0.5]:6379",
                            "redis://[not-ipv6]"}) {
        INFO(bad);
        REQUIRE_THROWS_AS(pareto_nbd::ParseRedisUri(bad), std::invalid_argument);
    }
    try {
        pareto_nbd::ParseRedisUri("redis://:topsecret@cache.internal:6379");
        FAIL("no exception");
    } catch (const std::invalid_argument& e) {
        const std::string msg = e.what();
        INFO(msg);
        REQUIRE(msg.find("cache.internal") != std::string::npos);
        REQUIRE(msg.find("IP") != std::string::npos);
        REQUIRE(msg.find("topsecret") == std::string::npos);
    }
}

TEST_CASE("RedactRedisUri hides the credentials of a Redis URI", "[queue][6b]") {
    using pareto_nbd::RedactRedisUri;
    REQUIRE(RedactRedisUri("redis://:s3cret@10.0.0.5:6380") == "redis://***@10.0.0.5:6380");
    REQUIRE(RedactRedisUri("redis://default:pw@10.0.0.5") == "redis://***@10.0.0.5");
    REQUIRE(RedactRedisUri("pw@10.0.0.5") == "***@10.0.0.5");
    // An unencoded '@' in the password: everything up to the LAST '@' is hidden.
    REQUIRE(RedactRedisUri("redis://:a@b@10.0.0.5") == "redis://***@10.0.0.5");
    REQUIRE(RedactRedisUri("redis://127.0.0.1:6379") == "redis://127.0.0.1:6379");
    REQUIRE(RedactRedisUri("") == "");
}

TEST_CASE("ConnectRedis returns nullptr for an invalid URI instead of throwing", "[queue][6b]") {
    std::ostringstream err;
    REQUIRE(pareto_nbd::ConnectRedis("redis://127.0.0.1:6379abc", err) == nullptr);
    REQUIRE(err.str().find("port must be an integer") != std::string::npos);
}

// Hardening Task 6b (appendix F): the LPOS -> LRANGE fallback must really see an error reply
// as ErrorReply. A key holding a string makes both commands fail with WRONGTYPE.
TEST_CASE("Queue membership queries classify a WRONGTYPE reply as an error reply",
          "[queue][6b]") {
    auto redis = pareto_nbd::ConnectRedis(pareto_nbd::kTestRedisUri);
    if (!redis) { SKIP("Redis not reachable at " + pareto_nbd::kTestRedisUri); }
    auto display = [](const drogon::nosql::RedisResult& r) { return r.getStringForDisplaying(); };

    const std::string str_key = pareto_nbd::kTestJobQueueKey + ":6b-wrongtype";
    redis->execCommandSync<std::string>(display, "SET %s %s", str_key.c_str(), "not-a-list");
    const auto lpos_err = pareto_nbd::QueryQueuePosition(redis, "some-id", str_key);
    const auto lrange_err = pareto_nbd::QueryQueueScan(redis, "some-id", str_key);
    redis->execCommandSync<std::string>(display, "DEL %s", str_key.c_str());
    REQUIRE(lpos_err.kind == pareto_nbd::RedisReplyKind::ErrorReply);
    REQUIRE(lrange_err.kind == pareto_nbd::RedisReplyKind::ErrorReply);

    // A real list: both answer.
    const std::string list_key = pareto_nbd::kTestJobQueueKey + ":6b-list";
    REQUIRE(pareto_nbd::EnqueueJob(redis, "member-1", list_key));
    const auto lpos_yes = pareto_nbd::QueryQueuePosition(redis, "member-1", list_key);
    const auto lpos_no = pareto_nbd::QueryQueuePosition(redis, "member-2", list_key);
    const auto lrange_yes = pareto_nbd::QueryQueueScan(redis, "member-1", list_key);
    REQUIRE(pareto_nbd::DequeueJob(redis, 1, list_key) == std::optional<std::string>("member-1"));
    REQUIRE(lpos_yes.kind == pareto_nbd::RedisReplyKind::Answer);
    REQUIRE(lpos_yes.found);
    REQUIRE(lpos_no.kind == pareto_nbd::RedisReplyKind::Answer);
    REQUIRE_FALSE(lpos_no.found);
    REQUIRE(lrange_yes.kind == pareto_nbd::RedisReplyKind::Answer);
    REQUIRE(lrange_yes.found);
}
