cmake_minimum_required(VERSION 3.5)

# Set extension name here
set(TARGET_NAME quackapi)

set(EXTENSION_NAME ${TARGET_NAME}_extension)
set(LOADABLE_EXTENSION_NAME ${TARGET_NAME}_loadable_extension)

set(NANOARROW_SOURCES
    third_party/nanoarrow/src/nanoarrow/common/array.c
    third_party/nanoarrow/src/nanoarrow/common/array_stream.c
    third_party/nanoarrow/src/nanoarrow/common/schema.c
    third_party/nanoarrow/src/nanoarrow/common/utils.c
    third_party/nanoarrow/src/nanoarrow/ipc/codecs.c
    third_party/nanoarrow/src/nanoarrow/ipc/decoder.c
    third_party/nanoarrow/src/nanoarrow/ipc/encoder.c
    third_party/nanoarrow/src/nanoarrow/ipc/reader.c
    third_party/nanoarrow/thirdparty/flatcc/src/runtime/builder.c
    third_party/nanoarrow/thirdparty/flatcc/src/runtime/emitter.c
    third_party/nanoarrow/thirdparty/flatcc/src/runtime/refmap.c
    third_party/nanoarrow/thirdparty/flatcc/src/runtime/verifier.c)

project(${TARGET_NAME})

# Match DuckDB 2.0's C++17 baseline for its native query and async APIs.
set(CMAKE_CXX_STANDARD
    "17"
    CACHE STRING "C++ standard to enforce")
set(CMAKE_CXX_STANDARD_REQUIRED ON)

include_directories(src/include)

set(EXTENSION_SOURCES
    src/quackapi_extension.cpp
    src/quackapi_answer.cpp
    src/quackapi_registry.cpp
    src/quackapi_admin.cpp
    src/quackapi_admin_page.cpp
    src/quackapi_saved.cpp
    src/quackapi_server.cpp
    src/quackapi_connection_pool.cpp
    src/quackapi_validation.cpp
    src/quackapi_batteries.cpp
    src/quackapi_direct_select.cpp
    src/quackapi_group.cpp
    src/quackapi_handler_cache.cpp
    src/quackapi_handler_statuses.cpp
    src/quackapi_ddl.cpp
    src/quackapi_edge.cpp
    src/quackapi_returns.cpp
    src/quackapi_api_keys.cpp
    src/quackapi_dependencies.cpp
    src/quackapi_auth.cpp
    src/quackapi_jwt.cpp
    src/quackapi_login.cpp
    src/quackapi_oauth.cpp
    src/quackapi_tenant.cpp
    src/quackapi_untyped_parameters.cpp
    src/quackapi_clause.cpp
    src/quackapi_hook.cpp
    src/quackapi_fetch_threads.cpp
    src/quackapi_http_fetch.cpp
    src/quackapi_http_retry.cpp
    src/quackapi_http_stream.cpp
    src/quackapi_public_address.cpp
    src/quackapi_limits.cpp
    src/quackapi_live.cpp
    src/quackapi_live_functions.cpp
    src/quackapi_memory.cpp
    src/quackapi_metrics.cpp
    src/quackapi_telemetry_functions.cpp
    src/quackapi_middleware.cpp
    src/quackapi_table_api.cpp
    src/quackapi_table_routes.cpp
    src/quackapi_table_shape.cpp
    src/quackapi_telemetry.cpp
    src/quackapi_trace.cpp
    src/quackapi_type_issue.cpp
    src/quackapi_openapi.cpp
    src/quackapi_openapi_client.cpp
    src/quackapi_param.cpp
    src/quackapi_password.cpp
    src/quackapi_script.cpp
    src/quackapi_secret.cpp
    src/quackapi_graphql.cpp
    src/quackapi_error_handler.cpp
    src/quackapi_json.cpp
    src/quackapi_graphql_execute.cpp
    src/quackapi_graphql_http.cpp
    src/quackapi_graphql_introspection.cpp
    src/quackapi_graphql_language.cpp
    src/quackapi_graphql_operation.cpp
    src/quackapi_graphql_schema.cpp
    src/quackapi_mcp.cpp
    src/quackapi_mount.cpp
    src/quackapi_queue.cpp
    src/quackapi_lane.cpp
    src/quackapi_queue_runs.cpp
    src/quackapi_selfdispatch.cpp
    src/quackapi_function_docs.cpp
    src/quackapi_recording.cpp
    src/quackapi_reload.cpp
    src/quackapi_replay.cpp
    src/quackapi_route_call.cpp
    src/quackapi_jobs.cpp
    src/quackapi_idempotency.cpp
    src/quackapi_webhook.cpp
    src/quackapi_policy.cpp
    src/quackapi_problem.cpp
    src/quackapi_postgres_call.cpp
    src/quackapi_paginate.cpp
    src/quackapi_shell_exit.cpp
    src/quackapi_stack.cpp
    src/quackapi_staging.cpp
    src/quackapi_static.cpp
    src/quackapi_stream.cpp
    src/quackapi_from_x.cpp
    src/quackapi_upload.cpp
    src/quackapi_process.cpp
    src/quackapi_run.cpp
    src/quackapi_util.cpp
    src/quackapi_write_conflict.cpp
    src/quackapi_response_cache.cpp
    src/quackapi_row_stream.cpp
    src/quackapi_row_writer.cpp
    src/quackapi_arrow.cpp
    src/quackapi_body_format.cpp
    src/quackapi_arrow_codecs.cpp
    ${NANOARROW_SOURCES}
    third_party/p256-m/p256-m.c)

build_static_extension(${TARGET_NAME} ${EXTENSION_SOURCES})
build_loadable_extension(${TARGET_NAME} " " ${EXTENSION_SOURCES})

# The HTTP *server* uses the VENDORED copy in third_party/httplib (patched — the
# header of that file lists quackapi's changes). BEFORE: duckdb's global
# include_directories already list duckdb/third_party/httplib; prepend ours so
# #include "httplib.hpp" resolves the patched vendored header. Outbound HTTP
# uses DuckDB's HTTPUtil (core) and is upgraded at runtime by LOAD curl_httpfs /
# LOAD httpfs — quackapi does NOT link libcurl.
target_include_directories(
  ${EXTENSION_NAME} BEFORE
  PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/third_party/httplib)
target_include_directories(
  ${LOADABLE_EXTENSION_NAME} BEFORE
  PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/third_party/httplib)

target_include_directories(
  ${EXTENSION_NAME}
  PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/third_party/nanoarrow/src
    ${CMAKE_CURRENT_SOURCE_DIR}/third_party/nanoarrow/thirdparty/flatcc/include)
target_include_directories(
  ${LOADABLE_EXTENSION_NAME}
  PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/third_party/nanoarrow/src
    ${CMAKE_CURRENT_SOURCE_DIR}/third_party/nanoarrow/thirdparty/flatcc/include)

target_compile_definitions(${EXTENSION_NAME}
                           PRIVATE NANOARROW_NAMESPACE=QuackapiNanoarrow)
target_compile_definitions(${LOADABLE_EXTENSION_NAME}
                           PRIVATE NANOARROW_NAMESPACE=QuackapiNanoarrow)

# nanoarrow's bundled flatcc pendian.h maps bswap32/64 to TinyCC's
# tcc_bswap32/64 under GCC, which nothing defines; libduckdb.so then fails to
# link on Linux. Its #ifndef guards take these compiler builtins instead.
set_source_files_properties(
  ${NANOARROW_SOURCES}
  PROPERTIES
    COMPILE_DEFINITIONS
    "bswap32=__builtin_bswap32;bswap64=__builtin_bswap64;QUACKAPI_ARROW_CODECS")

# The vendored httplib default backlog is 5. That drops loopback connections
# when the outbound pool fans out to its 32-client cap before the server can
# accept them. Use the platform's full listen backlog for both extension forms.
target_compile_definitions(${EXTENSION_NAME}
                           PRIVATE CPPHTTPLIB_LISTEN_BACKLOG=SOMAXCONN)
target_compile_definitions(${LOADABLE_EXTENSION_NAME}
                           PRIVATE CPPHTTPLIB_LISTEN_BACKLOG=SOMAXCONN)

# ES256 signature checks: DuckDB's bundled mbedtls has no elliptic curves, so
# the P-256 verifier of the same mbedtls release is vendored (see its
# VENDORED.md).
target_include_directories(
  ${EXTENSION_NAME} PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/third_party/p256-m)
target_include_directories(
  ${LOADABLE_EXTENSION_NAME}
  PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/third_party/p256-m)

# Auth crypto uses DuckDB's bundled mbedtls (third_party/mbedtls), the SAME
# static library httpfs and parquet link as `duckdb_mbedtls`.
#
# Citations (verified in this tree / upstream):
# duckdb/third_party/mbedtls/CMakeLists.txt → add_library(duckdb_mbedtls STATIC
# … sha256.cpp md.cpp base64.cpp …) duckdb/extension/parquet/CMakeLists.txt →
# target_link_libraries(parquet_loadable_extension duckdb_mbedtls …)
# duckdb-httpfs CMakeLists.txt (GIT_URL in
# duckdb/.github/config/extensions/httpfs.cmake) →
# target_link_libraries(httpfs_loadable_extension duckdb_mbedtls …) →
# target_link_libraries(httpfs_extension duckdb_mbedtls …) duckdb/CMakeLists.txt
# → include_directories(third_party/mbedtls/include) → add_third_party(mbedtls)
#
# Headers: mbedtls/sha256.h, mbedtls/md.h, mbedtls/base64.h,
# mbedtls/constant_time.h
target_include_directories(
  ${EXTENSION_NAME}
  PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/duckdb/third_party/mbedtls/include)
target_include_directories(
  ${LOADABLE_EXTENSION_NAME}
  PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/duckdb/third_party/mbedtls/include)

# Link the bundled target into BOTH the static and loadable extension objects,
# matching httpfs (links both) rather than only the loadable (parquet).
target_link_libraries(${EXTENSION_NAME} duckdb_mbedtls)
target_link_libraries(${LOADABLE_EXTENSION_NAME} duckdb_mbedtls)

# Response compression: DuckDB-bundled zstd + miniz (gzip). NO new dependencies.
# Request bodies are read with the bundled yyjson, like DuckDB's json extension.
# Citations (verified in this tree / upstream):
# duckdb/third_party/zstd/CMakeLists.txt → add_library(duckdb_zstd STATIC …)
# duckdb/third_party/miniz/CMakeLists.txt → add_library(duckdb_miniz STATIC …)
# duckdb/CMakeLists.txt → include_directories(third_party/zstd/include) →
# include_directories(third_party/miniz) → add_third_party(zstd) /
# add_third_party(miniz) parquet column_reader.cpp uses duckdb_zstd::ZSTD_* and
# MiniZStream (gzip)
target_include_directories(
  ${EXTENSION_NAME}
  PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/duckdb/third_party/zstd/include
          ${CMAKE_CURRENT_SOURCE_DIR}/duckdb/third_party/miniz
          ${CMAKE_CURRENT_SOURCE_DIR}/duckdb/third_party/yyjson/include)
target_include_directories(
  ${LOADABLE_EXTENSION_NAME}
  PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/duckdb/third_party/zstd/include
          ${CMAKE_CURRENT_SOURCE_DIR}/duckdb/third_party/miniz
          ${CMAKE_CURRENT_SOURCE_DIR}/duckdb/third_party/yyjson/include)
target_link_libraries(${EXTENSION_NAME} duckdb_zstd duckdb_miniz duckdb_yyjson)
target_link_libraries(${LOADABLE_EXTENSION_NAME} duckdb_zstd duckdb_miniz
                      duckdb_yyjson)

install(
  TARGETS ${EXTENSION_NAME}
  EXPORT "${DUCKDB_EXPORT_SET}"
  LIBRARY DESTINATION "${INSTALL_LIB_DIR}"
  ARCHIVE DESTINATION "${INSTALL_LIB_DIR}")
add_executable(quackapi_metrics_test test/cpp/quackapi_metrics_test.cpp)
target_link_libraries(quackapi_metrics_test duckdb)
if(WIN32)
  add_custom_command(
    TARGET quackapi_metrics_test
    POST_BUILD
    COMMAND ${CMAKE_COMMAND} -E copy_if_different $<TARGET_FILE:duckdb>
            $<TARGET_FILE_DIR:quackapi_metrics_test>)
endif()
add_executable(quackapi_shutdown_test test/cpp/quackapi_shutdown_test.cpp)
target_link_libraries(quackapi_shutdown_test duckdb)
if(WIN32)
  add_custom_command(
    TARGET quackapi_shutdown_test
    POST_BUILD
    COMMAND ${CMAKE_COMMAND} -E copy_if_different $<TARGET_FILE:duckdb>
            $<TARGET_FILE_DIR:quackapi_shutdown_test>)
endif()
add_executable(quackapi_serve_threads_test
               test/cpp/quackapi_serve_threads_test.cpp)
target_link_libraries(quackapi_serve_threads_test duckdb)
if(WIN32)
  add_custom_command(
    TARGET quackapi_serve_threads_test
    POST_BUILD
    COMMAND ${CMAKE_COMMAND} -E copy_if_different $<TARGET_FILE:duckdb>
            $<TARGET_FILE_DIR:quackapi_serve_threads_test>)
endif()

# Fuzzing (test/fuzz/README.md). Needs clang: libFuzzer's coverage counters go
# into quackapi's own code only, so the fuzzer is guided by our request handling
# and not by DuckDB's planner.
option(QUACKAPI_FUZZ "Build the HTTP request fuzzer." OFF)
if(QUACKAPI_FUZZ)
  target_compile_options(${EXTENSION_NAME} PRIVATE -fsanitize=fuzzer-no-link)
  add_executable(quackapi_http_fuzzer test/fuzz/quackapi_http_fuzzer.cpp)
  target_compile_options(quackapi_http_fuzzer PRIVATE -fsanitize=fuzzer-no-link)
  target_compile_definitions(
    quackapi_http_fuzzer
    PRIVATE QUACKAPI_FUZZ_DIR="${CMAKE_CURRENT_SOURCE_DIR}/test/fuzz")
  target_include_directories(
    quackapi_http_fuzzer
    PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/duckdb/third_party/yyjson/include)
  target_link_options(quackapi_http_fuzzer PRIVATE -fsanitize=fuzzer)
  target_link_libraries(quackapi_http_fuzzer duckdb duckdb_yyjson)
endif()
