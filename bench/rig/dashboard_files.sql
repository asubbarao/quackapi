-- Points the dashboard at the Parquet copies in $RIG_DIR instead of the runner's database, which only one process can open.
-- Load after log.sql and profile_log.sql, before dashboard.sql, in a database of its own.
DROP TABLE runs;
DROP TABLE server_log;
DROP TABLE calls;
DROP TABLE profiles;
CREATE OR REPLACE VIEW runs AS FROM read_parquet(concat(getenv('RIG_DIR'), '/runs/*/*.parquet'), hive_partitioning := true, union_by_name := true);
CREATE OR REPLACE VIEW server_log AS FROM read_parquet(concat(getenv('RIG_DIR'), '/server_log/*/*.parquet'), hive_partitioning := true, union_by_name := true);
CREATE OR REPLACE VIEW calls AS FROM read_parquet(concat(getenv('RIG_DIR'), '/calls/*/*.parquet'), hive_partitioning := true, union_by_name := true);
CREATE OR REPLACE VIEW profiles AS FROM read_parquet(concat(getenv('RIG_DIR'), '/profiles/*/*.parquet'), hive_partitioning := true, union_by_name := true);
