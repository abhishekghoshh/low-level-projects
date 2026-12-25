# raft — C23 Raft consensus engine (secondary build; Makefile is primary).
#
# The workspace standard build is the Makefile (see docs/05). CMake is
# provided for IDE/ctest users: configure, build, and run the identical
# test binary through CTest. The test source, library sources and warning
# set are shared with the Makefile build — only the driver differs.
cmake_minimum_required(VERSION 3.24)
project(raft_c23 VERSION 0.1.0 LANGUAGES C)

set(CMAKE_C_STANDARD 23)
set(CMAKE_C_STANDARD_REQUIRED ON)
set(CMAKE_C_EXTENSIONS OFF)

if(NOT CMAKE_BUILD_TYPE)
  set(CMAKE_BUILD_TYPE Release)
endif()

add_library(raft STATIC
    src/raft_core.c
    src/raft_log.c
    src/raft_membership.c
)

target_include_directories(raft PUBLIC include)

if(CMAKE_C_COMPILER_ID MATCHES "GNU|Clang")
    target_compile_options(raft PRIVATE
        -Wall -Wextra -Wpedantic -Werror
        -Wshadow -Wconversion -Wsign-conversion
        -Wstrict-prototypes -Wnull-dereference
    )
endif()

enable_testing()
add_executable(test_raft tests/test_raft.c)
target_link_libraries(test_raft PRIVATE raft)
# NOTE: tests/test_raft.c undefines NDEBUG before including <assert.h>, so
# the suite's asserts stay live even in Release builds (where CMake would
# otherwise define NDEBUG and compile the checks away).
if(CMAKE_C_COMPILER_ID MATCHES "GNU|Clang")
    target_compile_options(test_raft PRIVATE
        -Wall -Wextra -Wpedantic -Werror
    )
endif()

# Optional sanitizers scoped to the test target only (never set globally,
# so the library and any vendored code stay unaffected). LSan rides inside
# -fsanitize=address on Linux GCC/Clang; macOS AppleClang ignores it.
option(RAFT_ENABLE_SANITIZERS "Enable ASan/LSan/UBSan for test_raft" OFF)
if(RAFT_ENABLE_SANITIZERS AND CMAKE_C_COMPILER_ID MATCHES "GNU|Clang")
    set(_raft_san_flags
        -O1
        -g
        -fno-omit-frame-pointer
        -fsanitize=address,undefined
    )
    target_compile_options(test_raft PRIVATE ${_raft_san_flags})
    target_link_options(test_raft PRIVATE ${_raft_san_flags})
endif()

set(_raft_lsan_supp "${CMAKE_CURRENT_SOURCE_DIR}/tests/lsan_raft_fuzz.supp")
set(_raft_artifact_dir "${CMAKE_BINARY_DIR}/raft_fuzz_artifacts")

set(_raft_san_env
    "ASAN_OPTIONS=detect_leaks=1:halt_on_error=1"
    "LSAN_OPTIONS=suppressions=${_raft_lsan_supp}:print_suppressions=0"
    "UBSAN_OPTIONS=print_stacktrace=1:halt_on_error=1"
)

# Ensure the artifact directory exists before any suite opens its JSON file.
add_test(NAME raft_fuzz_prepare_artifacts
    COMMAND "${CMAKE_COMMAND}" -E make_directory "${_raft_artifact_dir}"
)
set_tests_properties(raft_fuzz_prepare_artifacts PROPERTIES
    LABELS "smoke;nightly;replay"
    FIXTURES_SETUP raft_fuzz_artifacts_dir
)

# Fast PR smoke sweep (16 seeds, strict overflow budget)
add_test(NAME raft_smoke COMMAND test_raft)
set_tests_properties(raft_smoke PROPERTIES
    LABELS "smoke"
    FIXTURES_REQUIRED raft_fuzz_artifacts_dir
    ENVIRONMENT "${_raft_san_env};RAFT_FUZZ_SUITE=raft_smoke;RAFT_FUZZ_SUMMARY_JSON=${_raft_artifact_dir}/raft_smoke.json;RAFT_FUZZ_START=1000;RAFT_FUZZ_SEEDS=16;RAFT_FUZZ_STEPS=200;RAFT_FUZZ_STRICT_OVERFLOW=1"
)

# Deep nightly fuzz sweep (1024 seeds, advisory overflow budget)
add_test(NAME raft_nightly_fuzz COMMAND test_raft)
set_tests_properties(raft_nightly_fuzz PROPERTIES
    LABELS "nightly"
    TIMEOUT 1800
    FIXTURES_REQUIRED raft_fuzz_artifacts_dir
    ENVIRONMENT "${_raft_san_env};RAFT_FUZZ_SUITE=raft_nightly_fuzz;RAFT_FUZZ_SUMMARY_JSON=${_raft_artifact_dir}/raft_nightly_fuzz.json;RAFT_FUZZ_START=10000;RAFT_FUZZ_SEEDS=1024;RAFT_FUZZ_STEPS=400;RAFT_FUZZ_STRICT_OVERFLOW=0"
)

# On-demand single-seed replay (override at configure time:
#   cmake -Bbuild -DRAFT_REPLAY_SEED=1042 -DRAFT_REPLAY_STEPS=400
# then: ctest --test-dir build -R raft_replay_seed --output-on-failure)
set(RAFT_REPLAY_SEED "1000" CACHE STRING "Seed to replay via RAFT_FUZZ_START")
set(RAFT_REPLAY_STEPS "200" CACHE STRING "Step count for raft_replay_seed")

add_test(NAME raft_replay_seed COMMAND test_raft)
set_tests_properties(raft_replay_seed PROPERTIES
    LABELS "replay"
    FIXTURES_REQUIRED raft_fuzz_artifacts_dir
    ENVIRONMENT "${_raft_san_env};RAFT_FUZZ_SUITE=raft_replay_seed;RAFT_FUZZ_SUMMARY_JSON=${_raft_artifact_dir}/raft_replay_seed.json;RAFT_FUZZ_START=${RAFT_REPLAY_SEED};RAFT_FUZZ_SEEDS=1;RAFT_FUZZ_STEPS=${RAFT_REPLAY_STEPS};RAFT_FUZZ_STRICT_OVERFLOW=1"
)

# Default full-suite entry (no fuzz env overrides: smoke defaults apply).
add_test(NAME raft_protocol_tests COMMAND test_raft)
