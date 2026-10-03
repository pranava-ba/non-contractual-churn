#pragma once
#include <drogon/orm/DbClient.h>

#include <exception>
#include <iostream>
#include <string>
#include <utility>
#include <vector>

namespace pareto_nbd::test {

// Deletes every job row a test registered with Track() when it goes out of scope -- also when a
// REQUIRE fails, since Catch2 unwinds the stack -- together with what hangs off those jobs:
// refit jobs created from them (source_job_id, recursively), their forecast_results, and the
// customers they first created. A customer first seen in a tracked job that another (untracked)
// job's results still reference is kept and re-pointed at that job, so cleanup never breaks a
// foreign key of a row it does not own. Without this the shared dev database accumulates junk
// rows, and old 'queued' ones would be re-pushed by a live worker's requeue sweep.
// Cleanup errors are logged to stderr and swallowed (a destructor must not throw).
class ScopedJobCleanup {
public:
    explicit ScopedJobCleanup(drogon::orm::DbClientPtr db) : db_(std::move(db)) {}
    ScopedJobCleanup(const ScopedJobCleanup&) = delete;
    ScopedJobCleanup& operator=(const ScopedJobCleanup&) = delete;
    ~ScopedJobCleanup() { Run(); }

    // Registers job_id for deletion and returns it, so it can wrap an INSERT ... RETURNING id.
    std::string Track(std::string job_id) {
        ids_.push_back(job_id);
        return job_id;
    }

    // Deletes everything tracked so far (idempotent; the destructor calls it too).
    void Run() noexcept {
        if (!db_ || ids_.empty()) return;
        try {
            std::string arr = "{";
            for (size_t i = 0; i < ids_.size(); ++i) {
                if (i > 0) arr += ',';
                arr += ids_[i];
            }
            arr += '}';
            // Every tracked job plus its refit descendants.
            const std::string all =
                db_->execSqlSync(
                       "WITH RECURSIVE t(id) AS ("
                       " SELECT unnest($1::uuid[])"
                       " UNION SELECT j.id FROM jobs j JOIN t ON j.source_job_id = t.id) "
                       "SELECT COALESCE(array_agg(id), '{}')::text AS ids FROM t",
                       arr)[0]["ids"]
                    .as<std::string>();
            db_->execSqlSync("DELETE FROM forecast_results WHERE job_id = ANY($1::uuid[])", all);
            // Only the tracked jobs' own customers are looked up (through the
            // forecast_results(customer_id) index), so the cost follows the test's rows, not the
            // size of the shared database.
            db_->execSqlSync(
                "UPDATE customers c SET first_seen_job_id = o.job_id "
                "FROM (SELECT DISTINCT ON (customer_id) customer_id, job_id FROM forecast_results "
                "      WHERE customer_id IN (SELECT id FROM customers "
                "                            WHERE first_seen_job_id = ANY($1::uuid[])) "
                "      ORDER BY customer_id, created_at) o "
                "WHERE c.id = o.customer_id AND c.first_seen_job_id = ANY($1::uuid[])",
                all);
            db_->execSqlSync("DELETE FROM customers WHERE first_seen_job_id = ANY($1::uuid[])",
                             all);
            db_->execSqlSync("DELETE FROM jobs WHERE id = ANY($1::uuid[])", all);
            ids_.clear();
        } catch (const std::exception& e) {
            try {
                std::cerr << "ScopedJobCleanup: could not delete test jobs: " << e.what() << '\n';
            } catch (...) {
            }
        } catch (...) {
        }
    }

private:
    drogon::orm::DbClientPtr db_;
    std::vector<std::string> ids_;
};

}  // namespace pareto_nbd::test
