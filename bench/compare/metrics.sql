-- Saves a run as data: Parquet partitioned by run_id, one folder per table, so runs line up side by side.
-- A page or a later query reads them back with read_parquet('<METRICS_DIR>/cells/*/*.parquet').
SET VARIABLE metrics_dir = getenv('METRICS_DIR');

CREATE OR REPLACE VIEW run_info AS
WITH clock AS (
    SELECT min(rows[1].started_at::TIMESTAMPTZ) AS started_at, max(rows[1].started_at::TIMESTAMPTZ) AS last_step_at FROM steps
)
SELECT run_id, matrix, quackapi_commit, draft_commit, library_version AS duckdb_version, repeats, seconds_per_cell,
       server_cpus, load_cpus, started_at, last_step_at
FROM bench_env CROSS JOIN clock CROSS JOIN pragma_version();

CREATE OR REPLACE VIEW commands AS     -- the exact command behind every measurement
SELECT block_no, step_no, kind, track, stack, workload, connections, repeat_no, status, error, executable_sql,
       rows[1].started_at::TIMESTAMPTZ AS started_at
FROM steps;

COPY (SELECT * FROM run_info)
  TO (getvariable('metrics_dir') || '/runs') (FORMAT parquet, PARTITION_BY (run_id), OVERWRITE_OR_IGNORE);
COPY (SELECT run_id, c.* FROM cells c CROSS JOIN bench_env)
  TO (getvariable('metrics_dir') || '/cells') (FORMAT parquet, PARTITION_BY (run_id), OVERWRITE_OR_IGNORE);
COPY (SELECT run_id, s.* FROM summary s CROSS JOIN bench_env)
  TO (getvariable('metrics_dir') || '/summary') (FORMAT parquet, PARTITION_BY (run_id), OVERWRITE_OR_IGNORE);
COPY (SELECT run_id, c.* FROM contract c CROSS JOIN bench_env)
  TO (getvariable('metrics_dir') || '/contract') (FORMAT parquet, PARTITION_BY (run_id), OVERWRITE_OR_IGNORE);
COPY (SELECT run_id, c.* FROM commands c CROSS JOIN bench_env)
  TO (getvariable('metrics_dir') || '/commands') (FORMAT parquet, PARTITION_BY (run_id), OVERWRITE_OR_IGNORE);
