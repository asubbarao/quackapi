# Running programs from a route

`quackapi_run` starts a program and returns its exit code and output. `quackapi_run_lines` returns the output line by
line while the program still runs. There is no shell: the program gets the list of arguments as it is, so a value from
a request stays one argument and cannot become a command.

Both work on Linux and macOS, not on Windows.

## Say which programs may run

Nothing may run until you name it:

```sql
SET GLOBAL quackapi_run_programs = ['git', 'jq', 'wc', '/srv/app/bin/resize'];
```

- A name without `/` is looked up in `PATH` once, at this moment, and stands for that file from then on.
  `current_setting('quackapi_run_programs')` shows the paths. Later changes of `PATH`, and a `git` in `/tmp` or in the
  working directory, make no difference. A path must be absolute.
- In a call, write the name (`'git'`) or the same absolute path. Two programs with one name are refused.
- The setting is for the whole database process and is not kept in the database file. Put it in the script that starts
  your server.
- A request cannot change it. That holds for everything a request sets off, such as an error handler,
  `quackapi_selfdispatch` or `quackapi_load`, and for the hooks it creates. To also stop everyone else who can run SQL
  here, add `SET lock_configuration = true` after your settings.
- With `enable_external_access = false`, no program runs.

**Allowing a program allows everything it can do, to everyone whose SQL runs here.** `git`, `find`, `tar`, `ssh`, `awk`
and every interpreter can start other programs by themselves. If callers send their own SQL
([exec routes](sql-over-http.md)), allow only programs that are harmless with any arguments, input and variables. The
programs run as the user of the server and can read what it can read. That user should not be able to write to the
allowed files.

## The output of `git log` as JSON

```sql
SET GLOBAL quackapi_run_programs = ['git'];

CREATE ROUTE commits GET '/commits' PARAM branch VARCHAR DEFAULT 'HEAD' AS
WITH log AS MATERIALIZED (
  SELECT * FROM quackapi_run(
    ['git', 'log', '-20', '--format=%h%x1f%an%x1f%aI%x1f%s', '--end-of-options', $branch, '--'],
    cwd := '/srv/app')
), checked AS (
  SELECT CASE WHEN error IS NOT NULL THEN quackapi_error(503, 'git did not finish')::VARCHAR
              WHEN exit_code <> 0 THEN quackapi_error(404, 'No such branch')::VARCHAR
              ELSE stdout END AS stdout
  FROM log
), lines AS (
  SELECT string_split(unnest(string_split(rtrim(stdout, chr(10)), chr(10))), chr(31)) AS f FROM checked
)
SELECT f[1] AS id, f[2] AS author, f[3]::TIMESTAMPTZ AS at, f[4] AS subject FROM lines;
```

### A value that starts with `-`

Without a shell a value cannot become a command, but it can become an **option**: `--output=/srv/app/config` as the
branch makes `git log` overwrite a file. Most programs take `--` to mean that no options follow, so put it before every
value from a request:

```sql
quackapi_run(['wc', '-l', '--', $file])
```

`git` reads names of files after `--`, and wants `--end-of-options` before a branch, as above. For a program that has
neither, check the value: `PARAM name VARCHAR PATTERN '^[A-Za-z0-9_][A-Za-z0-9_.-]*$'`. A pattern is a good idea for
every file name, because `--` does not stop `../../etc/passwd`.

## A posted body through a program

`stdin` takes text or bytes. This makes a small JPEG of any image that ImageMagick reads:

```sql
SET GLOBAL quackapi_run_programs = ['convert'];

CREATE ROUTE thumbnail POST '/thumbnail' BODY BLOB FORMAT binary AS
SELECT CASE WHEN exit_code = 0 THEN stdout_blob ELSE 'not an image'::BLOB END AS body,
       CASE WHEN exit_code = 0 THEN 'image/jpeg' ELSE 'text/plain' END AS content_type,
       CASE WHEN exit_code = 0 THEN 200 WHEN error IS NULL THEN 422 ELSE 503 END AS response_status
FROM quackapi_run(['convert', '-', '-thumbnail', '200x200', 'jpg:-'], stdin := $body, timeout_ms := 10000);
```

And this counts the words of a text:

```sql
SET GLOBAL quackapi_run_programs = ['wc'];

CREATE ROUTE words POST '/words' BODY BLOB AS
SELECT stdout::BIGINT AS words FROM quackapi_run(['wc', '-w'], stdin := $body);
```

```sh
curl -X POST http://127.0.0.1:8000/words -H 'Content-Type: application/octet-stream' --data-binary 'three small words'
# [{"words":3}]
```

A filter from the caller does not belong in `jq`, because filters can read variables and files. Write the filter
yourself, and pass values with `--arg`:

```sql
quackapi_run(['jq', '-c', '--arg', 'who', $who, '.items | map(select(.owner == $who))'], stdin := $body)
```

## The output of a build, live

`quackapi_run_lines` returns `line, stream, text, exit_code`. `stream` is `stdout` or `stderr`.

```sql
SET GLOBAL quackapi_run_programs = ['make'];

CREATE ROUTE build POST '/build' FORMAT sse TIMEOUT '5m' AS
SELECT stream, text, exit_code FROM quackapi_run_lines(['make', 'test'], cwd := '/srv/app');
```

```text
data: {"stream":"stdout","text":"compiling a.c","exit_code":null}

data: {"stream":"stderr","text":"a.c:3: warning: unused variable","exit_code":null}

data: {"stream":"exit","text":null,"exit_code":2}
```

- **The last row is always the end**, with `stream` = `exit` and the exit code. If the program could not start or was
  stopped by `timeout_ms`, `exit_code` is NULL and `text` says why. A client that gets no such row knows that the answer
  is not complete. If you only want the output, add `WHERE stream <> 'exit'`.
- Each line is sent when the program writes it. `FORMAT ndjson WITH (stream := true)` works the same way.
  `ORDER BY` and aggregates wait for the end, as they must.
- `TIMEOUT` limits the wait for the **next** line, 30 seconds unless you say otherwise. Give a program that is silent
  for longer a longer one. `timeout_ms := …` in the call limits the whole run.
- Many programs keep their output back when it does not go to a terminal. `stdbuf -oL`, `python3 -u` or `grep
  --line-buffered` turn that off.
- A client that reads slowly makes the program wait. At most about 1 MiB of lines is kept for it.
- `CREATE STREAM` runs its query again and again. For the output of one program, use a route as here.

## Not too many at once

Ten requests start ten programs. A lane is the limit for programs that need much memory or many cores:

```sql
SET GLOBAL quackapi_run_programs = ['xz'];
CREATE LANE heavy WITH (at_once = 2);

CREATE ROUTE compress POST '/compress' BODY BLOB FORMAT binary AS
SELECT stdout_blob AS body, 'application/x-xz' AS content_type
FROM quackapi_run(['xz', '-9', '--stdout'], stdin := $body, lane := 'heavy');
```

## A long program as a background job

```sql
SET GLOBAL quackapi_run_programs = ['pg_dump'];

CREATE ROUTE backup POST '/backups' ASYNC (timeout = '2h') AS
SELECT exit_code, stderr FROM quackapi_run(['pg_dump', '--file=/backups/app.dump', '--format=custom', 'app']);
```

The client gets a `202` and an address to ask for the result. See [background jobs](background-jobs.md). A job can run
more than once, so the program should be safe to repeat.

## What you get back

`quackapi_run` is one row, from `FROM quackapi_run(…)`, or one struct, from `SELECT quackapi_run(…)`. The second form
takes its arguments from columns and runs once for each row, one after another.

| Column | |
|---|---|
| `exit_code` | NULL when the program did not start or did not finish. 128 + *n* when signal *n* ended it, as in a shell |
| `stdout` | NULL when it is not UTF-8. Then use `stdout_blob` |
| `stdout_blob` | The exact bytes |
| `stderr` | Bytes that are not UTF-8 become `?` |
| `duration_ms` | |
| `error` | Why there is no exit code: `could not start: …`, `timed out after … ms`, `output is larger than …` |

**A program that fails is a row, not an SQL error**, so look at `exit_code` and `error` before you use `stdout`. After a
timeout, or with too much output, `stdout` is NULL: half of an output never passes for all of it. `stderr` has what was
written until then. It can hold paths and other details, so think before you send it to clients.

SQL errors are left for mistakes in the handler: a program that is not allowed, or an option of the wrong type.

| Option | |
|---|---|
| `stdin` | `VARCHAR` or `BLOB`. Without it, the input is empty |
| `timeout_ms` | Limit for this program. The time limit of the request counts as well |
| `cwd` | Where it runs. Default: the server's own working directory |
| `env` | `MAP {'NAME': 'value'}`, added to the variables below. A NULL value removes one |
| `lane` | Starts it when this [lane](self-dispatch.md#lanes-how-much-at-once) has a free turn, and holds the turn until it has ended. Waiting does not count as `timeout_ms`, but the time limit of the request goes on |

stdout and stderr together may be as large as `quackapi_max_response_bytes` (16 MiB), or `max_response_bytes` of the
server. For `quackapi_run_lines` that is the limit for one line.

### Variables

The server's variables often hold passwords, so a program gets only `PATH`, `HOME`, `USER`, `LOGNAME`, `LANG`,
`LANGUAGE`, `LC_*`, `TZ` and `TMPDIR` of them. Pass on others by name:

```sql
quackapi_run(['aws', 's3', 'ls'], env := MAP {'AWS_PROFILE': 'backup'})
```

`env` cannot set `PATH`, `LD_*`, `DYLD_*`, `GCONV_PATH`, `BASH_ENV`, `BASH_FUNC_*`, `SHELLOPTS` or `PS4`, which would
load other code into an allowed program. Other variables that do so for one program, such as `PYTHONPATH` or
`GIT_SSH_COMMAND`, are yours to keep away from callers.

## When a program is stopped

The program and everything it started are killed (`SIGKILL`) when

- `timeout_ms` or the time limit of the request is over,
- the client leaves, if the server runs with `cancel_on_disconnect := true`. Without that, `quackapi_run` runs to its
  end or its limit, and `quackapi_run_lines` until its next line,
- the query is interrupted, for example by `quackapi_cancel_request`, or a job is cancelled,
- the server stops.

When the program itself ends, whatever it left in the background is killed too. A program that makes itself a daemon
(`setsid`) escapes; start those with your service manager. If the server itself is killed with `kill -9`, Linux ends the
program, but not what it started in turn.

The program has no terminal, so one that asks for a password fails and does not wait. It gets no open files or
connections of the server.

## How fast

Starting a program takes a few milliseconds. Requests a second for a route that runs `/usr/bin/echo x`, on 4 cores that
were busy with other work at the same time, so expect more:

| | 1 client | 16 clients |
|---|---|---|
| `SELECT quackapi_run(…)` | 92 to 134 | 433 to 513 |
| `FROM quackapi_run(…)` | 134 to 158 | 436 to 561 |
| `read_text('/usr/bin/echo x \|')` with `shellfs` | 67 to 89 | 148 to 228 |

The same route without a program answers about 3,200. `shellfs` starts a shell for each command as well. Each running program occupies its request's
[worker](running-a-server.md#how-many-requests-at-once), and the table forms wait without one
of DuckDB's threads.

## When to use `shellfs` instead

The community extension [`shellfs`](https://duckdb.org/community_extensions/extensions/shellfs) reads a shell command
like a file: `FROM read_csv('zcat logs/*.gz | grep ERROR |')`. It has pipes and globs, any reader can parse the output
while it arrives, and it writes to commands too. Use it for commands that you write yourself.

**Never put a value from a request into a `shellfs` command.** `read_text('echo ' || $h || ' |')` runs any command that a
caller sends as `$(…)`. Its commands also go on after the request has timed out, and errors show the command line to the
client.
