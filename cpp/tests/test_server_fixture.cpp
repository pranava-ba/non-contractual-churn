#include "test_server_fixture.hpp"

#include <catch2/reporters/catch_reporter_event_listener.hpp>
#include <catch2/reporters/catch_reporter_registrars.hpp>
#include <drogon/drogon.h>

#include <chrono>
#include <filesystem>
#include <iostream>
#include <memory>
#include <system_error>
#include <thread>

#include "pareto_nbd/api_routes.hpp"
#include "pareto_nbd/db.hpp"
#include "pareto_nbd/queue.hpp"
#include "pareto_nbd/storage.hpp"

namespace pareto_nbd::test {

std::string TestServerBaseUrl() { return "http://127.0.0.1:18080"; }

std::shared_ptr<pareto_nbd::ConcurrencyLimiter> TestUploadLimiter() {
    static auto limiter = std::make_shared<pareto_nbd::ConcurrencyLimiter>(
        pareto_nbd::kDefaultMaxConcurrentUploads);
    return limiter;
}

}  // namespace pareto_nbd::test

namespace {

// Catch2 global listener that starts ONE shared drogon::app() instance before any test case
// in this binary runs, and stops it once after the whole run finishes.
//
// Why this exists: drogon::app() is a process-wide singleton that cannot safely go through a
// second addListener/run()/quit() cycle within one process -- confirmed empirically two
// different ways while building Task 5's upload endpoint test: calling run() a second time in
// the same file segfaulted, and running a second cycle after another test file's cycle had
// already completed instead hit a trantor FATAL, "EventLoop cannot be moved when running".
// Task 5 worked around this by calling its handler directly as a plain callable, bypassing
// real HTTP and duplicating handler logic between api_main.cpp and the test file -- flagged in
// review as a real gap (no endpoint had true HTTP/TCP-level coverage) and a maintenance risk.
//
// The fix: register every route exactly once (via pareto_nbd::RegisterApiRoutes, now shared
// between api_main.cpp and this fixture) onto the ONE drogon::app() instance this listener
// starts in testRunStarting and stops in testRunEnded. Every HTTP-endpoint test case in this
// binary then drives real requests against pareto_nbd::test::TestServerBaseUrl() instead of
// starting its own server.
class SharedServerListener : public Catch::EventListenerBase {
public:
    using Catch::EventListenerBase::EventListenerBase;

    void testRunStarting(Catch::TestRunInfo const&) override {
        auto storage =
            std::make_shared<pareto_nbd::LocalDiskStorage>("./data/test_server_uploads");
        auto db = pareto_nbd::ConnectDb(pareto_nbd::kTestConnString);
        auto redis = pareto_nbd::ConnectRedis(pareto_nbd::kTestRedisUri);

        // kTestJobQueueKey, NOT the production kJobQueueKey: POST /uploads in this test
        // binary must never feed (or be drained by) a real `worker` process sharing Redis.
        pareto_nbd::RegisterApiRoutes(storage, db, redis, pareto_nbd::kTestJobQueueKey,
                                       pareto_nbd::kTestSlowJobQueueKey,
                                       pareto_nbd::test::TestUploadLimiter());
        // Mirror api_main.cpp's production server settings (see its comments for the
        // reasoning) so endpoint tests exercise the same body-size limit and multi-threaded
        // event loop the real binary runs with.
        drogon::app().setClientMaxBodySize(100 * 1024 * 1024);
        drogon::app().setThreadNum(4);
        drogon::app().setLogLevel(trantor::Logger::kInfo);
        drogon::app().addListener("127.0.0.1", 18080);

        server_thread_ = std::thread([]() { drogon::app().run(); });
        // Let the loop actually start listening before any test case tries to connect --
        // same 300ms wait Task 1's original smoke test used.
        std::this_thread::sleep_for(std::chrono::milliseconds(300));
    }

    void testRunEnded(Catch::TestRunStats const&) override {
        drogon::app().getLoop()->queueInLoop([]() { drogon::app().quit(); });
        if (server_thread_.joinable()) {
            server_thread_.join();
        }
    }

private:
    std::thread server_thread_;
};

// The storage roots tests write their uploads, MCMC files and probes into, relative to the
// working directory like every LocalDiskStorage root in the tests. Each one belongs to the tests
// alone (never PARETO_UPLOAD_DIR or ./data/uploads, which a dev api_server/worker uses).
const char* const kTestStorageRoots[] = {
    "./data/test_server_uploads",   "./data/test_worker_uploads",
    "./data/test_worker_uploads2",  "./data/test_worker_uploads_clv",
    "./data/test_mcmc_uploads",     "./data/test_retention_uploads",
    "./data/test_put_view_storage",
};

// Removes the test storage roots once the whole run has finished, so a full run leaves no files
// behind under ./data. ScopedJobCleanup (with a storage root) already deletes the files of the
// jobs it deletes. This catches the rest: files written without a job row (MCMC unit tests,
// fixed-name fixtures shared between test cases) and files of a run that was aborted half-way.
class TestStorageCleanupListener : public Catch::EventListenerBase {
public:
    using Catch::EventListenerBase::EventListenerBase;

    void testRunEnded(Catch::TestRunStats const&) override {
        for (const char* root : kTestStorageRoots) {
            std::error_code ec;
            std::filesystem::remove_all(root, ec);
            if (ec) {
                std::cerr << "test cleanup: could not remove " << root << ": " << ec.message()
                          << "\n";
            }
        }
    }
};

}  // namespace

CATCH_REGISTER_LISTENER(SharedServerListener)
CATCH_REGISTER_LISTENER(TestStorageCleanupListener)
