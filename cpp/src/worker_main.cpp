#include <drogon/drogon.h>
#include <algorithm>
#include <atomic>
#include <cstdlib>
#include <exception>
#include <iostream>
#include <string>
#include <thread>
#include <vector>
#include "pareto_nbd/db.hpp"
#include "pareto_nbd/queue.hpp"
#include "pareto_nbd/storage.hpp"
#include "pareto_nbd/worker.hpp"

namespace {
// Reads a non-negative thread count from the environment, clamped to [0, 16]; `fallback` when
// the variable is unset or not a number.
int EnvCount(const char* name, int fallback) {
    const char* v = std::getenv(name);
    if (!v || !*v) { return fallback; }
    try {
        return (std::min)(16, (std::max)(0, std::stoi(v)));
    } catch (...) {
        return fallback;
    }
}
}  // namespace

int main() {
    int fast = EnvCount("PARETO_FAST_WORKERS", 2);
    int slow = EnvCount("PARETO_SLOW_WORKERS", 1);
    if (fast < 1) { fast = 1; }  // quick jobs must always have a lane (slow = 0 just disables MCMC's)

    // One shared Drogon DB client (thread-safe) sized for every lane thread plus one spare.
    auto db = pareto_nbd::ConnectDb(pareto_nbd::kTestConnString, static_cast<size_t>(fast + slow + 1));
    std::string upload_dir;
    try {
        upload_dir = pareto_nbd::ResolveUploadDir();
    } catch (const std::exception& e) {
        std::cerr << "worker: " << e.what() << "\n";
        return 1;
    }
    pareto_nbd::LocalDiskStorage storage(upload_dir);
    if (!db) {
        std::cerr << "worker: Postgres/Redis unreachable, exiting\n";
        return 1;
    }

    // Each lane thread blocks in BLPOP, so each owns its own Redis client.
    struct Lane { drogon::nosql::RedisClientPtr redis; const std::string* queue; };
    std::vector<Lane> lanes;
    for (int i = 0; i < fast + slow; ++i) {
        auto redis = pareto_nbd::ConnectRedis(pareto_nbd::kTestRedisUri);
        if (!redis) {
            std::cerr << "worker: Postgres/Redis unreachable, exiting\n";
            return 1;
        }
        lanes.push_back({redis, i < fast ? &pareto_nbd::kJobQueueKey : &pareto_nbd::kSlowJobQueueKey});
    }

    std::cout << "worker: " << fast << " fast + " << slow
              << " slow lane thread(s), polling for jobs...\n";
    std::atomic<bool> stop{false};  // never set: the process runs until killed
    std::vector<std::thread> threads;
    for (auto& lane : lanes) {
        threads.emplace_back([&, redis = lane.redis, queue = lane.queue] {
            pareto_nbd::RunWorkerLoop(redis, db, storage, *queue, stop);
        });
    }
    for (auto& t : threads) { t.join(); }
}
