# Install

quackapi needs DuckDB 2.0. An extension only loads in the exact DuckDB version it was built for, so the version
of your `duckdb` decides which build you need.

| | |
|---|---|
| DuckDB this repository builds and tests against | 2.0.0. Releases are also tested with 2.0.1 |
| Linux and macOS | Intel/AMD and ARM |
| Windows | Intel/AMD (`windows_amd64`) |
| Not available | WebAssembly, which cannot open server sockets; Windows on ARM; MinGW and Rtools builds of DuckDB |

The automated tests of this repository run on Linux. The community repository compiles every build in the table.

## From the community repository

```sql
INSTALL quackapi FROM community;
LOAD quackapi;
```

`INSTALL` is needed once, `LOAD` in every session. The community repository builds from the commit named in
[its own description file](https://github.com/duckdb/community-extensions/blob/main/extensions/quackapi/description.yml),
so it can be behind this repository. The [changelog](../../CHANGELOG.md) marks what is not released yet.

If `INSTALL` says that it failed to download the extension, there is no build for your DuckDB version yet. Check
yours with `SELECT version();`, then use the version above or build from source.

## From source

You need Git, CMake, Ninja, Python 3 and a C++17 compiler.

```sh
git clone --recurse-submodules https://github.com/asubbarao/quackapi
cd quackapi
GEN=ninja make release
./build/release/duckdb
```

The build includes DuckDB itself, so the first one is slow. The `duckdb` it makes has quackapi inside: run
`LOAD quackapi;` and nothing needs installing.

To use the extension you built in another DuckDB 2.0.0, start that one with `duckdb -unsigned` and load the file:

```sql
LOAD 'build/release/extension/quackapi/quackapi.duckdb_extension';
```

## Without internet access

Copy an extension file built as above to the machine and load it the same way. The files attached to the
[GitHub releases](https://github.com/asubbarao/quackapi/releases) are for DuckDB 1.5 and do not load in 2.0.

## Extensions that quackapi can use

None is needed for ordinary routes. These features need one:

| Feature | Extension | Who installs it |
|---|---|---|
| `BODY SCHEMA` | `json_schema` | you, from Query.Farm, as below |
| Routes that also run [on a schedule](scheduled-routes.md) | `cronjob` | you, from Query.Farm, as below |
| [HTML templates](html-pages.md) | `tera` | you, from Query.Farm, as below |
| `quack_from_routes`, `quack_from_models` | `sitting_duck` | quackapi, at first use |
| Faster calls [to other services](../curl_httpfs.md) | `curl_httpfs` | quackapi, at each `quackapi_serve`. Without it, calls use DuckDB's own client |

Query.Farm publishes the DuckDB 2.0 builds of the first three in its own repository. Add it once, then install:

```sql
SET allow_extension_repositories = 'allowed';
CREATE EXTENSION REPOSITORY IF NOT EXISTS query_farm
  WITH PREFIX 'https://duckdb-extensions.query.farm';
INSTALL json_schema FROM query_farm;
LOAD json_schema FROM query_farm;
```

DuckDB remembers the repository, but it finds these extensions only when `LOAD` names it too: write
`LOAD tera FROM query_farm`, not `LOAD tera`.
