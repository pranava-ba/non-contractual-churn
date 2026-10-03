#include <drogon/drogon.h>
#include <algorithm>
#include <atomic>
#include <cstdlib>
#include <exception>
#include <string>
#include <thread>
#include <vector>
#include "pareto_nbd/db.hpp"
#include "pareto_nbd/queue.hpp"
#include "pareto_nbd/storage.hpp"
#include "pareto_nbd/worker.hpp"

int main() {
    // PARETO_FAST_WORKERS / PARETO_SLOW_WORKERS: lane thread counts, each clamped to [1, 16].
    // Neither lane can be turned off -- the API sends refits and mid-sized auto uploads to the
    // slow queue whether or not anything consumes it (see ParseLaneCounts).
    const pareto_nbd::LaneCounts lanes = pareto_nbd::ParseLaneCounts(
        std::getenv("PARETO_FAST_WORKERS"), std::getenv("PARETO_SLOW_WORKERS"));
    const int lease_s = pareto_nbd::JobLeaseSeconds();
    const int heartbeat_s = pareto_nbd::HeartbeatIntervalSeconds();
    if (lease_s < 3 * heartbeat_s) {
        pareto_nbd::LogLine("worker: warning: PARETO_JOB_LEASE_S (" + std::to_string(lease_s) +
                            ") is under 3x PARETO_HEARTBEAT_S (" + std::to_string(heartbeat_s) +
                            "); live jobs may be reaped");
    }

    // One shared Drogon DB client (thread-safe) sized for every lane thread, the reaper and a
    // spare (heartbeats are fire-and-forget on the same client).
    auto db = pareto_nbd::ConnectDb(pareto_nbd::kTestConnString,
                                    static_cast<size_t>(lanes.fast + lanes.slow + 2));
    std::string upload_dir;
    try {
        upload_dir = pareto_nbd::ResolveUploadDir();
    } catch (const std::exception& e) {
        pareto_nbd::LogLine(std::string("worker: ") + e.what());
        return 1;
    }
    pareto_nbd::LocalDiskStorage storage(upload_dir);
    if (!db) {
        pareto_nbd::LogLine("worker: Postgres/Redis unreachable, exiting");
        return 1;
    }

    std::atomic<bool> stop{false};  // never set: the process runs until killed
    // Reaper: one sweep straight away (jobs a previous worker process left 'running' when it
    // died), then every kReaperIntervalSeconds -- or every quarter lease when a shorter lease is
    // configured, so a dead job is still failed soon after its lease runs out.
    const int reaper_interval_s =
        (std::min)(pareto_nbd::kReaperIntervalSeconds, (std::max)(1, lease_s / 4));
    std::thread reaper([&] { pareto_nbd::RunReaperLoop(db, lease_s, reaper_interval_s, stop); });

    auto threads = pareto_nbd::StartLanes(lanes, db, storage, pareto_nbd::kJobQueueKey,
                                          pareto_nbd::kSlowJobQueueKey, stop,
                                          pareto_nbd::kTestRedisUri);
    if (threads.empty()) {
        pareto_nbd::LogLine("worker: Postgres/Redis unreachable, exiting");
        stop = true;
        reaper.join();
        return 1;
    }
    pareto_nbd::LogLine("worker: " + std::to_string(lanes.fast) + " fast + " +
                        std::to_string(lanes.slow) + " slow lane thread(s), lease " +
                        std::to_string(lease_s) + " s, heartbeat " + std::to_string(heartbeat_s) +
                        " s, reaper every " + std::to_string(reaper_interval_s) +
                        " s, polling for jobs...");
    for (auto& t : threads) { t.join(); }
    reaper.join();
}
