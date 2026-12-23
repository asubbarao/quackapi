# syntax=docker/dockerfile:1

# A server for one app.sql file. How to use it: docs/guide/docker.md
#
#   docker build -t quackapi .
#   docker run -p 127.0.0.1:8000:8000 -v ./app.sql:/app/app.sql:ro quackapi

FROM debian:trixie-slim AS build
RUN apt-get update && apt-get install -y --no-install-recommends ca-certificates ccache cmake g++ make ninja-build python3
# DUCKDB_COMMIT is the commit of the duckdb submodule. The build context has no .git to read it from, and DuckDB
# reports it as its source_id. test/python/test_docker.py fails when the two differ.
ENV DUCKDB_COMMIT=d54cbbe3df17e8e5ce68312f483b4155836112aa \
    GEN=ninja \
    ENABLE_EXTENSION_AUTOLOADING=1 \
    ENABLE_EXTENSION_AUTOINSTALL=1 \
    EXT_RELEASE_FLAGS="-DBUILD_UNITTESTS=0 -DCMAKE_C_COMPILER_LAUNCHER=ccache -DCMAKE_CXX_COMPILER_LAUNCHER=ccache"
WORKDIR /src

# DuckDB alone, kept only as compiler cache. It takes most of the build time and changes only when the submodule or
# the Makefile does, so an edit under src/ rebuilds in minutes.
COPY duckdb duckdb
COPY extension-ci-tools extension-ci-tools
COPY Makefile .
RUN touch /tmp/no_extensions.cmake && make release EXT_CONFIG=/tmp/no_extensions.cmake && rm -rf build

# DuckDB with quackapi linked in. An extension linked in needs no -unsigned, so every other extension that a
# container loads must still be signed.
COPY CMakeLists.txt extension_config.cmake ./
COPY third_party third_party
COPY src src
COPY test/cpp test/cpp
RUN make release && strip build/release/duckdb

# Folders for the runtime image, which has no shell to make them. 65532 is its user.
RUN install -d -o 65532 -g 65532 /out/app /out/data

# C++ runtime, CA certificates and time zones, with no shell or package manager. Runs as user 65532.
FROM gcr.io/distroless/cc-debian13:nonroot
COPY --from=build /src/build/release/duckdb /usr/local/bin/duckdb
COPY --from=build --chown=65532:65532 /out/ /
COPY docker/ /usr/share/quackapi/
# examples/orders/app.sql reads this. Loopback inside a container cannot be reached from outside it.
ENV QUACKAPI_HOST=0.0.0.0
# Makes every route faster: docs/guide/performance.md
ENV GLIBC_TUNABLES=glibc.malloc.tcache_count=65535
WORKDIR /app
VOLUME /data
EXPOSE 8000
HEALTHCHECK --interval=10s --timeout=5s --start-period=60s --start-interval=1s \
    CMD ["duckdb", "-no-agent", "-init", "/dev/null", "-bail", "-f", "/usr/share/quackapi/health.sql"]
ENTRYPOINT ["duckdb", "-no-agent", "-init", "/dev/null", "-bail", "-cmd", "LOAD quackapi"]
CMD ["/data/app.duckdb", "-f", "/app/app.sql", "-f", "/usr/share/quackapi/serve.sql"]
