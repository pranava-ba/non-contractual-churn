#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>
#include <algorithm>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <stdexcept>
#include <string>
#include <nlohmann/json.hpp>
#include "pareto_nbd/ingest.hpp"

namespace {

// Writes a temp CSV and removes it on scope exit, even if a REQUIRE fails.
struct TempCsv {
    explicit TempCsv(const std::string& name, const std::string& content)
        : path((std::filesystem::temp_directory_path() / name).string()) {
        std::ofstream f(path);
        f << content;
    }
    ~TempCsv() { std::remove(path.c_str()); }
    TempCsv(const TempCsv&) = delete;
    TempCsv& operator=(const TempCsv&) = delete;
    std::string path;
};

}  // namespace

TEST_CASE("ingest_csv smoke test: reads the sample fixture without throwing", "[ingest]") {
    auto features = pareto_nbd::ingest_csv(std::string(PROJECT_MODELS_DIR) + "/ingest_sample.csv");
    REQUIRE(features.customer_id.size() == 3);   // customers A, B, C
}

TEST_CASE("ingest_csv rejects a missing required column", "[ingest][errors]") {
    REQUIRE_THROWS_AS(
        pareto_nbd::ingest_csv(std::string(PROJECT_MODELS_DIR) + "/ingest_bad_missing_column.csv"),
        pareto_nbd::IngestError);
}

TEST_CASE("ingest_csv rejects an empty transaction log", "[ingest][errors]") {
    REQUIRE_THROWS_AS(
        pareto_nbd::ingest_csv(std::string(PROJECT_MODELS_DIR) + "/ingest_bad_empty.csv"),
        pareto_nbd::IngestError);
}

TEST_CASE("ingest_csv rejects a nonexistent file", "[ingest][errors]") {
    REQUIRE_THROWS_AS(pareto_nbd::ingest_csv("does_not_exist.csv"), pareto_nbd::IngestError);
}

TEST_CASE("ingest_csv detects the optional amount column", "[ingest]") {
    auto with_money = pareto_nbd::ingest_csv(std::string(PROJECT_MODELS_DIR) + "/ingest_sample.csv");
    REQUIRE(with_money.has_monetary);

    auto without_money = pareto_nbd::ingest_csv(
        std::string(PROJECT_MODELS_DIR) + "/ingest_sample_no_money.csv");
    REQUIRE_FALSE(without_money.has_monetary);
}

namespace {

// Finds the CustomerFeatures entry for a given id, or fails the test.
size_t index_of(const pareto_nbd::CustomerFeatures& f, const std::string& cust) {
    auto it = std::find(f.customer_id.begin(), f.customer_id.end(), cust);
    REQUIRE(it != f.customer_id.end());
    return static_cast<size_t>(it - f.customer_id.begin());
}

}  // namespace

TEST_CASE("ingest_csv matches the Python golden file (default as_of)", "[ingest][golden]") {
    auto features = pareto_nbd::ingest_csv(std::string(PROJECT_MODELS_DIR) + "/ingest_sample.csv");

    std::ifstream f(std::string(PROJECT_MODELS_DIR) + "/ingest_golden.json");
    nlohmann::json golden;
    f >> golden;

    REQUIRE(features.has_monetary);
    REQUIRE(features.customer_id.size() == golden["customers"].size());

    for (const auto& c : golden["customers"]) {
        size_t i = index_of(features, c["cust"].get<std::string>());
        REQUIRE(features.x[i] == Catch::Approx(c["x"].get<double>()).epsilon(1e-9));
        REQUIRE(features.t_x[i] == Catch::Approx(c["t_x"].get<double>()).epsilon(1e-9));
        REQUIRE(features.T_cal[i] == Catch::Approx(c["T_cal"].get<double>()).epsilon(1e-9));
        REQUIRE(features.m_bar[i] == Catch::Approx(c["m_bar"].get<double>()).epsilon(1e-9));
    }
}

TEST_CASE("ingest_csv matches the Python golden file (shuffled row order)", "[ingest][golden]") {
    // ingest_sample.csv is already sorted by customer-then-date, with the
    // same-day duplicate rows already adjacent -- so it never actually
    // exercises SortByCustomerThenDate. This fixture has the identical rows
    // in scrambled order (customers interleaved, the two same-day duplicate
    // rows for customer A separated by other customers' rows), and its
    // acquisition-row amount for A is written as "10" (not "10.0") to also
    // exercise the amount column being forced to float64 regardless of
    // whether the CSV happens to write whole numbers with a decimal point.
    auto features = pareto_nbd::ingest_csv(std::string(PROJECT_MODELS_DIR) + "/ingest_sample_shuffled.csv");

    std::ifstream f(std::string(PROJECT_MODELS_DIR) + "/ingest_golden.json");
    nlohmann::json golden;
    f >> golden;

    REQUIRE(features.has_monetary);
    REQUIRE(features.customer_id.size() == golden["customers"].size());

    for (const auto& c : golden["customers"]) {
        size_t i = index_of(features, c["cust"].get<std::string>());
        REQUIRE(features.x[i] == Catch::Approx(c["x"].get<double>()).epsilon(1e-9));
        REQUIRE(features.t_x[i] == Catch::Approx(c["t_x"].get<double>()).epsilon(1e-9));
        REQUIRE(features.T_cal[i] == Catch::Approx(c["T_cal"].get<double>()).epsilon(1e-9));
        REQUIRE(features.m_bar[i] == Catch::Approx(c["m_bar"].get<double>()).epsilon(1e-9));
    }
}

TEST_CASE("ingest_csv matches the Python golden file (explicit as_of)", "[ingest][golden]") {
    std::ifstream f(std::string(PROJECT_MODELS_DIR) + "/ingest_golden_as_of.json");
    nlohmann::json golden;
    f >> golden;
    std::string as_of = golden["as_of"].get<std::string>();

    auto features = pareto_nbd::ingest_csv(std::string(PROJECT_MODELS_DIR) + "/ingest_sample.csv", as_of);

    REQUIRE(features.customer_id.size() == golden["customers"].size());
    for (const auto& c : golden["customers"]) {
        size_t i = index_of(features, c["cust"].get<std::string>());
        REQUIRE(features.x[i] == Catch::Approx(c["x"].get<double>()).epsilon(1e-9));
        REQUIRE(features.t_x[i] == Catch::Approx(c["t_x"].get<double>()).epsilon(1e-9));
        REQUIRE(features.T_cal[i] == Catch::Approx(c["T_cal"].get<double>()).epsilon(1e-9));
        REQUIRE(features.m_bar[i] == Catch::Approx(c["m_bar"].get<double>()).epsilon(1e-9));
    }
}

TEST_CASE("ingest_csv matches the Python golden file (no amount column)", "[ingest][golden]") {
    auto features = pareto_nbd::ingest_csv(std::string(PROJECT_MODELS_DIR) + "/ingest_sample_no_money.csv");

    std::ifstream f(std::string(PROJECT_MODELS_DIR) + "/ingest_golden_no_money.json");
    nlohmann::json golden;
    f >> golden;

    REQUIRE_FALSE(features.has_monetary);
    REQUIRE(features.m_bar.empty());
    REQUIRE(features.customer_id.size() == golden["customers"].size());

    for (const auto& c : golden["customers"]) {
        size_t i = index_of(features, c["cust"].get<std::string>());
        REQUIRE(features.x[i] == Catch::Approx(c["x"].get<double>()).epsilon(1e-9));
        REQUIRE(features.t_x[i] == Catch::Approx(c["t_x"].get<double>()).epsilon(1e-9));
        REQUIRE(features.T_cal[i] == Catch::Approx(c["T_cal"].get<double>()).epsilon(1e-9));
    }
}

TEST_CASE("ShiftIsoDate moves a date by whole days across month and year ends", "[ingest]") {
    REQUIRE(pareto_nbd::ShiftIsoDate("2024-03-01", -1) == "2024-02-29");
    REQUIRE(pareto_nbd::ShiftIsoDate("2023-12-31", 1) == "2024-01-01");
    REQUIRE(pareto_nbd::ShiftIsoDate("2024-03-01", -182) == "2023-09-01");
    REQUIRE_THROWS_AS(pareto_nbd::ShiftIsoDate("not-a-date", 1), pareto_nbd::IngestError);
}

TEST_CASE("ingest_csv records the as-of date used", "[ingest]") {
    TempCsv csv("ingest_as_of_date_tmp.csv",
                "customer_id,transaction_date\nA,2024-01-01\nA,2024-01-29\n");
    auto features = pareto_nbd::ingest_csv(csv.path);
    REQUIRE(features.as_of_date == "2024-01-29");
    REQUIRE(pareto_nbd::ingest_csv(csv.path, "2024-01-10").as_of_date == "2024-01-10");
}

// ---- Hardening Task 1: floor-day for pre-1970 timestamps, finite amounts ----

TEST_CASE("ingest_csv puts pre-1970 timestamps on the right calendar day (floor division)",
          "[ingest][hardening]") {
    TempCsv csv("pareto_ingest_pre1970.csv",
                "customer_id,transaction_date\n"
                "A,1969-12-31T12:00:00\n"
                "A,1970-01-01T00:00:00\n");
    auto f = pareto_nbd::ingest_csv(csv.path);
    REQUIRE(f.customer_id.size() == 1);
    // Two distinct days -> one repeat. Truncating division folded both onto day 0 (x == 0).
    REQUIRE(f.x[0] == 1.0);
    REQUIRE(f.t_x[0] == Catch::Approx(1.0 / 7.0));
}

TEST_CASE("ingest_csv rejects non-finite amounts with a user-facing message naming the row",
          "[ingest][hardening]") {
    for (const char* bad : {"inf", "-inf", "nan", "1e309"}) {
        DYNAMIC_SECTION("amount " << bad) {
            TempCsv csv("pareto_ingest_nonfinite.csv",
                        std::string("customer_id,transaction_date,amount\n"
                                    "A,2024-01-01,10.0\n"
                                    "A,2024-01-08,") + bad + "\n");
            try {
                pareto_nbd::ingest_csv(csv.path);
                FAIL("expected IngestError");
            } catch (const pareto_nbd::IngestError& e) {
                const std::string msg = e.what();
                REQUIRE(msg.find("amount") != std::string::npos);
                // Counted in data rows (the header is not one): A,2024-01-08 is data row 2.
                REQUIRE(msg.find("data row 2") != std::string::npos);
            }
        }
    }
}

TEST_CASE("ingest_csv accepts negative amounts (refunds)", "[ingest][hardening]") {
    TempCsv csv("pareto_ingest_negative.csv",
                "customer_id,transaction_date,amount\n"
                "A,2024-01-01,50\n"
                "A,2024-02-01,-80\n"
                "A,2024-03-01,10\n");
    auto f = pareto_nbd::ingest_csv(csv.path);
    REQUIRE(f.has_monetary);
    REQUIRE(f.m_bar[0] == Catch::Approx(-35.0));
}

TEST_CASE("ingest_csv names the DATA row of a bad amount, not the file line (blank lines skipped)",
          "[ingest][hardening]") {
    // Arrow skips blank lines, so a physical line number would be wrong here: the bad value is
    // on file line 6 but is the 3rd data row.
    TempCsv csv("pareto_ingest_blank_lines.csv",
                "customer_id,transaction_date,amount\n"
                "A,2024-01-01,10.0\n"
                "\n"
                "A,2024-01-08,5.0\n"
                "\n"
                "A,2024-01-15,inf\n");
    try {
        pareto_nbd::ingest_csv(csv.path);
        FAIL("expected IngestError");
    } catch (const pareto_nbd::IngestError& e) {
        const std::string msg = e.what();
        INFO(msg);
        REQUIRE(msg.find("data row 3") != std::string::npos);
    }
}

TEST_CASE("ShiftIsoDate and ingest_csv reject impossible calendar dates", "[ingest][dates]") {
    for (const char* bad : {"2024-02-30", "2023-02-29", "2024-04-31", "2024-00-10", "2024-13-01",
                            "2024-01-00", "2024-01-32", ""}) {
        INFO("date '" << bad << "'");
        REQUIRE_THROWS_AS(pareto_nbd::ShiftIsoDate(bad, 0), pareto_nbd::IngestError);
    }
    // Real dates, including a leap day and pre-1970 ones, still work.
    REQUIRE(pareto_nbd::ShiftIsoDate("2024-02-29", 1) == "2024-03-01");
    REQUIRE(pareto_nbd::ShiftIsoDate("1969-12-31", 1) == "1970-01-01");
    REQUIRE(pareto_nbd::ShiftIsoDate("1960-03-01", -1) == "1960-02-29");

    TempCsv csv("pareto_ingest_bad_as_of.csv",
                "customer_id,transaction_date\nA,2024-01-01\nA,2024-01-29\n");
    REQUIRE_THROWS_AS(pareto_nbd::ingest_csv(csv.path, "2024-02-30"), pareto_nbd::IngestError);
    REQUIRE(pareto_nbd::ingest_csv(csv.path, "2024-02-29").as_of_date == "2024-02-29");
}
