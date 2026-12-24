#pragma once
#include <memory>
#include <string>

#include "pareto_nbd/api_routes.hpp"

namespace pareto_nbd::test {

// The upload concurrency limiter the shared server's POST /uploads uses, so a test can hold
// every slot and observe the 429 deterministically.
std::shared_ptr<pareto_nbd::ConcurrencyLimiter> TestUploadLimiter();

// Base URL of the single shared drogon::app() instance this test binary starts once (see
// test_server_fixture.cpp's Catch2 global listener). Every HTTP-endpoint test uses this
// instead of starting its own server.
std::string TestServerBaseUrl();

}  // namespace pareto_nbd::test
