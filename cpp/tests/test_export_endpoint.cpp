#include <catch2/catch_test_macros.hpp>
#include <drogon/HttpClient.h>
#include <drogon/drogon.h>

#include <string>

#include "pareto_nbd/db.hpp"
#include "job_cleanup.hpp"
#include "test_server_fixture.hpp"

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
        "(job_id, customer_id, expected_purchases, p_alive, clv_point, clv_lower, clv_upper, "
        "model_params, data_quality) "
        "VALUES ($1::uuid, $2::uuid, 1.5, 0.75, $3, $3, $3, '{}'::jsonb, $4)",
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

#include <algorithm>
#include <cctype>
#include <sstream>
#include <vector>

#ifdef _WIN32
#include <winsock2.h>
#include <ws2tcpip.h>
#pragma comment(lib, "ws2_32.lib")
using RawSocket = SOCKET;
#define CLOSE_RAW_SOCKET closesocket
#else
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>
using RawSocket = int;
#define CLOSE_RAW_SOCKET close
#endif

namespace {

// Sends "GET path HTTP/1.1" to the shared test server over a plain TCP socket and returns the
// response head (status line + headers, lower-cased) exactly as it came off the wire.
std::string RawResponseHead(const std::string& path) {
#ifdef _WIN32
    WSADATA wsa;
    REQUIRE(WSAStartup(MAKEWORD(2, 2), &wsa) == 0);
#endif
    RawSocket s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(18080);
    inet_pton(AF_INET, "127.0.0.1", &addr.sin_addr);
    REQUIRE(connect(s, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) == 0);
    // Keep-alive (the HTTP/1.1 default): Drogon only chunks a stream on a keep-alive
    // connection; on "Connection: close" it sends raw bytes and closes instead.
    const std::string request = "GET " + path + " HTTP/1.1\r\nHost: 127.0.0.1\r\n\r\n";
    send(s, request.data(), static_cast<int>(request.size()), 0);
    std::string data;
    char buf[4096];
    while (data.find("\r\n\r\n") == std::string::npos) {
        const int n = recv(s, buf, sizeof(buf), 0);
        if (n <= 0) break;
        data.append(buf, static_cast<size_t>(n));
    }
    CLOSE_RAW_SOCKET(s);
#ifdef _WIN32
    WSACleanup();
#endif
    std::string head = data.substr(0, data.find("\r\n\r\n"));
    std::transform(head.begin(), head.end(), head.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return head;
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
        "INSERT INTO forecast_results (job_id, customer_id, expected_purchases, p_alive, "
        "clv_point, clv_lower, clv_upper, model_params, data_quality) "
        "SELECT $1::uuid, c.id, 1.5, 0.75, 3.0, 2.0, 4.0, '{}'::jsonb, 'ok' "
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
    // content-length, so the raw response head is read over a plain socket instead.
    const std::string head = RawResponseHead("/jobs/" + job_id + "/export.csv");
    INFO("raw response head:\n" << head);
    REQUIRE(head.rfind("http/1.1 200", 0) == 0);
    REQUIRE(head.find("transfer-encoding: chunked") != std::string::npos);
    REQUIRE(head.find("content-length") == std::string::npos);

    const std::string body(response->getBody());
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
