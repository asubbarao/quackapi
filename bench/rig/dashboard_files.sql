-- Points the dashboard at the Parquet copies in $RIG_DIR instead of the runner's database, which only one process can open.
-- Load after log.sql and profile_log.sql, before dashboard.sql, in a database of its own. A run saved before a column existed has NULL there.
CREATE TABLE measurements_layout AS FROM measurements WITH NO DATA;
CREATE OR REPLACE VIEW measurements AS FROM measurements_layout UNION ALL BY NAME FROM read_parquet(concat(getenv('RIG_DIR'), '/measurements/*/*.parquet'), hive_partitioning := true, union_by_name := true);

CREATE TABLE runs_layout AS FROM runs WITH NO DATA;
DROP TABLE runs;
CREATE VIEW runs AS FROM runs_layout UNION ALL BY NAME FROM read_parquet(concat(getenv('RIG_DIR'), '/runs/*/*.parquet'), hive_partitioning := true, union_by_name := true);

CREATE TABLE server_log_layout AS FROM server_log WITH NO DATA;
DROP TABLE server_log;
CREATE VIEW server_log AS FROM server_log_layout UNION ALL BY NAME FROM read_parquet(concat(getenv('RIG_DIR'), '/server_log/*/*.parquet'), hive_partitioning := true, union_by_name := true);

CREATE TABLE calls_layout AS FROM calls WITH NO DATA;
DROP TABLE calls;
CREATE VIEW calls AS FROM calls_layout UNION ALL BY NAME FROM read_parquet(concat(getenv('RIG_DIR'), '/calls/*/*.parquet'), hive_partitioning := true, union_by_name := true);

CREATE TABLE profiles_layout AS FROM profiles WITH NO DATA;
DROP TABLE profiles;
CREATE VIEW profiles AS FROM profiles_layout UNION ALL BY NAME FROM read_parquet(concat(getenv('RIG_DIR'), '/profiles/*/*.parquet'), hive_partitioning := true, union_by_name := true);
