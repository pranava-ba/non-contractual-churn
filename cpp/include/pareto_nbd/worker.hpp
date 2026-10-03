#pragma once
#include <atomic>
#include <drogon/nosql/RedisClient.h>
#include <drogon/orm/DbClient.h>
#include <string>
#include "pareto_nbd/forecast.hpp"
#include "pareto_nbd/ingest.hpp"
#include "pareto_nbd/interval.hpp"
#include "pareto_nbd/queue.hpp"
#include "pareto_nbd/storage.hpp"

namespace pareto_nbd {

// Loads the job's CSV, runs the full estimation pipeline (ingest -> amortized Pareto/NBD ->
// closed-form P(alive)/E[x*] -> Gamma-Gamma CLV), writes one forecast_results row per customer
// (always, regardless of scoring success), and marks the job done or failed. Never throws --
// every step (including the initial status update and upload_path lookup) runs inside one
// catch-all; a failure is recorded as the job's error_reason (spec §6: worker exceptions mark
// the job failed with a user-facing reason string, never a raw stack trace). Marking the job
// failed is itself best-effort: if that also fails (e.g. job_id is not a valid UUID, or the
// database is unreachable) the error is logged to stderr and swallowed.
void ProcessOneJob(const std::string& job_id, drogon::orm::DbClientPtr db, UploadStorage& storage);

// One worker lane: repeatedly BLPOPs a job id from queue_key (waiting at most
// poll_timeout_seconds per attempt) and runs ProcessOneJob on it, until `stop` becomes true
// (checked between attempts, so shutdown latency is up to poll_timeout_seconds plus the job in
// flight). Each iteration, dequeue included, runs inside a catch-all: an unexpected exception
// costs at most that one iteration, never the loop or the thread. `redis` must not be shared
// with another thread's blocking pop; `db` (a Drogon client) and `storage` may be shared.
void RunWorkerLoop(drogon::nosql::RedisClientPtr redis, drogon::orm::DbClientPtr db,
                   UploadStorage& storage, const std::string& queue_key,
                   const std::atomic<bool>& stop, int poll_timeout_seconds = 5);

// The per-cohort scoring + write step ProcessOneJob runs once it has already-ingested
// features and an already-predicted population ParetoNbdParams (from AmortizedModel). Split
// out from ProcessOneJob so tests can exercise the overflow and CLV logic directly with
// hand-picked parameters (e.g. models/forecast_golden.json's known overflow case), without
// depending on the real ONNX model happening to predict that exact (alpha, beta) from some
// crafted CSV. Writes `customers` and `forecast_results` rows for job_id (one per customer,
// always); does not touch the job's own status (ProcessOneJob marks it done/failed around this
// call). Never throws for a per-customer ForecastOverflowError -- that customer's
// forecast_results row is inserted with data_quality='forecast_unavailable' and placeholder
// 0.0 values (see worker.cpp); additionally, x==0 customers who score successfully get
// data_quality='insufficient_history'. A customer whose Gamma-Gamma CLV is not finite
// (posterior_mean_nu's documented NaN when the posterior shape is <= 1) gets 0.0 CLV
// placeholders and, if they would otherwise have been 'ok', data_quality='clv_unavailable'
// (a more specific existing flag is kept). All others get 'ok'. An unrelated unexpected
// exception (e.g. a DB error) propagates to the caller.
// When `intervals` is non-null with a method other than None, a scorable customer with CLV gets
// `clv_lower/upper = nu * count bounds`, widened to include `clv_point`; otherwise
// lower == upper == point.
void ScoreCohortAndWriteResults(const std::string& job_id, drogon::orm::DbClientPtr db,
                                 const CustomerFeatures& cohort, const ParetoNbdParams& params,
                                 const CountIntervals* intervals = nullptr);

}  // namespace pareto_nbd
