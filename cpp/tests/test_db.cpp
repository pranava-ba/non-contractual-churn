#include <catch2/catch_test_macros.hpp>

#include "pareto_nbd/db.hpp"
#include "scoped_env.hpp"

TEST_CASE("ConnectDb connects and ApplySchema seeds the default business", "[db]") {
    auto db = pareto_nbd::ConnectDb(pareto_nbd::kTestConnString);
    if (!db) { SKIP("Postgres not reachable at " + pareto_nbd::kTestConnString); }

    pareto_nbd::ApplySchema(db, std::string(PROJECT_ROOT_DIR) + "/db/schema.sql");

    auto result = db->execSqlSync(
        "SELECT name FROM businesses WHERE id = $1::uuid", pareto_nbd::kDefaultBusinessId);
    REQUIRE(result.size() == 1);
    REQUIRE(result[0]["name"].as<std::string>() == "default");
}

TEST_CASE("DbConnStringFromEnv defaults to the dev DSN and follows PARETO_DB_CONN", "[db][i7]") {
    {
        pareto_nbd::test::ScopedEnv env("PARETO_DB_CONN", std::nullopt);
        REQUIRE(pareto_nbd::DbConnStringFromEnv() == pareto_nbd::kTestConnString);
    }
    {
        const std::string dsn = "host=db.internal port=6543 dbname=x user=y password=z";
        pareto_nbd::test::ScopedEnv env("PARETO_DB_CONN", dsn);
        REQUIRE(pareto_nbd::DbConnStringFromEnv() == dsn);
    }
}
