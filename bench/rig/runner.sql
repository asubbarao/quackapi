-- The runner: a quackapi of its own, never the one being tested. One call at a time, and no time limit on the run.
LOAD quackapi;
SET threads = 1;
SET quackapi_selfdispatch_max_threads = 0;
SET quackapi_query_timeout_ms = 28800000;
