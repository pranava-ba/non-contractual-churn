#include "pareto_nbd/ingest.hpp"

#include <algorithm>
#include <arrow/api.h>
#include <arrow/compute/api.h>
#include <arrow/compute/initialize.h>
#include <arrow/csv/api.h>
#include <arrow/io/api.h>
#include <arrow/util/value_parsing.h>  // arrow::TimestampParser (not re-exported by csv/api.h)
#include <charconv>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <ctime>
#include <iomanip>
#include <map>
#include <sstream>

namespace pareto_nbd {
namespace {

struct RawTable {
    std::shared_ptr<arrow::Table> table;
    bool has_monetary = false;
};

RawTable LoadRawTable(const std::string& path) {
    auto file_result = arrow::io::ReadableFile::Open(path);
    if (!file_result.ok()) {
        throw IngestError("could not open transaction log: " + file_result.status().ToString());
    }

    auto read_options = arrow::csv::ReadOptions::Defaults();
    auto parse_options = arrow::csv::ParseOptions::Defaults();
    auto convert_options = arrow::csv::ConvertOptions::Defaults();
    convert_options.column_types["customer_id"] = arrow::utf8();
    convert_options.column_types["transaction_date"] = arrow::timestamp(arrow::TimeUnit::SECOND);
    // Force amount to float64 rather than leaving it to Arrow's own type
    // inference: a whole-dollar CSV (e.g. "10", not "10.0") would otherwise
    // infer int64, and a malformed value (e.g. "$10.00") would infer utf8 --
    // either way DedupSameDay's static_pointer_cast<DoubleArray> on that
    // column would be undefined behavior. column_types only applies to
    // columns that actually exist in the file (see the missing-column
    // tests), so this is safe to set unconditionally even when the CSV has
    // no "amount" column at all. A CSV with genuinely non-numeric amount
    // data now fails here, in Read(), as an IngestError.
    convert_options.column_types["amount"] = arrow::float64();
    convert_options.timestamp_parsers = {arrow::TimestampParser::MakeISO8601()};

    auto reader_result = arrow::csv::TableReader::Make(
        arrow::io::default_io_context(), *file_result, read_options, parse_options, convert_options);
    if (!reader_result.ok()) {
        throw IngestError("could not parse transaction log: " + reader_result.status().ToString());
    }

    auto table_result = (*reader_result)->Read();
    if (!table_result.ok()) {
        throw IngestError("could not parse transaction log: " + table_result.status().ToString());
    }
    auto table = *table_result;

    const auto& schema = table->schema();
    if (schema->GetFieldIndex("customer_id") < 0) {
        throw IngestError("missing required column 'customer_id'");
    }
    if (schema->GetFieldIndex("transaction_date") < 0) {
        throw IngestError("missing required column 'transaction_date'");
    }
    if (table->num_rows() == 0) {
        throw IngestError("transaction log is empty");
    }

    RawTable result;
    result.table = table;
    result.has_monetary = schema->GetFieldIndex("amount") >= 0;
    if (result.has_monetary) {
        // Reject non-finite amounts here, on the unsorted table, so the reported row matches
        // the user's file. The position is counted in DATA rows (the header is not one, and
        // Arrow skips blank lines, so a physical line number could be wrong). inf/nan would
        // poison the Gamma-Gamma fit and turn every customer's CLV unavailable. Negative
        // amounts (refunds) are allowed.
        auto amount_chunks = table->GetColumnByName("amount");
        int64_t row = 0;
        for (const auto& chunk : amount_chunks->chunks()) {
            auto amounts = std::static_pointer_cast<arrow::DoubleArray>(chunk);
            for (int64_t i = 0; i < amounts->length(); ++i) {
                ++row;
                if (amounts->IsNull(i)) {
                    // Arrow's default null spellings include "", "null" and "nan".
                    throw IngestError(
                        "transaction log has a missing/empty/NaN amount value in data row " +
                        std::to_string(row));
                }
                if (amounts->IsValid(i) && !std::isfinite(amounts->Value(i))) {
                    std::ostringstream v;
                    v << amounts->Value(i);
                    throw IngestError("transaction log has a non-finite amount (" + v.str() +
                                      ") in data row " + std::to_string(row) +
                                      "; amounts must be finite numbers");
                }
            }
        }
    }
    return result;
}

constexpr int64_t kSecondsPerDay = 86400;

// Arrow 25's compute kernels (e.g. "sort_indices") are not auto-registered
// on the global FunctionRegistry via static initializers on this build --
// they require an explicit one-time arrow::compute::Initialize() call (see
// arrow/compute/initialize.h). A function-local static gives C++11
// thread-safe, exactly-once initialization without a separate call site.
void EnsureComputeInitialized() {
    static const arrow::Status init_status = arrow::compute::Initialize();
    if (!init_status.ok()) {
        throw IngestError("failed to initialize Arrow compute module: " + init_status.ToString());
    }
}

// Sorts by (customer_id, transaction_date) so every customer's rows are
// contiguous and date-ordered; the linear pass below relies on this.
std::shared_ptr<arrow::Table> SortByCustomerThenDate(const std::shared_ptr<arrow::Table>& table) {
    EnsureComputeInitialized();
    arrow::compute::SortOptions sort_options({
        arrow::compute::SortKey("customer_id", arrow::compute::SortOrder::Ascending),
        arrow::compute::SortKey("transaction_date", arrow::compute::SortOrder::Ascending),
    });
    auto indices = arrow::compute::SortIndices(table, sort_options).ValueOrDie();
    auto sorted = arrow::compute::Take(table, indices).ValueOrDie();
    return sorted.table();
}

// One row per (customer, calendar day), amounts summed within a day.
// Building this from the sorted table is a single pass since duplicate
// (customer, day) rows are guaranteed adjacent after SortByCustomerThenDate.
struct DedupedRow {
    std::string customer_id;
    int64_t day;             // days since epoch
    double amount = 0.0;
};

std::vector<DedupedRow> DedupSameDay(const std::shared_ptr<arrow::Table>& sorted, bool has_monetary) {
    auto combined = sorted->CombineChunks().ValueOrDie();
    const auto& schema = combined->schema();

    // Resolve columns by name, not position: a real uploaded CSV controls
    // its own column order (e.g. "transaction_date,customer_id,amount"),
    // which would otherwise pass column-presence validation but then
    // reinterpret the wrong Arrow array type here -- undefined behavior.
    int cust_idx = schema->GetFieldIndex("customer_id");
    int date_idx = schema->GetFieldIndex("transaction_date");
    auto cust_col = std::static_pointer_cast<arrow::StringArray>(combined->column(cust_idx)->chunk(0));
    auto date_col = std::static_pointer_cast<arrow::TimestampArray>(combined->column(date_idx)->chunk(0));
    if (cust_col->null_count() > 0) {
        throw IngestError("transaction log has a missing/empty customer_id value");
    }
    if (date_col->null_count() > 0) {
        throw IngestError("transaction log has a missing/empty transaction_date value");
    }

    std::shared_ptr<arrow::DoubleArray> amount_col;
    if (has_monetary) {
        int amount_idx = schema->GetFieldIndex("amount");
        amount_col = std::static_pointer_cast<arrow::DoubleArray>(combined->column(amount_idx)->chunk(0));
        if (amount_col->null_count() > 0) {
            throw IngestError("transaction log has a missing/empty amount value");
        }
    }

    std::vector<DedupedRow> out;
    const int64_t n = cust_col->length();
    for (int64_t i = 0; i < n; ++i) {
        std::string cust = cust_col->GetString(i);
        // Floor division: plain `/` truncates toward zero and would put 1969-12-31T12:00:00
        // on day 0 (1970-01-01) instead of day -1.
        const int64_t secs = date_col->Value(i);
        int64_t day = secs / kSecondsPerDay;
        if (secs % kSecondsPerDay < 0) --day;
        double amount = has_monetary ? amount_col->Value(i) : 0.0;

        if (!out.empty() && out.back().customer_id == cust && out.back().day == day) {
            out.back().amount += amount;   // same-day duplicate: sum
        } else {
            out.push_back({cust, day, amount});
        }
    }
    return out;
}

// "YYYY-MM-DD" -> days since 1970-01-01, via the same epoch Arrow's
// TimestampArray uses (seconds since epoch / kSecondsPerDay upstream).
int64_t ParseIsoDateToDays(const std::string& iso_date) {
    std::tm tm{};
    std::istringstream ss(iso_date);
    ss >> std::get_time(&tm, "%Y-%m-%d");
    if (ss.fail()) {
        throw IngestError("invalid as_of date (expected YYYY-MM-DD): " + iso_date);
    }
    // get_time accepts any day 1-31 for any month, and timegm/_mkgmtime would then silently
    // normalise an impossible date (2024-02-30 -> 2024-03-01). Build the calendar date and
    // check it round-trips instead. (std::chrono also covers pre-1970 dates, for which
    // _mkgmtime returns -1.)
    using namespace std::chrono;
    const year_month_day ymd{year{tm.tm_year + 1900}, month{static_cast<unsigned>(tm.tm_mon + 1)},
                             day{static_cast<unsigned>(tm.tm_mday)}};
    if (!ymd.ok() || static_cast<int>(ymd.year()) != tm.tm_year + 1900 ||
        static_cast<unsigned>(ymd.month()) != static_cast<unsigned>(tm.tm_mon + 1) ||
        static_cast<unsigned>(ymd.day()) != static_cast<unsigned>(tm.tm_mday)) {
        throw IngestError("invalid as_of date (no such calendar day): " + iso_date);
    }
    return static_cast<int64_t>(sys_days{ymd}.time_since_epoch().count());
}

std::string DaysToIsoDate(int64_t days) {
    using namespace std::chrono;
    const year_month_day ymd{sys_days{std::chrono::days{days}}};
    char buf[16];
    std::snprintf(buf, sizeof buf, "%04d-%02u-%02u", static_cast<int>(ymd.year()),
                  static_cast<unsigned>(ymd.month()), static_cast<unsigned>(ymd.day()));
    return buf;
}

}  // namespace

std::string ShiftIsoDate(const std::string& iso, int days) {
    return DaysToIsoDate(ParseIsoDateToDays(iso) + days);
}

CustomerFeatures ingest_csv(const std::string& path,
                             std::optional<std::string> as_of_iso_date) {
    RawTable raw = LoadRawTable(path);
    auto sorted = SortByCustomerThenDate(raw.table);
    auto rows = DedupSameDay(sorted, raw.has_monetary);

    int64_t as_of_day;
    if (as_of_iso_date.has_value()) {
        as_of_day = ParseIsoDateToDays(*as_of_iso_date);
        rows.erase(std::remove_if(rows.begin(), rows.end(),
                                   [as_of_day](const DedupedRow& r) { return r.day > as_of_day; }),
                   rows.end());
        if (rows.empty()) {
            throw IngestError("no transactions on or before as_of date " + *as_of_iso_date);
        }
    } else {
        as_of_day = rows.front().day;
        for (const auto& r : rows) as_of_day = std::max(as_of_day, r.day);
    }

    CustomerFeatures result;
    result.has_monetary = raw.has_monetary;
    result.as_of_date = DaysToIsoDate(as_of_day);

    size_t i = 0;
    while (i < rows.size()) {
        size_t j = i;
        while (j < rows.size() && rows[j].customer_id == rows[i].customer_id) ++j;
        // rows[i..j) is this customer's date-ordered, same-day-deduped history.
        int64_t acq_day = rows[i].day;
        size_t n_repeats = (j - i) - 1;

        result.customer_id.push_back(rows[i].customer_id);
        result.x.push_back(static_cast<double>(n_repeats));
        result.t_x.push_back(n_repeats > 0 ? (rows[j - 1].day - acq_day) / 7.0 : 0.0);
        result.T_cal.push_back((as_of_day - acq_day) / 7.0);
        if (raw.has_monetary) {
            double sum = 0.0;
            for (size_t k = i + 1; k < j; ++k) sum += rows[k].amount;
            result.m_bar.push_back(n_repeats > 0 ? sum / static_cast<double>(n_repeats) : 0.0);
        }
        i = j;
    }
    return result;
}

}  // namespace pareto_nbd
