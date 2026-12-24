#pragma once
#include <drogon/orm/DbClient.h>

#include <exception>
#include <iostream>
#include <string>
#include <utility>
#include <vector>

#include "pareto_nbd/retention.hpp"
#include "pareto_nbd/storage.hpp"

namespace pareto_nbd::test {

// Deletes every job row a test registered with Track() when it goes out of scope -- also when a
// REQUIRE fails, since Catch2 unwinds the stack -- together with what hangs off those jobs:
// refit jobs created from them (source_job_id, recursively), their forecast_results, and the
// customers they first created. The rows go through the production delete routine
// (pareto_nbd::DeleteJobRows, which DELETE /jobs/{id} and the retention purge use), so the test
// helper and the product share one definition of "delete a job": a customer first seen in a
// tracked job that another (untracked) job's results still reference is kept and re-pointed at
// that job, so cleanup never breaks a foreign key of a row it does not own. Unlike the product,
// the helper does not look at the status (a test's queued or running rows go too) and deletes
// the refit descendants instead of unlinking them.
//
// With a storage_root (the LocalDiskStorage root the test's jobs live in), the jobs' files go
// too, the same way the product removes them (pareto_nbd::RemoveJobFiles: the upload, the saved
// draws and the mcmc/<id>_* intermediates; an upload another job still references is kept).
// Without this the shared dev database accumulates junk rows, and old 'queued' ones would be
// re-pushed by a live worker's requeue sweep. Cleanup errors are logged to stderr and swallowed
// (a destructor must not throw).
class ScopedJobCleanup {
public:
    explicit ScopedJobCleanup(drogon::orm::DbClientPtr db, std::string storage_root = "")
        : db_(std::move(db)), storage_root_(std::move(storage_root)) {}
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
            std::vector<std::string> all;
            for (const auto& r : db_->execSqlSync(
                     "WITH RECURSIVE t(id) AS ("
                     " SELECT unnest($1::uuid[])"
                     " UNION SELECT j.id FROM jobs j JOIN t ON j.source_job_id = t.id) "
                     "SELECT id::text AS id FROM t",
                     arr)) {
                all.push_back(r["id"].as<std::string>());
            }
            const std::vector<pareto_nbd::JobFiles> files = pareto_nbd::DeleteJobRows(*db_, all);
            if (!storage_root_.empty()) {
                pareto_nbd::LocalDiskStorage storage(storage_root_);
                for (const auto& f : files) (void)pareto_nbd::RemoveJobFiles(db_, storage, f);
            }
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
    std::string storage_root_;
    std::vector<std::string> ids_;
};

}  // namespace pareto_nbd::test
