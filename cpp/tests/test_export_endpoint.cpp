// Raw-socket headers first: on Windows <winsock2.h> must come before anything that includes
// <windows.h> (Drogon/trantor headers do), or the older <winsock.h> it drags in conflicts.
#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#pragma comment(lib, "ws2_32.lib")
#else
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>
#endif

#include <catch2/catch_test_macros.hpp>
#include <drogon/HttpClient.h>
#include <drogon/drogon.h>

#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cstdio>
#include <functional>
#include <memory>
#include <mutex>
#include <sstream>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include <nlohmann/json.hpp>

#include "pareto_nbd/api_routes.hpp"
#include "pareto_nbd/db.hpp"
#include "job_cleanup.hpp"
#include "test_server_fixture.hpp"

#ifdef _WIN32
using RawSocket = SOCKET;
#define CLOSE_RAW_SOCKET closesocket
#else
using RawSocket = int;
#define CLOSE_RAW_SOCKET close
#endif

// Exercises the real GET /jobs/{id}/export.csv handler end to end over genuine HTTP, against
// the single shared drogon::app() instance test_server_fixture.cpp's Catch2 global listener
// starts once for this whole test binary (see test_uploads_endpoint.cpp for the full history
// of why this shared-server pattern replaced each file starting its own server). That fixture
// already called pareto_nbd::RegisterApiRoutes, so /jobs/{id}/export.csv is already registered
// with its own db client -- this file duplicates none of the handler's logic.

namespace {

const std::string kHeader =
    "customer_id,expected_purchases,p_alive,clv_point,clv_lower,clv_upper,data_quality\n";

drogon::HttpResponsePtr GetExport(const std::string& job_id) {
    auto client = drogon::HttpClient::newHttpClient(pareto_nbd::test::TestServerBaseUrl());
    auto req = drogon::HttpRequest::newHttpRequest();
    req->setMethod(drogon::Get);
    req->setPath("/jobs/" + job_id + "/export.csv");
    auto [result, response] = client->sendRequest(req, 5.0);
    REQUIRE(result == drogon::ReqResult::Ok);
    return response;
}

// The job (and, through ScopedJobCleanup, its customers and results) is deleted when `cleanup`
// goes out of scope, also when a REQUIRE fails.
std::string InsertJob(const drogon::orm::DbClientPtr& db,
                      pareto_nbd::test::ScopedJobCleanup& cleanup, const std::string& status) {
    auto job_rows = db->execSqlSync(
        "INSERT INTO jobs (business_id, status, upload_path) VALUES ($1::uuid, $2, 'x') "
        "RETURNING id",
        pareto_nbd::kDefaultBusinessId, status);
    return cleanup.Track(job_rows[0]["id"].as<std::string>());
}

void InsertResult(const drogon::orm::DbClientPtr& db, const std::string& job_id,
                  const std::string& external_id, double clv, const std::string& data_quality) {
    auto cust_rows = db->execSqlSync(
        "INSERT INTO customers (business_id, external_customer_id, first_seen_job_id) "
        "VALUES ($1::uuid, $2, $3::uuid) RETURNING id",
        pareto_nbd::kDefaultBusinessId, external_id, job_id);
    db->execSqlSync(
        "INSERT INTO forecast_results "
        "(job_id, customer_id, external_customer_id, expected_purchases, p_alive, clv_point, "
        "clv_lower, clv_upper, model_params, data_quality) "
        "SELECT $1::uuid, c.id, c.external_customer_id, 1.5, 0.75, $3, $3, $3, '{}'::jsonb, $4 "
        "FROM customers c WHERE c.id = $2::uuid",
        job_id, cust_rows[0]["id"].as<std::string>(), clv, data_quality);
}

}  // namespace

TEST_CASE("GET /jobs/{id}/export.csv streams a CSV of all results", "[api][export]") {
    auto db = pareto_nbd::ConnectDb(pareto_nbd::kTestConnString);
    if (!db) { SKIP("Postgres not reachable"); }
    pareto_nbd::ApplySchema(db, std::string(PROJECT_ROOT_DIR) + "/db/schema.sql");
    pareto_nbd::test::ScopedJobCleanup cleanup(db);

    std::string job_id = InsertJob(db, cleanup, "done");

    // external_customer_id is only unique per (business_id, external_customer_id): scope the
    // customer id by this run's fresh job_id so runs never collide (a crashed run that skipped
    // its cleanup included).
    // 1477186.37 is the exact value the final review saw truncated to "1.47719e+06" by the
    // default ostream precision.
    std::string customer_external_id = "cust-" + job_id;
    InsertResult(db, job_id, customer_external_id, 1477186.37, "insufficient_history");

    auto response = GetExport(job_id);
    REQUIRE(response->getStatusCode() == drogon::k200OK);

    // Content-Type must be exactly "text/csv" -- no stray second content-type header or a
    // leftover default "text/html" (see api_routes.cpp's comment on why setContentTypeString,
    // not addHeader, is required here).
    REQUIRE(std::string(response->getHeader("content-type")) == "text/csv");

    std::string body = std::string(response->getBody());
    REQUIRE(body.find(kHeader) == 0);

    // Exact row: shortest round-trip number formatting (no precision loss) and the per-row
    // data_quality flag in the last column. A plain id needs no quoting.
    REQUIRE(body == kHeader + customer_external_id +
                        ",1.5,0.75,1477186.37,1477186.37,1477186.37,insufficient_history\n");
}

TEST_CASE("GET /jobs/{id}/export.csv quotes/escapes free-text fields and guards against "
          "formula injection",
          "[api][export]") {
    auto db = pareto_nbd::ConnectDb(pareto_nbd::kTestConnString);
    if (!db) { SKIP("Postgres not reachable"); }
    pareto_nbd::ApplySchema(db, std::string(PROJECT_ROOT_DIR) + "/db/schema.sql");
    pareto_nbd::test::ScopedJobCleanup cleanup(db);

    std::string job_id = InsertJob(db, cleanup, "done");
    // Ids are scoped by job_id for cross-run uniqueness; the leading character of each is what
    // the formula-injection rule keys on.
    std::string comma_id = "acme, inc \"west\" " + job_id;
    std::string formula_id = "=SUM(A1:A2) " + job_id;
    InsertResult(db, job_id, comma_id, 10.0, "ok");
    InsertResult(db, job_id, formula_id, 20.0, "ok");

    auto response = GetExport(job_id);
    REQUIRE(response->getStatusCode() == drogon::k200OK);
    std::string body = std::string(response->getBody());

    // Comma + embedded quotes: the field is wrapped in quotes with inner quotes doubled, so
    // column alignment survives (RFC 4180).
    REQUIRE(body.find("\"acme, inc \"\"west\"\" " + job_id + "\",1.5,0.75,10,10,10,ok\n") !=
            std::string::npos);
    // Leading '=': prefixed with a single quote so spreadsheet tools treat it as text.
    REQUIRE(body.find("'=SUM(A1:A2) " + job_id + ",1.5,0.75,20,20,20,ok\n") !=
            std::string::npos);
    // ...and never emitted raw at the start of a field.
    REQUIRE(body.find("\n=SUM") == std::string::npos);

    // Header + exactly two rows: the embedded comma/quotes did not split a row. (Row order is
    // deliberately not asserted -- it depends on the database's collation for punctuation.)
    REQUIRE(body.find(kHeader) == 0);
    REQUIRE(body.size() == kHeader.size() +
                               ("'=SUM(A1:A2) " + job_id + ",1.5,0.75,20,20,20,ok\n").size() +
                               ("\"acme, inc \"\"west\"\" " + job_id + "\",1.5,0.75,10,10,10,ok\n")
                                   .size());
}

TEST_CASE("GET /jobs/{id}/export.csv returns header-only CSV for a done job with no results",
          "[api][export]") {
    auto db = pareto_nbd::ConnectDb(pareto_nbd::kTestConnString);
    if (!db) { SKIP("Postgres not reachable"); }
    pareto_nbd::ApplySchema(db, std::string(PROJECT_ROOT_DIR) + "/db/schema.sql");
    pareto_nbd::test::ScopedJobCleanup cleanup(db);

    std::string job_id = InsertJob(db, cleanup, "done");

    auto response = GetExport(job_id);
    REQUIRE(response->getStatusCode() == drogon::k200OK);
    REQUIRE(std::string(response->getBody()) == kHeader);
}

TEST_CASE("GET /jobs/{id}/export.csv returns 404 for an unknown job and for a not-done job",
          "[api][export]") {
    auto db = pareto_nbd::ConnectDb(pareto_nbd::kTestConnString);
    if (!db) { SKIP("Postgres not reachable"); }
    pareto_nbd::ApplySchema(db, std::string(PROJECT_ROOT_DIR) + "/db/schema.sql");
    pareto_nbd::test::ScopedJobCleanup cleanup(db);

    auto response = GetExport("00000000-0000-0000-0000-000000000099");
    REQUIRE(response->getStatusCode() == drogon::k404NotFound);

    // A queued job, and a failed job that DID write some partial rows before failing: neither
    // may be exported as if it were a complete result set.
    std::string queued_job_id = InsertJob(db, cleanup, "queued");
    REQUIRE(GetExport(queued_job_id)->getStatusCode() == drogon::k404NotFound);

    std::string failed_job_id = InsertJob(db, cleanup, "failed");
    InsertResult(db, failed_job_id, "partial-" + failed_job_id, 5.0, "ok");
    REQUIRE(GetExport(failed_job_id)->getStatusCode() == drogon::k404NotFound);
}

TEST_CASE("GET /jobs/{id}/export.csv returns 400 for a malformed id, never touching the database",
          "[api][export]") {
    auto response = GetExport("not-a-valid-uuid");
    REQUIRE(response->getStatusCode() == drogon::k400BadRequest);
}

// ---------------------------------------------------------------------------------------------
// Hardening Task 3 (audit M2): the export is streamed in keyset pages of 10,000 rows.
// ---------------------------------------------------------------------------------------------

namespace {

// One HTTP exchange over a plain TCP socket, read until the server closes the connection (every
// export response does) or 15 s pass (timed_out). Reading to the end, instead of closing the
// socket as soon as the head is in, matters: closing while the server is still writing makes
// its next write fail with WSAECONNABORTED (10053), which trantor logs as a FATAL line.
struct RawExchange {
    std::string head;  // status line + headers, lower-cased
    std::string body;  // exactly as it came off the wire (still chunk-framed if chunked)
    bool closed_by_server = false;
    bool timed_out = false;
};

// A chunk-framed body decoded: the concatenated payload, and whether the terminating
// zero-length chunk was present (absent = the transfer was cut short).
struct Dechunked {
    std::string payload;
    bool complete = false;
};

Dechunked Dechunk(const std::string& raw) {
    Dechunked out;
    size_t pos = 0;
    while (true) {
        const size_t eol = raw.find("\r\n", pos);
        if (eol == std::string::npos) return out;
        const size_t size = std::stoul(raw.substr(pos, eol - pos), nullptr, 16);
        pos = eol + 2;
        if (size == 0) {
            out.complete = raw.compare(pos, 2, "\r\n") == 0;
            return out;
        }
        if (pos + size + 2 > raw.size()) return out;  // a chunk cut off mid-way
        out.payload.append(raw, pos, size);
        pos += size + 2;
    }
}

RawExchange RawGet(const std::string& path, const std::string& http_version = "HTTP/1.1",
                   const std::string& extra_headers = "") {
#ifdef _WIN32
    WSADATA wsa;
    REQUIRE(WSAStartup(MAKEWORD(2, 2), &wsa) == 0);
#endif
    RawSocket s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
#ifdef _WIN32
    const DWORD timeout_ms = 15000;
    setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&timeout_ms),
               sizeof(timeout_ms));
#else
    timeval tv{15, 0};
    setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
#endif
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(18080);
    inet_pton(AF_INET, "127.0.0.1", &addr.sin_addr);
    REQUIRE(connect(s, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) == 0);
    // No Connection header: for HTTP/1.1 that means keep-alive, which is what browsers and
    // fetch() send.
    const std::string request =
        "GET " + path + " " + http_version + "\r\nHost: 127.0.0.1\r\n" + extra_headers + "\r\n";
    send(s, request.data(), static_cast<int>(request.size()), 0);
    RawExchange ex;
    std::string data;
    char buf[16384];
    while (true) {
        const int n = recv(s, buf, sizeof(buf), 0);
        if (n == 0) {
            ex.closed_by_server = true;
            break;
        }
        if (n < 0) {
            ex.timed_out = true;
            break;
        }
        data.append(buf, static_cast<size_t>(n));
    }
    CLOSE_RAW_SOCKET(s);
#ifdef _WIN32
    WSACleanup();
#endif
    const size_t sep = data.find("\r\n\r\n");
    ex.head = data.substr(0, sep);
    if (sep != std::string::npos) ex.body = data.substr(sep + 4);
    std::transform(ex.head.begin(), ex.head.end(), ex.head.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return ex;
}

// Sets the export test hooks for the scope and resets them on exit (also when a REQUIRE fails).
struct ScopedExportHooks {
    explicit ScopedExportHooks(const pareto_nbd::ExportTestHooks& hooks) {
        pareto_nbd::SetExportTestHooks(hooks);
    }
    ~ScopedExportHooks() { pareto_nbd::SetExportTestHooks({}); }
    ScopedExportHooks(const ScopedExportHooks&) = delete;
    ScopedExportHooks& operator=(const ScopedExportHooks&) = delete;
};

// Collects the export's "interrupted" messages (via ExportTestHooks::failure_log) instead of
// letting them reach the server log: the failure is injected on purpose, so the line is expected,
// and capturing it lets the test check it was reported without cluttering the test output. The
// sink runs on the server's IO threads, hence the mutex.
class FailureLog {
public:
    std::function<void(const std::string&)> Sink() {
        return [state = state_](const std::string& message) {
            std::lock_guard<std::mutex> lock(state->mutex);
            state->messages.push_back(message);
        };
    }
    std::vector<std::string> Messages() const {
        std::lock_guard<std::mutex> lock(state_->mutex);
        return state_->messages;
    }

private:
    struct State {
        std::mutex mutex;
        std::vector<std::string> messages;
    };
    std::shared_ptr<State> state_ = std::make_shared<State>();
};

// Inserts `n` customers with results for job_id; external ids "<prefix>-000001".. in key order.
void InsertRows(const drogon::orm::DbClientPtr& db, const std::string& job_id,
                const std::string& prefix, int n) {
    db->execSqlSync(
        "INSERT INTO customers (business_id, external_customer_id, first_seen_job_id) "
        "SELECT $1::uuid, $2::text || '-' || lpad(g::text, 6, '0'), $3::uuid "
        "FROM generate_series(1, $4::int) AS g",
        pareto_nbd::kDefaultBusinessId, prefix, job_id, n);
    db->execSqlSync(
        "INSERT INTO forecast_results (job_id, customer_id, external_customer_id, "
        "expected_purchases, p_alive, clv_point, clv_lower, clv_upper, model_params, "
        "data_quality) "
        "SELECT $1::uuid, c.id, c.external_customer_id, 1.5, 0.75, 3.0, 2.0, 4.0, '{}'::jsonb, 'ok' "
        "FROM customers c WHERE c.first_seen_job_id = $1::uuid",
        job_id);
}

// The CSV line InsertRows' i-th customer exports as.
std::string RowFor(const std::string& prefix, int i) {
    const std::string n = std::to_string(i);
    return prefix + "-" + std::string(6 - n.size(), '0') + n + ",1.5,0.75,3,2,4,ok\n";
}

}  // namespace

TEST_CASE("GET /jobs/{id}/export.csv streams more than one 10,000-row page in a stable order",
          "[api][export][m2]") {
    auto db = pareto_nbd::ConnectDb(pareto_nbd::kTestConnString);
    if (!db) { SKIP("Postgres not reachable"); }
    pareto_nbd::ApplySchema(db, std::string(PROJECT_ROOT_DIR) + "/db/schema.sql");
    pareto_nbd::test::ScopedJobCleanup cleanup(db);

    // 20,005 customers: two full keyset pages plus a partial third, so two page boundaries.
    constexpr int kRows = 20005;
    std::string job_id = InsertJob(db, cleanup, "done");
    db->execSqlSync(
        "INSERT INTO customers (business_id, external_customer_id, first_seen_job_id) "
        "SELECT $1::uuid, 'big-' || $2::text || '-' || lpad(g::text, 6, '0'), $2::uuid "
        "FROM generate_series(1, $3::int) AS g",
        pareto_nbd::kDefaultBusinessId, job_id, kRows);
    db->execSqlSync(
        "INSERT INTO forecast_results (job_id, customer_id, external_customer_id, "
        "expected_purchases, p_alive, clv_point, clv_lower, clv_upper, model_params, "
        "data_quality) "
        "SELECT $1::uuid, c.id, c.external_customer_id, 1.5, 0.75, 3.0, 2.0, 4.0, '{}'::jsonb, 'ok' "
        "FROM customers c WHERE c.first_seen_job_id = $1::uuid",
        job_id);

    auto client = drogon::HttpClient::newHttpClient(pareto_nbd::test::TestServerBaseUrl());
    auto req = drogon::HttpRequest::newHttpRequest();
    req->setMethod(drogon::Get);
    req->setPath("/jobs/" + job_id + "/export.csv");
    auto [result, response] = client->sendRequest(req, 60.0);
    REQUIRE(result == drogon::ReqResult::Ok);
    REQUIRE(response->getStatusCode() == drogon::k200OK);
    REQUIRE(std::string(response->getHeader("content-type")) == "text/csv");

    // Streamed: on the wire the response is chunked with no up-front Content-Length (a body
    // built in full before sending has one). Drogon's client de-chunks and synthesises a
    // content-length, so the raw response is read over a plain socket instead -- to its end, so
    // the socket is never closed while the server is still writing.
    const RawExchange raw = RawGet("/jobs/" + job_id + "/export.csv");
    INFO("raw response head:\n" << raw.head);
    REQUIRE(raw.head.rfind("http/1.1 200", 0) == 0);
    REQUIRE(raw.head.find("transfer-encoding: chunked") != std::string::npos);
    REQUIRE(raw.head.find("content-length") == std::string::npos);
    REQUIRE_FALSE(raw.timed_out);
    const Dechunked wire = Dechunk(raw.body);
    REQUIRE(wire.complete);  // a successful export ends with the terminating zero-length chunk

    const std::string body(response->getBody());
    REQUIRE(wire.payload == body);
    REQUIRE(body.find(kHeader) == 0);
    std::vector<std::string> lines;
    std::istringstream in(body.substr(kHeader.size()));
    for (std::string line; std::getline(in, line);) lines.push_back(line);
    REQUIRE(lines.size() == static_cast<size_t>(kRows));

    auto row_for = [&](int i) {
        std::string n = std::to_string(i);
        return "big-" + job_id + "-" + std::string(6 - n.size(), '0') + n +
               ",1.5,0.75,3,2,4,ok";
    };
    REQUIRE(lines.front() == row_for(1));
    REQUIRE(lines.back() == row_for(kRows));
    // Every row exactly once and in order: nothing duplicated or skipped across the page
    // boundaries at rows 10,000/10,001 and 20,000/20,001.
    for (int i = 0; i < kRows; ++i) {
        if (lines[static_cast<size_t>(i)] != row_for(i + 1)) {
            FAIL("row " << (i + 1) << " is '" << lines[static_cast<size_t>(i)] << "'");
        }
    }
}

// ---------------------------------------------------------------------------------------------
// Hardening Task 6b: a failure after the first page must make the download FAIL, not look
// complete. The 200 header is already on the wire by then, so the only honest signal left is to
// end the connection without HTTP's end-of-body marker: the terminating zero-length chunk is
// never sent and the server closes the connection. curl, browsers and fetch() all report such a
// transfer as failed/incomplete. The "#ERROR" trailer line remains only for HTTP/1.0 clients,
// which have no chunked framing to cut short.
// ---------------------------------------------------------------------------------------------

TEST_CASE("GET /jobs/{id}/export.csv aborts the transfer when a later page fails",
          "[api][export][6b]") {
    auto db = pareto_nbd::ConnectDb(pareto_nbd::kTestConnString);
    if (!db) { SKIP("Postgres not reachable"); }
    pareto_nbd::ApplySchema(db, std::string(PROJECT_ROOT_DIR) + "/db/schema.sql");
    pareto_nbd::test::ScopedJobCleanup cleanup(db);

    std::string job_id = InsertJob(db, cleanup, "done");
    const std::string prefix = "abort-" + job_id;
    InsertRows(db, job_id, prefix, 5);
    // Pages of 2 rows; the second page's fetch throws (the first is fetched before the 200).
    FailureLog log;
    ScopedExportHooks hooks({2, 2, log.Sink()});

    const RawExchange raw = RawGet("/jobs/" + job_id + "/export.csv");
    INFO("raw response head:\n" << raw.head << "\nraw body:\n" << raw.body);
    REQUIRE(raw.head.rfind("http/1.1 200", 0) == 0);
    REQUIRE(raw.head.find("transfer-encoding: chunked") != std::string::npos);
    // Not "connection: close": with that header Node's fetch (the SvelteKit proxy) would take
    // the server's close as the end of the body and accept the cut-short export as complete.
    REQUIRE(raw.head.find("connection: keep-alive") != std::string::npos);
    REQUIRE(raw.head.find("connection: close") == std::string::npos);
    REQUIRE(raw.closed_by_server);
    REQUIRE_FALSE(raw.timed_out);
    const Dechunked wire = Dechunk(raw.body);
    REQUIRE_FALSE(wire.complete);  // no terminating chunk: the transfer is visibly cut short
    REQUIRE(wire.payload == kHeader + RowFor(prefix, 1) + RowFor(prefix, 2));
    REQUIRE(wire.payload.find("#ERROR") == std::string::npos);

    // An HTTP client sees a failed request, not a complete CSV.
    auto client = drogon::HttpClient::newHttpClient(pareto_nbd::test::TestServerBaseUrl());
    auto req = drogon::HttpRequest::newHttpRequest();
    req->setMethod(drogon::Get);
    req->setPath("/jobs/" + job_id + "/export.csv");
    auto [result, response] = client->sendRequest(req, 15.0);
    REQUIRE(result != drogon::ReqResult::Ok);

    // Both interrupted exports were reported (to the server log in production).
    const auto messages = log.Messages();
    REQUIRE(messages.size() == 2);
    for (const auto& m : messages) {
        REQUIRE(m == "export of job " + job_id +
                         " interrupted: injected export page failure (test hook)");
    }
}

TEST_CASE("GET /jobs/{id}/export.csv pages through every row and ends cleanly when nothing fails",
          "[api][export][6b]") {
    auto db = pareto_nbd::ConnectDb(pareto_nbd::kTestConnString);
    if (!db) { SKIP("Postgres not reachable"); }
    pareto_nbd::ApplySchema(db, std::string(PROJECT_ROOT_DIR) + "/db/schema.sql");
    pareto_nbd::test::ScopedJobCleanup cleanup(db);

    std::string job_id = InsertJob(db, cleanup, "done");
    const std::string prefix = "paged-" + job_id;
    InsertRows(db, job_id, prefix, 5);
    ScopedExportHooks hooks({2, 0});  // pages of 2, 2 and 1 rows

    std::string expected = kHeader;
    for (int i = 1; i <= 5; ++i) expected += RowFor(prefix, i);

    const RawExchange raw = RawGet("/jobs/" + job_id + "/export.csv");
    INFO("raw response head:\n" << raw.head << "\nraw body:\n" << raw.body);
    REQUIRE(raw.head.rfind("http/1.1 200", 0) == 0);
    REQUIRE_FALSE(raw.timed_out);
    const Dechunked wire = Dechunk(raw.body);
    REQUIRE(wire.complete);
    REQUIRE(wire.payload == expected);
    REQUIRE(raw.closed_by_server);  // an export always closes its connection
    REQUIRE(raw.head.find("\r\ndate: ") != std::string::npos);  // a Date header, like any response

    // A client that asks for "Connection: close" gets the same correctly framed chunked body
    // (Drogon used to announce chunked encoding but send unframed bytes in that case).
    const RawExchange closing =
        RawGet("/jobs/" + job_id + "/export.csv", "HTTP/1.1", "Connection: close\r\n");
    REQUIRE(closing.head.find("transfer-encoding: chunked") != std::string::npos);
    REQUIRE(closing.head.find("connection: close") != std::string::npos);
    REQUIRE(closing.closed_by_server);
    // "close" as one token of a list counts too.
    const RawExchange listed = RawGet("/jobs/" + job_id + "/export.csv", "HTTP/1.1",
                                      "Connection: keep-alive, Close\r\n");
    REQUIRE(listed.head.find("connection: close") != std::string::npos);
    REQUIRE(listed.head.find("connection: keep-alive") == std::string::npos);
    REQUIRE(listed.closed_by_server);
    REQUIRE(Dechunk(listed.body).payload == expected);
    const Dechunked closing_wire = Dechunk(closing.body);
    REQUIRE(closing_wire.complete);
    REQUIRE(closing_wire.payload == expected);

    auto client = drogon::HttpClient::newHttpClient(pareto_nbd::test::TestServerBaseUrl());
    auto req = drogon::HttpRequest::newHttpRequest();
    req->setMethod(drogon::Get);
    req->setPath("/jobs/" + job_id + "/export.csv");
    auto [result, response] = client->sendRequest(req, 15.0);
    REQUIRE(result == drogon::ReqResult::Ok);
    REQUIRE(std::string(response->getBody()) == expected);
}

TEST_CASE("GET /jobs/{id}/export.csv over HTTP/1.0 is unframed and ends with an #ERROR line on "
          "failure",
          "[api][export][6b]") {
    auto db = pareto_nbd::ConnectDb(pareto_nbd::kTestConnString);
    if (!db) { SKIP("Postgres not reachable"); }
    pareto_nbd::ApplySchema(db, std::string(PROJECT_ROOT_DIR) + "/db/schema.sql");
    pareto_nbd::test::ScopedJobCleanup cleanup(db);

    std::string job_id = InsertJob(db, cleanup, "done");
    const std::string prefix = "http10-" + job_id;
    InsertRows(db, job_id, prefix, 5);
    const std::string path = "/jobs/" + job_id + "/export.csv";

    {
        ScopedExportHooks hooks({2, 0});
        const RawExchange raw = RawGet(path, "HTTP/1.0");
        INFO("raw response head:\n" << raw.head);
        REQUIRE(raw.head.rfind("http/1.0 200", 0) == 0);
        REQUIRE(raw.head.find("transfer-encoding") == std::string::npos);
        REQUIRE(raw.head.find("\r\ndate: ") != std::string::npos);
        REQUIRE(raw.closed_by_server);
        std::string expected = kHeader;
        for (int i = 1; i <= 5; ++i) expected += RowFor(prefix, i);
        REQUIRE(raw.body == expected);
    }
    {
        // An HTTP/1.0 keep-alive request: the unframed body has no length, so only the server
        // closing the connection can end it (it used to stay open until the idle timeout).
        ScopedExportHooks hooks({2, 0});
        const RawExchange raw = RawGet(path, "HTTP/1.0", "Connection: Keep-Alive\r\n");
        INFO("raw response head:\n" << raw.head);
        REQUIRE(raw.head.rfind("http/1.0 200", 0) == 0);
        REQUIRE_FALSE(raw.timed_out);
        REQUIRE(raw.closed_by_server);
        REQUIRE(raw.body.rfind(kHeader, 0) == 0);
        REQUIRE(raw.body.size() == kHeader.size() + 5 * RowFor(prefix, 1).size());
    }
    {
        FailureLog log;
        ScopedExportHooks hooks({2, 2, log.Sink()});
        const RawExchange raw = RawGet(path, "HTTP/1.0");
        REQUIRE(raw.closed_by_server);
        REQUIRE(raw.body == kHeader + RowFor(prefix, 1) + RowFor(prefix, 2) +
                                "#ERROR: export interrupted, please download again\n");
        REQUIRE(log.Messages().size() == 1);
    }
}

// ---------------------------------------------------------------------------------------------
// Ops hardening 2, Task 2: the export is slow-tolerant but STABLE for any job size. Every page is
// an index range scan (its cost follows the page size, not the job or table size), the export
// never monopolises a server IO thread, and anything that changes the job's result set while it
// streams makes the download fail visibly instead of ending as a complete-looking short file.
// ---------------------------------------------------------------------------------------------

namespace {

// One request over a fresh TCP connection ("Connection: close"), read to the end; returns the
// wall time in milliseconds, or -1 when the response did not start with "HTTP/1.1 200".
double TimedProbe(const std::string& path) {
#ifdef _WIN32
    WSADATA wsa;
    WSAStartup(MAKEWORD(2, 2), &wsa);
#endif
    const auto start = std::chrono::steady_clock::now();
    RawSocket s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
#ifdef _WIN32
    const DWORD timeout_ms = 30000;
    setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&timeout_ms),
               sizeof(timeout_ms));
#else
    timeval tv{30, 0};
    setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
#endif
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(18080);
    inet_pton(AF_INET, "127.0.0.1", &addr.sin_addr);
    std::string data;
    if (connect(s, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) == 0) {
        const std::string request =
            "GET " + path + " HTTP/1.1\r\nHost: 127.0.0.1\r\nConnection: close\r\n\r\n";
        send(s, request.data(), static_cast<int>(request.size()), 0);
        char buf[4096];
        while (true) {
            const int n = recv(s, buf, sizeof(buf), 0);
            if (n <= 0) break;
            data.append(buf, static_cast<size_t>(n));
        }
    }
    CLOSE_RAW_SOCKET(s);
#ifdef _WIN32
    WSACleanup();
#endif
    const double ms =
        std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start)
            .count();
    return data.rfind("HTTP/1.1 200", 0) == 0 ? ms : -1.0;
}

// Rows a plan touches: for every scan node, the rows it returned plus the rows it read and
// discarded, times its loops (parallel workers included). Deterministic, unlike timings.
double RowsTouched(const nlohmann::json& node) {
    double total = 0;
    const std::string type = node.value("Node Type", "");
    if (type.find("Scan") != std::string::npos) {
        const double per_loop = node.value("Actual Rows", 0.0) +
                                node.value("Rows Removed by Filter", 0.0) +
                                node.value("Rows Removed by Index Recheck", 0.0);
        total += per_loop * node.value("Actual Loops", 1.0);
    }
    if (node.contains("Plans")) {
        for (const auto& child : node["Plans"]) total += RowsTouched(child);
    }
    return total;
}

struct PagePlan {
    double rows_touched = 0;    // by the function's body (its SELECT, under its own setting)
    double buffers = 0;         // by the page query exactly as the export sends it
    double execution_ms = 0;    // of the page query exactly as the export sends it
    std::string text;  // the plain-text plans, for the failure message and the report
};

double Buffers(const nlohmann::json& node) {
    return node.value("Shared Hit Blocks", 0.0) + node.value("Shared Read Blocks", 0.0);
}

// EXPLAIN (ANALYZE, BUFFERS) of one export page after `after_external_id` (the first page when
// empty): of the page SQL exactly as the export sends it (pareto_export_page's call -- buffers
// and time), and of the function's own body read back from pg_proc and run under its own
// proconfig setting (the plan inside the call, which EXPLAIN of the call does not show).
PagePlan ExplainExportPage(const drogon::orm::DbClientPtr& db, const std::string& job_id,
                           const std::string& after_external_id) {
    PagePlan plan;
    std::string ext = pareto_nbd::kExportStartExternalId;
    std::string cid = pareto_nbd::kExportStartCustomerId;
    if (!after_external_id.empty()) {
        ext = after_external_id;
        cid = db->execSqlSync(
                    "SELECT id::text AS id FROM customers WHERE business_id = $1::uuid AND "
                    "external_customer_id = $2",
                    pareto_nbd::kDefaultBusinessId, after_external_id)[0]["id"]
                  .as<std::string>();
    }
    const std::string call = pareto_nbd::ExportPageSql(pareto_nbd::kExportPageRows);
    auto parsed = nlohmann::json::parse(
        db->execSqlSync("EXPLAIN (ANALYZE, BUFFERS, FORMAT JSON) " + call, job_id, ext, cid)[0][0]
            .as<std::string>());
    plan.buffers = Buffers(parsed[0]["Plan"]);
    plan.execution_ms = parsed[0].value("Execution Time", 0.0);
    plan.text += "-- the page query:\n";
    for (const auto& row : db->execSqlSync("EXPLAIN (ANALYZE, BUFFERS) " + call, job_id, ext, cid))
        plan.text += row[0].as<std::string>() + "\n";

    auto fn = db->execSqlSync(
        "SELECT prosrc, array_to_string(proconfig, ',') AS config FROM pg_proc "
        "WHERE proname = 'pareto_export_page'");
    REQUIRE(fn.size() == 1);
    REQUIRE(fn[0]["config"].as<std::string>() == "enable_sort=off");
    std::string body = fn[0]["prosrc"].as<std::string>();
    for (const auto& [name, param] :
         std::vector<std::pair<std::string, std::string>>{{"p_after_external_id", "$2::text"},
                                                          {"p_after_customer", "$3::uuid"},
                                                          {"p_limit", "$4::int"},
                                                          {"p_job", "$1::uuid"}}) {
        for (size_t at = body.find(name); at != std::string::npos; at = body.find(name, at)) {
            body.replace(at, name.size(), param);
        }
    }
    auto trans = db->newTransaction();
    trans->execSqlSync("SET LOCAL enable_sort = off");
    parsed = nlohmann::json::parse(
        trans->execSqlSync("EXPLAIN (ANALYZE, BUFFERS, FORMAT JSON) " + body, job_id, ext, cid,
                           pareto_nbd::kExportPageRows)[0][0]
            .as<std::string>());
    plan.rows_touched = RowsTouched(parsed[0]["Plan"]);
    plan.text += "-- inside pareto_export_page:\n";
    for (const auto& row : trans->execSqlSync("EXPLAIN (ANALYZE, BUFFERS) " + body, job_id, ext,
                                              cid, pareto_nbd::kExportPageRows))
        plan.text += row[0].as<std::string>() + "\n";
    return plan;
}

}  // namespace

namespace {

// One export over a raw socket while another thread probes /healthz and /jobs/{probe_job} on
// fresh connections the whole time. Fresh connections are spread round-robin over the server's
// IO threads, so the probes also land on the export's own thread.
struct ProbedExport {
    RawExchange raw;
    double export_ms = 0;
    double worst_probe_ms = 0;
    int probes = 0;
    bool probe_failed = false;
};

ProbedExport ExportWhileProbing(const std::string& path, const std::string& http_version,
                                const std::string& probe_job) {
    ProbedExport out;
    std::atomic<bool> export_done{false};
    std::thread exporter([&] {
        const auto start = std::chrono::steady_clock::now();
        out.raw = RawGet(path, http_version);
        out.export_ms =
            std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start)
                .count();
        export_done = true;
    });
    while (!export_done) {
        const double ms = TimedProbe(out.probes % 2 == 0 ? "/healthz" : "/jobs/" + probe_job);
        if (ms < 0) out.probe_failed = true;
        out.worst_probe_ms = (std::max)(out.worst_probe_ms, ms);
        ++out.probes;
    }
    exporter.join();
    return out;
}

}  // namespace

TEST_CASE("GET /jobs/{id}/export.csv of a 100,000-row job: index range scans, byte-correct, and "
          "the server keeps answering",
          "[api][export][stable]") {
    auto db = pareto_nbd::ConnectDb(pareto_nbd::kTestConnString);
    if (!db) { SKIP("Postgres not reachable"); }
    pareto_nbd::ApplySchema(db, std::string(PROJECT_ROOT_DIR) + "/db/schema.sql");
    pareto_nbd::test::ScopedJobCleanup cleanup(db);

    constexpr int kRows = 100000;
    std::string job_id = InsertJob(db, cleanup, "done");
    const std::string prefix = "stable-" + job_id;
    // Deliberately not ANALYZEd: an export usually starts right after the worker wrote the job,
    // before autovacuum has updated the statistics, and the page plan must not depend on them.
    InsertRows(db, job_id, prefix, kRows);

    // (d) Every page touches O(page) rows -- the first, a middle and the last page alike --
    // however large the job or the shared table is.
    {
        auto key = [&](int i) {
            const std::string n = std::to_string(i);
            return prefix + "-" + std::string(6 - n.size(), '0') + n;
        };
        const PagePlan first = ExplainExportPage(db, job_id, "");
        const PagePlan middle = ExplainExportPage(db, job_id, key(50000));
        const PagePlan last = ExplainExportPage(db, job_id, key(90000));
        INFO("first page plan:\n" << first.text << "\nmiddle page plan:\n" << middle.text
                                  << "\nlast page plan:\n" << last.text);
        const double bound = 1.5 * pareto_nbd::kExportPageRows;
        CHECK(first.rows_touched <= bound);
        CHECK(middle.rows_touched <= bound);
        CHECK(last.rows_touched <= bound);
        CHECK(last.rows_touched <= 3 * first.rows_touched);
        // The call as sent: a few hundred 8 KB buffers for 10,000 rows (a scan of the shared
        // tables is tens of thousands), flat from the first page to the last.
        CHECK(first.buffers <= 2000);
        CHECK(middle.buffers <= 2000);
        CHECK(last.buffers <= 2000);
        CHECK(last.buffers <= 3 * first.buffers);
        std::printf("[stable] page buffers/ms: first %.0f/%.1f middle %.0f/%.1f last %.0f/%.1f; "
                    "rows touched %.0f/%.0f/%.0f\n",
                    first.buffers, first.execution_ms, middle.buffers, middle.execution_ms,
                    last.buffers, last.execution_ms, first.rows_touched, middle.rows_touched,
                    last.rows_touched);
    }

    // (a) The whole export arrives byte-correct, over HTTP/1.1 and HTTP/1.0, while the server
    // keeps answering other requests. Every page query is made 300 ms slow (a pg_sleep inside
    // the page statement, like a loaded database): an export that waited for the database on an IO
    // thread would stall the probes landing on that thread for the ~3 s of the whole export.
    std::string expected = kHeader;
    expected.reserve(kHeader.size() + static_cast<size_t>(kRows) * 64);
    for (int i = 1; i <= kRows; ++i) expected += RowFor(prefix, i);

    pareto_nbd::ExportTestHooks h;
    h.page_delay_ms = 300;
    ScopedExportHooks hooks(h);
    const std::string path = "/jobs/" + job_id + "/export.csv";
    for (const std::string version : {"HTTP/1.1", "HTTP/1.0"}) {
        const ProbedExport run = ExportWhileProbing(path, version, job_id);
        INFO(version << " export took " << run.export_ms << " ms; " << run.probes
                     << " probes, worst " << run.worst_probe_ms << " ms");
        std::printf("[stable] 100k %s export %.0f ms, %d probes, worst probe %.1f ms\n",
                    version.c_str(), run.export_ms, run.probes, run.worst_probe_ms);
        REQUIRE_FALSE(run.raw.timed_out);
        REQUIRE(run.raw.closed_by_server);
        REQUIRE(run.export_ms >= 3000);  // the delay really applied to every page
        if (version == "HTTP/1.1") {
            REQUIRE(run.raw.head.rfind("http/1.1 200", 0) == 0);
            const Dechunked wire = Dechunk(run.raw.body);
            REQUIRE(wire.complete);
            REQUIRE(wire.payload.size() == expected.size());
            REQUIRE(wire.payload == expected);
        } else {
            REQUIRE(run.raw.head.rfind("http/1.0 200", 0) == 0);
            REQUIRE(run.raw.head.find("transfer-encoding") == std::string::npos);
            REQUIRE(run.raw.body.size() == expected.size());
            REQUIRE(run.raw.body == expected);
        }
        REQUIRE_FALSE(run.probe_failed);
        REQUIRE(run.probes >= 8);
        // The spec's bound is 2 s per probe. A probe behind an IO thread that waits for the
        // database would take up to the whole ~3 s export, one on a free thread a few ms (plus
        // at most one 300 ms page query on the test server's single database connection).
        REQUIRE(run.worst_probe_ms < 2000);
        REQUIRE(run.worst_probe_ms < 1000);
    }
}

TEST_CASE("GET /jobs/{id}/export.csv fails visibly when the job's results are purged mid-export",
          "[api][export][stable]") {
    auto db = pareto_nbd::ConnectDb(pareto_nbd::kTestConnString);
    if (!db) { SKIP("Postgres not reachable"); }
    pareto_nbd::ApplySchema(db, std::string(PROJECT_ROOT_DIR) + "/db/schema.sql");
    pareto_nbd::test::ScopedJobCleanup cleanup(db);

    std::string job_id = InsertJob(db, cleanup, "done");
    const std::string prefix = "purge-" + job_id;
    InsertRows(db, job_id, prefix, 6);

    // Pages of 2 rows. Once page 2 is on its way, the job's results are deleted (a purge).
    FailureLog log;
    pareto_nbd::ExportTestHooks h;
    h.page_rows = 2;
    h.failure_log = log.Sink();
    h.after_page = [db, job_id](int page) {
        if (page == 2) {
            db->execSqlSync("DELETE FROM forecast_results WHERE job_id = $1::uuid", job_id);
        }
    };
    ScopedExportHooks hooks(h);

    const RawExchange raw = RawGet("/jobs/" + job_id + "/export.csv");
    INFO("raw response head:\n" << raw.head << "\nraw body:\n" << raw.body);
    REQUIRE(raw.head.rfind("http/1.1 200", 0) == 0);
    REQUIRE(raw.closed_by_server);
    REQUIRE_FALSE(raw.timed_out);
    const Dechunked wire = Dechunk(raw.body);
    REQUIRE_FALSE(wire.complete);  // never a complete-looking short file
    REQUIRE(wire.payload == kHeader + RowFor(prefix, 1) + RowFor(prefix, 2) + RowFor(prefix, 3) +
                                RowFor(prefix, 4));
    const auto messages = log.Messages();
    REQUIRE(messages.size() == 1);
    REQUIRE(messages[0].rfind("export of job " + job_id + " interrupted", 0) == 0);
}

TEST_CASE("GET /jobs/{id}/export.csv is unaffected by other jobs' churn during the export",
          "[api][export][stable]") {
    auto db = pareto_nbd::ConnectDb(pareto_nbd::kTestConnString);
    if (!db) { SKIP("Postgres not reachable"); }
    pareto_nbd::ApplySchema(db, std::string(PROJECT_ROOT_DIR) + "/db/schema.sql");
    pareto_nbd::test::ScopedJobCleanup cleanup(db);

    std::string job_id = InsertJob(db, cleanup, "done");
    std::string other_id = InsertJob(db, cleanup, "done");
    const std::string prefix = "churn-" + job_id;
    InsertRows(db, job_id, prefix, 9);
    std::string expected = kHeader;
    for (int i = 1; i <= 9; ++i) expected += RowFor(prefix, i);

    // After page 1 another job writes results: for new customers whose ids sort between this
    // job's ids, and for this job's own (shared) customers. After page 2 it deletes some again.
    pareto_nbd::ExportTestHooks h;
    h.page_rows = 3;
    h.after_page = [db, job_id, other_id, prefix](int page) {
        if (page == 1) {
            db->execSqlSync(
                "INSERT INTO customers (business_id, external_customer_id, first_seen_job_id) "
                "SELECT $1::uuid, $2::text || '-' || lpad(g::text, 6, '0') || 'x', $3::uuid "
                "FROM generate_series(1, 9) AS g",
                pareto_nbd::kDefaultBusinessId, prefix, other_id);
            db->execSqlSync(
                "INSERT INTO forecast_results (job_id, customer_id, external_customer_id, "
                "expected_purchases, p_alive, clv_point, clv_lower, clv_upper, model_params, "
                "data_quality) "
                "SELECT $1::uuid, c.id, c.external_customer_id, 9.0, 0.5, 9.0, 9.0, 9.0, '{}'::jsonb, 'ok' "
                "FROM customers c WHERE c.business_id = $2::uuid AND "
                "c.external_customer_id LIKE $3::text || '-%'",
                other_id, pareto_nbd::kDefaultBusinessId, prefix);
        } else if (page == 2) {
            db->execSqlSync(
                "DELETE FROM forecast_results WHERE job_id = $1::uuid AND customer_id IN "
                "(SELECT id FROM customers WHERE first_seen_job_id = $2::uuid)",
                other_id, job_id);
        }
    };
    ScopedExportHooks hooks(h);

    const RawExchange raw = RawGet("/jobs/" + job_id + "/export.csv");
    INFO("raw body:\n" << raw.body);
    REQUIRE_FALSE(raw.timed_out);
    const Dechunked wire = Dechunk(raw.body);
    REQUIRE(wire.complete);
    REQUIRE(wire.payload == expected);
}

TEST_CASE("GET /jobs/{id}/export.csv over HTTP/1.0 ends with #ERROR when results are purged "
          "mid-export",
          "[api][export][stable]") {
    auto db = pareto_nbd::ConnectDb(pareto_nbd::kTestConnString);
    if (!db) { SKIP("Postgres not reachable"); }
    pareto_nbd::ApplySchema(db, std::string(PROJECT_ROOT_DIR) + "/db/schema.sql");
    pareto_nbd::test::ScopedJobCleanup cleanup(db);

    std::string job_id = InsertJob(db, cleanup, "done");
    const std::string prefix = "purge10-" + job_id;
    InsertRows(db, job_id, prefix, 6);
    FailureLog log;
    pareto_nbd::ExportTestHooks h;
    h.page_rows = 2;
    h.failure_log = log.Sink();
    h.after_page = [db, job_id](int page) {
        if (page == 2) {
            db->execSqlSync("DELETE FROM forecast_results WHERE job_id = $1::uuid", job_id);
        }
    };
    ScopedExportHooks hooks(h);

    const RawExchange raw = RawGet("/jobs/" + job_id + "/export.csv", "HTTP/1.0");
    INFO("raw response head:\n" << raw.head << "\nraw body:\n" << raw.body);
    REQUIRE(raw.head.rfind("http/1.0 200", 0) == 0);
    REQUIRE(raw.closed_by_server);
    REQUIRE_FALSE(raw.timed_out);
    REQUIRE(raw.body == kHeader + RowFor(prefix, 1) + RowFor(prefix, 2) + RowFor(prefix, 3) +
                            RowFor(prefix, 4) +
                            "#ERROR: export interrupted, please download again\n");
    REQUIRE(log.Messages().size() == 1);
}

namespace {

// Results as written before schema version 3: no export key (external_customer_id NULL).
void InsertLegacyRows(const drogon::orm::DbClientPtr& db, const std::string& job_id,
                      const std::string& prefix, int n) {
    db->execSqlSync(
        "INSERT INTO customers (business_id, external_customer_id, first_seen_job_id) "
        "SELECT $1::uuid, $2::text || '-' || lpad(g::text, 6, '0'), $3::uuid "
        "FROM generate_series(1, $4::int) AS g",
        pareto_nbd::kDefaultBusinessId, prefix, job_id, n);
    db->execSqlSync(
        "INSERT INTO forecast_results (job_id, customer_id, expected_purchases, p_alive, "
        "clv_point, clv_lower, clv_upper, model_params, data_quality) "
        "SELECT $1::uuid, c.id, 1.5, 0.75, 3.0, 2.0, 4.0, '{}'::jsonb, 'ok' "
        "FROM customers c WHERE c.first_seen_job_id = $1::uuid",
        job_id);
}

int64_t NullKeys(const drogon::orm::DbClientPtr& db, const std::string& job_id) {
    return db->execSqlSync(
               "SELECT count(*) AS n FROM forecast_results WHERE job_id = $1::uuid AND "
               "external_customer_id IS NULL",
               job_id)[0]["n"]
        .as<int64_t>();
}

// The export's CSV payload and which page query it used.
std::pair<std::string, int> ExportAndPath(const std::string& job_id) {
    auto used = std::make_shared<std::atomic<int>>(-1);  // -1 unknown, 0 index, 1 legacy
    pareto_nbd::ExportTestHooks h;
    h.page_rows = 3;
    h.on_path = [used](bool legacy) { *used = legacy ? 1 : 0; };
    ScopedExportHooks hooks(h);
    const RawExchange raw = RawGet("/jobs/" + job_id + "/export.csv");
    const Dechunked wire = Dechunk(raw.body);
    REQUIRE(wire.complete);
    return {wire.payload, used->load()};
}

}  // namespace

TEST_CASE("GET /jobs/{id}/export.csv of rows without the export key uses the join path; the "
          "backfill fills them in resumable batches and switches the job to the index path",
          "[api][export][export-key]") {
    auto db = pareto_nbd::ConnectDb(pareto_nbd::kTestConnString);
    if (!db) { SKIP("Postgres not reachable"); }
    pareto_nbd::ApplySchema(db, std::string(PROJECT_ROOT_DIR) + "/db/schema.sql");
    pareto_nbd::test::ScopedJobCleanup cleanup(db);

    std::string job_id = InsertJob(db, cleanup, "done");
    const std::string prefix = "legacy-" + job_id;
    InsertLegacyRows(db, job_id, prefix, 7);
    std::string expected = kHeader;
    for (int i = 1; i <= 7; ++i) expected += RowFor(prefix, i);
    REQUIRE(NullKeys(db, job_id) == 7);

    // Legacy rows: the join-based pages (3 pages of 3, 3 and 1 rows), byte-identical output.
    auto [legacy_csv, legacy_path] = ExportAndPath(job_id);
    REQUIRE(legacy_path == 1);
    REQUIRE(legacy_csv == expected);

    // One batch of 3 keys, starting at this job: exactly 3 of its rows are filled...
    pareto_nbd::ExportKeyBackfillCursor cursor;
    cursor.job_id = job_id;
    auto progress = pareto_nbd::BackfillExportKeys(db, cursor, 3, 1);
    REQUIRE(progress.batches == 1);
    REQUIRE(progress.rows_scanned == 3);
    REQUIRE(progress.rows_updated == 3);
    REQUIRE_FALSE(progress.complete);
    REQUIRE(NullKeys(db, job_id) == 4);
    // ...a half-filled job still exports through the join path, still identical.
    auto [partial_csv, partial_path] = ExportAndPath(job_id);
    REQUIRE(partial_path == 1);
    REQUIRE(partial_csv == expected);

    // "Restart": a later run resumes from the cursor and finishes the table, without writing
    // the rows the first run already filled again (same row versions).
    auto xmins = [&] {
        return db->execSqlSync("SELECT string_agg(xmin::text, ',' ORDER BY customer_id) AS x "
                               "FROM forecast_results WHERE job_id = $1::uuid",
                               job_id)[0]["x"]
            .as<std::string>();
    };
    auto first_three = [&] {
        return db->execSqlSync("SELECT string_agg(xmin::text, ',' ORDER BY customer_id) AS x "
                               "FROM (SELECT xmin, customer_id FROM forecast_results "
                               "WHERE job_id = $1::uuid ORDER BY customer_id LIMIT 3) t",
                               job_id)[0]["x"]
            .as<std::string>();
    };
    const std::string filled_first = first_three();
    progress = pareto_nbd::BackfillExportKeys(db, cursor, 5000);
    REQUIRE(progress.complete);
    REQUIRE(progress.rows_updated >= 4);
    REQUIRE(NullKeys(db, job_id) == 0);
    REQUIRE(first_three() == filled_first);
    // The copies are the customers' ids.
    REQUIRE(db->execSqlSync("SELECT count(*) AS n FROM forecast_results fr JOIN customers c ON "
                            "c.id = fr.customer_id WHERE fr.job_id = $1::uuid AND "
                            "fr.external_customer_id = c.external_customer_id",
                            job_id)[0]["n"]
                .as<int64_t>() == 7);

    // Idempotent: running it over this job again writes nothing (same row versions).
    const std::string all_before = xmins();
    pareto_nbd::ExportKeyBackfillCursor again;
    again.job_id = job_id;
    progress = pareto_nbd::BackfillExportKeys(db, again, 7, 1);
    REQUIRE(progress.rows_updated == 0);  // it only visits rows still lacking the key
    REQUIRE(xmins() == all_before);

    // Fully keyed: the index path, same bytes.
    auto [index_csv, index_path] = ExportAndPath(job_id);
    REQUIRE(index_path == 0);
    REQUIRE(index_csv == expected);
}

TEST_CASE("GET /jobs/{id}/export.csv: 12 concurrent exports all complete correctly and the server "
          "keeps answering",
          "[api][export][stable][load]") {
    auto db = pareto_nbd::ConnectDb(pareto_nbd::kTestConnString);
    if (!db) { SKIP("Postgres not reachable"); }
    pareto_nbd::ApplySchema(db, std::string(PROJECT_ROOT_DIR) + "/db/schema.sql");
    pareto_nbd::test::ScopedJobCleanup cleanup(db);

    constexpr int kRows = 20000;
    constexpr int kExports = 12;
    std::string job_id = InsertJob(db, cleanup, "done");
    const std::string prefix = "load-" + job_id;
    InsertRows(db, job_id, prefix, kRows);
    std::string expected = kHeader;
    for (int i = 1; i <= kRows; ++i) expected += RowFor(prefix, i);

    std::vector<RawExchange> results(kExports);
    std::atomic<int> done{0};
    const auto start = std::chrono::steady_clock::now();
    std::vector<std::thread> exporters;
    for (int i = 0; i < kExports; ++i) {
        exporters.emplace_back([&, i] {
            results[static_cast<size_t>(i)] =
                RawGet("/jobs/" + job_id + "/export.csv", i % 3 == 2 ? "HTTP/1.0" : "HTTP/1.1");
            ++done;
        });
    }
    double worst_probe_ms = 0;
    int probes = 0;
    bool probe_failed = false;
    while (done < kExports) {
        const double ms = TimedProbe(probes % 2 == 0 ? "/healthz" : "/jobs/" + job_id);
        if (ms < 0) probe_failed = true;
        worst_probe_ms = (std::max)(worst_probe_ms, ms);
        ++probes;
    }
    for (auto& t : exporters) t.join();
    const double total_ms =
        std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start)
            .count();
    std::printf("[load] %d concurrent exports of %d rows: %.0f ms total, %d probes, worst probe "
                "%.1f ms\n",
                kExports, kRows, total_ms, probes, worst_probe_ms);
    for (int i = 0; i < kExports; ++i) {
        const RawExchange& raw = results[static_cast<size_t>(i)];
        INFO("export " << i);
        REQUIRE_FALSE(raw.timed_out);
        if (i % 3 == 2) {
            REQUIRE(raw.body == expected);
        } else {
            const Dechunked wire = Dechunk(raw.body);
            REQUIRE(wire.complete);
            REQUIRE(wire.payload == expected);
        }
    }
    REQUIRE_FALSE(probe_failed);
    REQUIRE(worst_probe_ms < 2000);
}
