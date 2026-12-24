#include <catch2/catch_test_macros.hpp>
#include <drogon/HttpClient.h>
#include <drogon/drogon.h>
#include <nlohmann/json.hpp>

#include <atomic>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <memory>
#include <sstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include "pareto_nbd/api_routes.hpp"
#include "pareto_nbd/db.hpp"
#include "pareto_nbd/queue.hpp"
#include "pareto_nbd/storage.hpp"
#include "job_cleanup.hpp"
#include "scoped_env.hpp"
#include "test_server_fixture.hpp"

// Hardening Task 3: env-driven listen address (audit I7) and the upload concurrency cap
// (audit M3).

using pareto_nbd::test::ScopedEnv;

TEST_CASE("API listen host and port default to loopback:8080 and follow the environment",
          "[api][config][i7]") {
    {
        ScopedEnv host("PARETO_API_HOST", std::nullopt);
        ScopedEnv port("PARETO_API_PORT", std::nullopt);
        REQUIRE(pareto_nbd::ApiListenHostFromEnv() == "127.0.0.1");
        REQUIRE(pareto_nbd::ApiListenPortFromEnv() == 8080);
    }
    {
        ScopedEnv host("PARETO_API_HOST", "0.0.0.0");
        ScopedEnv port("PARETO_API_PORT", "9090");
        REQUIRE(pareto_nbd::ApiListenHostFromEnv() == "0.0.0.0");
        REQUIRE(pareto_nbd::ApiListenPortFromEnv() == 9090);
    }
    // A port that is not a number in 1..65535 is a configuration error, not a silent default.
    for (const char* bad : {"abc", "0", "65536", "-1", "80x"}) {
        INFO("PARETO_API_PORT=" << bad);
        ScopedEnv port("PARETO_API_PORT", std::string(bad));
        REQUIRE_THROWS_AS(pareto_nbd::ApiListenPortFromEnv(), std::invalid_argument);
    }
}

TEST_CASE("the upload concurrency cap defaults to 4 and follows the environment",
          "[api][config][m3]") {
    {
        ScopedEnv cap("PARETO_MAX_CONCURRENT_UPLOADS", std::nullopt);
        REQUIRE(pareto_nbd::MaxConcurrentUploadsFromEnv() == 4);
    }
    {
        ScopedEnv cap("PARETO_MAX_CONCURRENT_UPLOADS", "2");
        REQUIRE(pareto_nbd::MaxConcurrentUploadsFromEnv() == 2);
    }
    // Junk or a non-positive value falls back to the default rather than disabling uploads, and
    // says so (Task 6b): a typo must not be silently ignored.
    for (const char* bad : {"abc", "0", "-3", "8x"}) {
        INFO(bad);
        ScopedEnv cap("PARETO_MAX_CONCURRENT_UPLOADS", std::string(bad));
        std::ostringstream warn;
        REQUIRE(pareto_nbd::MaxConcurrentUploadsFromEnv(warn) == 4);
        REQUIRE(warn.str().find("PARETO_MAX_CONCURRENT_UPLOADS") != std::string::npos);
        REQUIRE(warn.str().find(std::string("'") + bad + "'") != std::string::npos);
    }
    // Valid or unset values warn about nothing.
    {
        ScopedEnv cap("PARETO_MAX_CONCURRENT_UPLOADS", "3");
        std::ostringstream warn;
        REQUIRE(pareto_nbd::MaxConcurrentUploadsFromEnv(warn) == 3);
        REQUIRE(warn.str().empty());
    }
    {
        ScopedEnv cap("PARETO_MAX_CONCURRENT_UPLOADS", std::nullopt);
        std::ostringstream warn;
        REQUIRE(pareto_nbd::MaxConcurrentUploadsFromEnv(warn) == 4);
        REQUIRE(warn.str().empty());
    }
}

TEST_CASE("the default upload cap leaves an IO thread free and is at most 4", "[api][config][m3]") {
    REQUIRE(pareto_nbd::DefaultMaxConcurrentUploads(0) == 1);
    REQUIRE(pareto_nbd::DefaultMaxConcurrentUploads(1) == 1);
    REQUIRE(pareto_nbd::DefaultMaxConcurrentUploads(2) == 1);
    REQUIRE(pareto_nbd::DefaultMaxConcurrentUploads(3) == 2);
    REQUIRE(pareto_nbd::DefaultMaxConcurrentUploads(5) == 4);
    REQUIRE(pareto_nbd::DefaultMaxConcurrentUploads(8) == 4);
    // The derived default is what an unset or invalid env value falls back to.
    {
        ScopedEnv cap("PARETO_MAX_CONCURRENT_UPLOADS", std::nullopt);
        std::ostringstream warn;
        REQUIRE(pareto_nbd::MaxConcurrentUploadsFromEnv(2, warn) == 2);
    }
    {
        ScopedEnv cap("PARETO_MAX_CONCURRENT_UPLOADS", "junk");
        std::ostringstream warn;
        REQUIRE(pareto_nbd::MaxConcurrentUploadsFromEnv(3, warn) == 3);
        REQUIRE(warn.str().find("default of 3") != std::string::npos);
    }
    {
        ScopedEnv cap("PARETO_MAX_CONCURRENT_UPLOADS", "7");
        std::ostringstream warn;
        REQUIRE(pareto_nbd::MaxConcurrentUploadsFromEnv(2, warn) == 7);
    }
}

TEST_CASE("PARETO_LOG_LEVEL selects api_server's log level, default info", "[api][config][6b]") {
    using L = trantor::Logger;
    REQUIRE(pareto_nbd::ParseLogLevel("trace") == L::kTrace);
    REQUIRE(pareto_nbd::ParseLogLevel("DEBUG") == L::kDebug);
    REQUIRE(pareto_nbd::ParseLogLevel("Info") == L::kInfo);
    REQUIRE(pareto_nbd::ParseLogLevel("warn") == L::kWarn);
    REQUIRE(pareto_nbd::ParseLogLevel("error") == L::kError);
    for (const char* bad : {"", "verbose", "fatal", "info ", "warning"}) {
        INFO(bad);
        REQUIRE_FALSE(pareto_nbd::ParseLogLevel(bad).has_value());
    }
    {
        ScopedEnv lvl("PARETO_LOG_LEVEL", std::nullopt);
        std::ostringstream warn;
        REQUIRE(pareto_nbd::LogLevelFromEnv(warn) == L::kInfo);
        REQUIRE(warn.str().empty());
    }
    {
        ScopedEnv lvl("PARETO_LOG_LEVEL", "WARN");
        std::ostringstream warn;
        REQUIRE(pareto_nbd::LogLevelFromEnv(warn) == L::kWarn);
        REQUIRE(warn.str().empty());
    }
    {
        ScopedEnv lvl("PARETO_LOG_LEVEL", "loud");
        std::ostringstream warn;
        REQUIRE(pareto_nbd::LogLevelFromEnv(warn) == L::kInfo);
        REQUIRE(warn.str().find("PARETO_LOG_LEVEL") != std::string::npos);
        REQUIRE(warn.str().find("'loud'") != std::string::npos);
    }
}

TEST_CASE("ConnectionHeaderRequestsClose matches the close token in a token list",
          "[api][config][6b]") {
    using pareto_nbd::ConnectionHeaderRequestsClose;
    REQUIRE(ConnectionHeaderRequestsClose("close"));
    REQUIRE(ConnectionHeaderRequestsClose("Close"));
    REQUIRE(ConnectionHeaderRequestsClose("keep-alive, close"));
    REQUIRE(ConnectionHeaderRequestsClose(" CLOSE ,TE"));
    REQUIRE_FALSE(ConnectionHeaderRequestsClose(""));
    REQUIRE_FALSE(ConnectionHeaderRequestsClose("keep-alive"));
    REQUIRE_FALSE(ConnectionHeaderRequestsClose("closed"));
    REQUIRE_FALSE(ConnectionHeaderRequestsClose("x-close, upgrade"));
}

TEST_CASE("ConcurrencyGuard acquires up to the limit and releases on destruction",
          "[api][config][m3]") {
    pareto_nbd::ConcurrencyLimiter limiter(2);
    REQUIRE(limiter.Limit() == 2);
    REQUIRE(limiter.InUse() == 0);
    {
        pareto_nbd::ConcurrencyGuard a(limiter);
        pareto_nbd::ConcurrencyGuard b(limiter);
        REQUIRE(a.Acquired());
        REQUIRE(b.Acquired());
        REQUIRE(limiter.InUse() == 2);
        {
            pareto_nbd::ConcurrencyGuard c(limiter);
            REQUIRE_FALSE(c.Acquired());  // over the limit
            REQUIRE(limiter.InUse() == 2);
        }
        REQUIRE(limiter.InUse() == 2);  // a refused guard releases nothing
    }
    REQUIRE(limiter.InUse() == 0);
    pareto_nbd::ConcurrencyGuard d(limiter);
    REQUIRE(d.Acquired());
}

TEST_CASE("ConcurrencyLimiter never admits more than its limit under contention",
          "[api][config][m3]") {
    pareto_nbd::ConcurrencyLimiter limiter(3);
    std::atomic<size_t> peak{0};
    std::atomic<size_t> current{0};
    std::vector<std::thread> threads;
    for (int t = 0; t < 8; ++t) {
        threads.emplace_back([&] {
            for (int i = 0; i < 2000; ++i) {
                pareto_nbd::ConcurrencyGuard g(limiter);
                if (!g.Acquired()) continue;
                const size_t now = ++current;
                size_t p = peak.load();
                while (now > p && !peak.compare_exchange_weak(p, now)) {
                }
                --current;
            }
        });
    }
    for (auto& t : threads) t.join();
    REQUIRE(peak.load() <= 3);
    REQUIRE(limiter.InUse() == 0);
}

TEST_CASE("POST /uploads answers 429 while every upload slot is taken", "[api][uploads][m3]") {
    auto db = pareto_nbd::ConnectDb(pareto_nbd::kTestConnString);
    auto redis = pareto_nbd::ConnectRedis(pareto_nbd::kTestRedisUri);
    if (!db || !redis) { SKIP("Postgres/Redis not reachable"); }
    pareto_nbd::ApplySchema(db, std::string(PROJECT_ROOT_DIR) + "/db/schema.sql");
    pareto_nbd::test::ScopedJobCleanup cleanup(db);

    auto post = [] {
        auto client = drogon::HttpClient::newHttpClient(pareto_nbd::test::TestServerBaseUrl());
        auto req = drogon::HttpRequest::newHttpRequest();
        req->setMethod(drogon::Post);
        req->setPath("/uploads?fit_mode=fast");
        req->setContentTypeString("text/csv");
        req->setBody("customer_id,transaction_date,amount\nA,2024-01-01,10.0\nA,2024-01-08,5.0\n");
        auto [result, response] = client->sendRequest(req, 5.0);
        REQUIRE(result == drogon::ReqResult::Ok);
        return response;
    };

    auto& limiter = *pareto_nbd::test::TestUploadLimiter();
    {
        // Occupy every slot, as that many in-flight uploads would.
        std::vector<std::unique_ptr<pareto_nbd::ConcurrencyGuard>> held;
        for (size_t i = 0; i < limiter.Limit(); ++i) {
            held.push_back(std::make_unique<pareto_nbd::ConcurrencyGuard>(limiter));
            REQUIRE(held.back()->Acquired());
        }
        auto busy = post();
        REQUIRE(busy->getStatusCode() == drogon::k429TooManyRequests);
        REQUIRE(nlohmann::json::parse(busy->getBody())["error"] ==
                "too many uploads in progress, retry shortly");
        REQUIRE_FALSE(pareto_nbd::DequeueJob(redis, 1, pareto_nbd::kTestJobQueueKey).has_value());
    }
    // Slots released: the same upload goes through, and the handler gave its own slot back.
    auto ok = post();
    REQUIRE(ok->getStatusCode() == drogon::k200OK);
    cleanup.Track(nlohmann::json::parse(ok->getBody())["job_id"].get<std::string>());
    REQUIRE(pareto_nbd::DequeueJob(redis, 2, pareto_nbd::kTestJobQueueKey).has_value());
    // The handler releases its slot when it returns, just after queueing the response.
    for (int i = 0; i < 100 && limiter.InUse() != 0; ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    REQUIRE(limiter.InUse() == 0);
}

TEST_CASE("UploadStorage::Put stores the exact bytes of a string_view", "[storage][m3]") {
    const std::string root = "./data/test_put_view_storage";
    std::filesystem::remove_all(root);
    pareto_nbd::LocalDiskStorage storage(root);
    // A view into a larger buffer (as the request body view is), with an embedded NUL.
    const std::string buffer("XXcustomer_id\0tail,1\nYY", 23);
    const std::string_view view(buffer.data() + 2, buffer.size() - 4);
    storage.Put("uploads/v.csv", view);
    std::ifstream f(storage.GetPath("uploads/v.csv"), std::ios::binary);
    const std::string stored((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
    REQUIRE(stored == std::string(view));
    f.close();
    std::filesystem::remove_all(root);
}
