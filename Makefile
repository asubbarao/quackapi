PROJ_DIR := $(dir $(abspath $(lastword $(MAKEFILE_LIST))))

# Configuration of extension
EXT_NAME=quackapi
EXT_CONFIG=${PROJ_DIR}extension_config.cmake
DUCKDB_GIT_VERSION ?= v2.0.0
OVERRIDE_GIT_DESCRIBE ?= v2.0.0

# The CI tool's staged archives for this release commit identify as an alpha.
# Build the pinned stable host rather than linking those archives into tests.
DUCKDB_PREBUILT_LIBRARY :=
DUCKDB_PREBUILT_EXTENSIONS :=
EXT_FLAGS += -DPREBUILT_BINARY= -DPREBUILT_EXTENSIONS=

# Include the Makefile from extension-ci-tools
include extension-ci-tools/makefiles/duckdb_extension.Makefile

# Companion extensions must be in the repository used by each isolated test
# database. Query.Farm repository discovery needs native httpfs on DuckDB 2.0.
ifneq ($(SKIP_TESTS),1)
test_release: native_companions_release
test_debug: native_companions_debug
test_reldebug: native_companions_reldebug
endif

INSTALL_NATIVE_COMPANIONS = ./build/$(1)/duckdb -no-agent -c \
	"SET extension_directory = '$(PROJ_DIR)build/$(1)/repository'; INSTALL httpfs; INSTALL quack; INSTALL nanoarrow FROM community;"

native_companions_release:
	$(call INSTALL_NATIVE_COMPANIONS,release)
native_companions_debug:
	$(call INSTALL_NATIVE_COMPANIONS,debug)
native_companions_reldebug:
	$(call INSTALL_NATIVE_COMPANIONS,reldebug)

.PHONY: native_companions_release native_companions_debug native_companions_reldebug

ifneq ($(TEST_RUNNER),)
TEST_RUNNER += --fail-require-skip
endif

# The Code Quality job formats with clang-format 11.0.1 and black 24 (extension-ci-tools
# _extension_code_quality.yml). Any other clang-format wraps differently, and a machine with
# none cannot run `make format-check` at all, so these run format.py with CI's exact tools.
FORMAT_WITH_CI_TOOLS = uv run --no-project --with 'clang_format==11.0.1' --with 'black==24.*' \
	--with cmake-format --with cxxheaderparser --with pcpp python3 duckdb/scripts/format.py --all

format-ci:
	$(FORMAT_WITH_CI_TOOLS) --fix --noconfirm --directories src test

format-ci-check:
	$(FORMAT_WITH_CI_TOOLS) --check --directories src test

.PHONY: format-ci format-ci-check
ifneq ($(SKIP_TESTS),1)
test_release: query_metrics_release
endif
query_metrics_release:
	./build/release/extension/quackapi/quackapi_metrics_test ./build/release/extension/quackapi/quackapi.duckdb_extension
	./build/release/extension/quackapi/quackapi_shutdown_test ./build/release/extension/quackapi/quackapi.duckdb_extension
	./build/release/extension/quackapi/quackapi_serve_threads_test ./build/release/extension/quackapi/quackapi.duckdb_extension
.PHONY: query_metrics_release

# Sanitizer builds and fuzzing (test/fuzz/README.md). They need clang. Assertions are on in
# both, and only the programs the tests run are built. jemalloc is off: the sanitizers cannot see
# into it, so DuckDB's own buffers would go unchecked and live ones would be reported as leaks.
SANITIZER_FLAGS = $(GENERATOR) $(BUILD_FLAGS) -DCMAKE_BUILD_TYPE=RelWithDebInfo -DFORCE_ASSERT=1 -DENABLE_JEMALLOC=OFF \
	-DCMAKE_C_COMPILER=$(or $(CLANG),clang) -DCMAKE_CXX_COMPILER=$(or $(CLANGXX),clang++) \
	-DCMAKE_C_FLAGS_RELWITHDEBINFO="-O1 -g1" -DCMAKE_CXX_FLAGS_RELWITHDEBINFO="-O1 -g1"

address_sanitizer:
	cmake $(SANITIZER_FLAGS) -DCMAKE_C_FLAGS=-fsanitize=address -DQUACKAPI_FUZZ=ON -S $(DUCKDB_SRCDIR) -B build/address
	cmake --build build/address --target shell unittest quackapi_http_fuzzer

thread_sanitizer:
	cmake $(SANITIZER_FLAGS) -DCMAKE_C_FLAGS=-fsanitize=thread -DENABLE_THREAD_SANITIZER=1 -S $(DUCKDB_SRCDIR) -B build/thread
	cmake --build build/thread --target shell unittest

# FUZZ_SECONDS=0 only replays the corpus. New inputs go to build/fuzz/corpus, a failing one to build/fuzz.
FUZZ_SECONDS ?= 60
FUZZ_JOBS ?= $(shell nproc)
fuzz:
	bash test/fuzz/run.sh $(FUZZ_SECONDS) $(FUZZ_JOBS)

.PHONY: address_sanitizer thread_sanitizer fuzz
