#pragma once

#include <memory>
#include "duckdb/function/table_function.hpp"
#include "duckdb/main/extension/extension_loader.hpp"
#include "duckdb/parser/parser_extension.hpp"

#include "quackapi_state.hpp"

#include <functional>

namespace duckdb {

class Connection;

//! CREATE [OR REPLACE] QUEUE / DROP QUEUE syntax.
//! Grammar:
//!   CREATE [OR REPLACE] QUEUE <name>
//!     [WITH (max_attempts=<n>, visibility_timeout='30s'|30, backoff_base_seconds=<n>)]
//!   DROP QUEUE <name>
ParserExtension QueueDdlParserExtension();

//! Register quackapi_enqueue / dequeue / ack / nack / queues functions.
void RegisterQuackapiQueueFunctions(ExtensionLoader &loader);

//! Ensure the durable quackapi_jobs table + sequence exist (idempotent).
void EnsureQuackapiJobsTable(DatabaseInstance &db);

//! SQL for the current time in UTC, as the TIMESTAMP columns of quackapi's tables have it. now()::TIMESTAMP is in the
//! session's time zone once ICU is loaded: leases and retries would jump with summer time and SET TimeZone.
#define QUACKAPI_UTC_NOW "make_timestamp(epoch_us(now()))"
//! A waiting job is due. Also one that was last written in the future: the clock has been set back since, and the job
//! would wait until it is where it was.
#define QUACKAPI_JOB_DUE "(visible_at <= " QUACKAPI_UTC_NOW " OR updated_at > " QUACKAPI_UTC_NOW " + INTERVAL 1 MINUTE)"

//===--------------------------------------------------------------------===//
// The queue for quackapi's own workers (quackapi_jobs.hpp): what the SQL functions do, one job at a time
//===--------------------------------------------------------------------===//

//! One claimed job. Whoever claims it again gets a higher generation, which makes this one void.
struct QuackapiDelivery {
	QuackapiQueue queue;
	int64_t job_id = 0;
	string payload;
	int64_t generation = 0;
	//! 1 for the first.
	int32_t attempt = 0;
	//! The job's own, which can differ from the queue's.
	int32_t max_attempts = 0;
	int32_t priority = 0;
	//! While this exists, the job is not taken for one whose worker is gone, whatever the clock says
	//! (QuackapiHeldJobs).
	std::shared_ptr<void> held;
};

//! Runs in the transaction that ends a delivery, so its writes and the job's new status commit together.
using quackapi_delivery_step_t = std::function<void(Connection &con)>;

//! SQL over the columns of quackapi_jobs: a worker has something to do with the job, now.
string QuackapiJobsToClaim(DatabaseInstance &db);
//! Creates the jobs table, and the queue with these options unless one of that name exists.
void QuackapiEnsureQueue(DatabaseInstance &db, const QuackapiQueue &defaults);
//! Adds the columns that a jobs table of an earlier version lacks, if there is one.
void QuackapiUpgradeJobsTable(DatabaseInstance &db);
//! Adds a job in the transaction of `con`. Returns its id.
int64_t QuackapiInsertJob(Connection &con, const QuackapiQueue &queue, const string &payload, int32_t priority = 0);
//! Makes a job dead that has not ended, whoever holds it, and runs `also` in the same transaction. False when it had
//! ended.
bool QuackapiCancelJob(DatabaseInstance &db, int64_t job_id, const string &error, const quackapi_delivery_step_t &also);
//! Claims the job of the highest priority, and of those the oldest, that is due and meets `condition`, SQL over the
//! columns of quackapi_jobs.
bool QuackapiClaimJob(DatabaseInstance &db, const QuackapiQueue &queue, const string &condition,
                      QuackapiDelivery &delivery);
//! The same for at most `count` jobs.
vector<QuackapiDelivery> QuackapiClaimJobs(DatabaseInstance &db, const QuackapiQueue &queue, const string &condition,
                                           int32_t count);
//! Marks the job done. False when the delivery is void; `also` did not run then.
bool QuackapiFinishJob(DatabaseInstance &db, const QuackapiDelivery &delivery, const quackapi_delivery_step_t &also);
//! Puts the job back after `delay_sec` (negative: the queue's backoff), or makes it dead when `retry` is false or its
//! attempts are used up. Returns 'pending', 'dead', or 'stale' when the delivery is void.
string QuackapiFailJob(DatabaseInstance &db, const QuackapiDelivery &delivery, bool retry, const string &error,
                       int32_t delay_sec = -1, const quackapi_delivery_step_t &when_dead = nullptr);
//! Puts back a job that was interrupted through no fault of its own. The attempt does not count.
string QuackapiReturnJob(DatabaseInstance &db, const QuackapiDelivery &delivery);
//! Deletes at most `limit` ended jobs of this queue that ended `keep_sec` ago or earlier, and tells how many.
idx_t QuackapiPurgeQueue(Connection &con, const string &queue, int64_t keep_sec, idx_t limit,
                         const string &condition = "true");
//! Starts the lease again. False when the delivery is void.
bool QuackapiRenewJob(DatabaseInstance &db, const QuackapiDelivery &delivery);

//! For a function that writes through a connection of its own and waits for it (SetModifiedDatabasesCallback). A DELETE
//! that calls one holds a lock on its table, which an automatic checkpoint waits for, and the checkpoint may be the
//! function's own commit: neither would ever end. This has the DELETE keep checkpoints away for as long as it runs, as
//! an UPDATE does anyway.
void QuackapiWritesElsewhere(ClientContext &context, FunctionModifiedDatabasesInput &input);

} // namespace duckdb
