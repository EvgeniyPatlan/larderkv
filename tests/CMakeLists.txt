include(GoogleTest)

# Header-only until support/*.cc files appear (Task 18), then a static library.
file(GLOB SUPPORT_SOURCES CONFIGURE_DEPENDS ${CMAKE_CURRENT_SOURCE_DIR}/support/*.cc)
if(SUPPORT_SOURCES)
  add_library(test_support STATIC ${SUPPORT_SOURCES})
  target_include_directories(test_support PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})
  target_link_libraries(test_support PUBLIC larderkv_core GTest::gtest)
  larderkv_defaults(test_support)
  # TestServer passes these to every child server's TSAN_OPTIONS (R17); public so tests can check it.
  target_compile_definitions(test_support PUBLIC
    LARDERKV_TSAN_SUPPRESSIONS="${CMAKE_CURRENT_SOURCE_DIR}/sanitizers/tsan.supp")
else()
  add_library(test_support INTERFACE)
  target_include_directories(test_support INTERFACE ${CMAKE_CURRENT_SOURCE_DIR})
  target_link_libraries(test_support INTERFACE larderkv_core GTest::gtest)
endif()

file(GLOB UNIT_SOURCES CONFIGURE_DEPENDS ${CMAKE_CURRENT_SOURCE_DIR}/unit/*.cc)
add_executable(unit_tests ${UNIT_SOURCES})
target_link_libraries(unit_tests PRIVATE test_support tidesdb larderkv_lua GTest::gtest rapidcheck rapidcheck_gtest)
larderkv_defaults(unit_tests)
gtest_discover_tests(unit_tests DISCOVERY_MODE PRE_TEST PROPERTIES TIMEOUT 60)
# The whole suite again with the slotless key layout (unit_main.cc); cluster and migration tests skip there.
gtest_discover_tests(unit_tests DISCOVERY_MODE PRE_TEST TEST_PREFIX "slotless."
                     PROPERTIES TIMEOUT 60 ENVIRONMENT "LARDERKV_TEST_KEY_LAYOUT=slotless")

file(GLOB CONTRACT_SOURCES CONFIGURE_DEPENDS ${CMAKE_CURRENT_SOURCE_DIR}/contract/*.cc)
if(CONTRACT_SOURCES)
  add_executable(contract_tests ${CONTRACT_SOURCES})
  # tidesdb directly: some contract tests set up on-disk state an older LarderKV would have left
  target_link_libraries(contract_tests PRIVATE test_support tidesdb GTest::gtest_main)
  larderkv_defaults(contract_tests)
  if(LARDERKV_COMPRESSION)
    target_compile_definitions(contract_tests PRIVATE LARDERKV_TEST_COMPRESSION)
  endif()
  gtest_discover_tests(contract_tests DISCOVERY_MODE PRE_TEST)
endif()

# TidesDB's own planner and compaction tests, run against the patched sources (cmake/patches): they fail if
# a patch stops applying or a TidesDB bump changes the behaviour it fixes.
foreach(suite planner exec)
  add_executable(tidesdb_${suite}_tests ${tidesdb_SOURCE_DIR}/test/compaction_${suite}__tests.c)
  target_include_directories(tidesdb_${suite}_tests PRIVATE ${tidesdb_SOURCE_DIR}/src)
  target_compile_definitions(tidesdb_${suite}_tests PRIVATE _GNU_SOURCE)  # fallocate, as TidesDB builds it
  target_link_libraries(tidesdb_${suite}_tests PRIVATE tidesdb)
endforeach()
# TidesDB's block cache and merge iterator suites, holding the cases of cmake/patches/tidesdb-cache-* and
# tidesdb-compaction-merge-level-runs.patch, the random read suite tidesdb-random-read-hint.patch adds,
# the range covering suite tidesdb-range-covering-index.patch adds, the partition suite
# tidesdb-compaction-partition-cursor.patch adds, the single-pass leaf suite
# tidesdb-btree-single-pass-leaves.patch adds, the leaf arena suite tidesdb-btree-builder-arena.patch
# adds, the syscall suite tidesdb-io-trim-syscalls.patch adds, the start level suite
# tidesdb-compression-start-level.patch adds, the WAL flusher suite tidesdb-wal-flusher-wake.patch adds,
# the commit gate suite tidesdb-commit-gate.patch adds, the flush wait suite
# tidesdb-flush-wait-called-generations.patch adds, the lazy level cursor suite
# tidesdb-lazy-level-cursors.patch adds, the memtable bloom suite tidesdb-memtable-bloom.patch adds,
# the exact node arena suite tidesdb-node-arena-exact.patch adds, the queued memtable byte budget suite
# tidesdb-l0-queue-byte-budget.patch adds, the cache bypass suite tidesdb-iter-no-cache-fill.patch adds, and the upstream sstable suite that guards the builder it changes. the upstream btree suite is not built: it calls btree_node_deserialize_direct, which TidesDB
# compiles only with TDB_TEST_INTERNALS, defined when TIDESDB_BUILD_TESTS is on (Dependencies.cmake turns
# it off)
foreach(suite cache merge_iter random_read range_covering compaction_partition btree_single_pass btree_arena io_trim compression_start_level wal_flusher commit_gate flush_wait sstable lazy_level_cursors memtable_bloom btree_node_arena l0_queue_bytes iter_no_cache_fill crash_recovery)
  add_executable(tidesdb_${suite}_tests ${tidesdb_SOURCE_DIR}/test/${suite}__tests.c)
  target_include_directories(tidesdb_${suite}_tests PRIVATE ${tidesdb_SOURCE_DIR}/src)
  # the btree internals include xxhash.h, which TidesDB keeps under external/
  target_include_directories(tidesdb_${suite}_tests SYSTEM PRIVATE ${tidesdb_SOURCE_DIR}/external)
  target_compile_definitions(tidesdb_${suite}_tests PRIVATE _GNU_SOURCE)
  target_link_libraries(tidesdb_${suite}_tests PRIVATE tidesdb)
endforeach()
# the arena suite counts allocations by overriding malloc, which a sanitizer's allocator cannot share
if(NOT LARDERKV_SANITIZE)
  target_compile_definitions(tidesdb_btree_arena_tests PRIVATE ARENA_COUNT_ALLOCS)
  # the exact node arena suite counts a node decode's allocations the same way
  target_compile_definitions(tidesdb_btree_node_arena_tests PRIVATE NODE_ARENA_COUNT_ALLOCS)
endif()
# the syscall suite observes ftruncate and pthread_sigmask by overriding them, which a sanitizer's runtime
# owns, so the overrides are built only without one
if(NOT LARDERKV_SANITIZE)
  target_compile_definitions(tidesdb_io_trim_tests PRIVATE IO_TRIM_INTERPOSE)
endif()
# the WAL flusher suite counts flush-thread signals and synced bytes by overriding pthread_cond_signal,
# pwrite and fdatasync, which a sanitizer's runtime owns, so the overrides are built only without one
if(NOT LARDERKV_SANITIZE)
  target_compile_definitions(tidesdb_wal_flusher_tests PRIVATE WAL_FLUSHER_INTERPOSE)
endif()
add_test(NAME TidesDbPlanner COMMAND tidesdb_planner_tests)
add_test(NAME TidesDbCache COMMAND tidesdb_cache_tests)
add_test(NAME TidesDbMergeIter COMMAND tidesdb_merge_iter_tests)
# the random read suite writes its scratch files, whose page cache residency it checks, under the working
# directory
add_test(NAME TidesDbRandomRead COMMAND tidesdb_random_read_tests WORKING_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR})
# the range covering suite writes its scratch database under the working directory
add_test(NAME TidesDbRangeCovering COMMAND tidesdb_range_covering_tests WORKING_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR})
# the exec suite writes its scratch database under the working directory
add_test(NAME TidesDbCompactionExec COMMAND tidesdb_exec_tests WORKING_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR})
# the partition suite runs the exec suite's helpers, so the two share one scratch database and must not overlap
add_test(NAME TidesDbCompactionPartition COMMAND tidesdb_compaction_partition_tests WORKING_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR})
set_tests_properties(TidesDbCompactionExec TidesDbCompactionPartition PROPERTIES RESOURCE_LOCK compaction_scratch_db)
# the single-pass leaf suite writes its scratch klogs under the working directory
add_test(NAME TidesDbBtreeSinglePass COMMAND tidesdb_btree_single_pass_tests WORKING_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR})
# the arena suite writes its scratch klogs under the working directory
add_test(NAME TidesDbBtreeArena COMMAND tidesdb_btree_arena_tests WORKING_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR})
# the exact node arena suite writes its scratch klogs under the working directory
add_test(NAME TidesDbBtreeNodeArena COMMAND tidesdb_btree_node_arena_tests WORKING_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR})
# the syscall suite writes its scratch database under the working directory
add_test(NAME TidesDbIoTrim COMMAND tidesdb_io_trim_tests WORKING_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR})
# the start level suite writes its scratch database under the working directory
add_test(NAME TidesDbCompressionStartLevel COMMAND tidesdb_compression_start_level_tests WORKING_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR})
# the WAL flusher suite writes its scratch log and database under the working directory
add_test(NAME TidesDbWalFlusher COMMAND tidesdb_wal_flusher_tests WORKING_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR})
# the commit gate suite writes its scratch database under the working directory
add_test(NAME TidesDbCommitGate COMMAND tidesdb_commit_gate_tests WORKING_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR})
# the flush wait suite writes its scratch database under the working directory
add_test(NAME TidesDbFlushWait COMMAND tidesdb_flush_wait_tests WORKING_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR})
# the upstream sstable suite writes its scratch files under the working directory
add_test(NAME TidesDbSstable COMMAND tidesdb_sstable_tests WORKING_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR})
# the lazy level cursor suite writes its scratch database under the working directory
add_test(NAME TidesDbLazyLevelCursors COMMAND tidesdb_lazy_level_cursors_tests WORKING_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR})
# the memtable bloom suite writes its scratch database under its own directory, which its recovery
# case's child process reopens
file(MAKE_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR}/memtable_bloom_scratch)
add_test(NAME TidesDbMemtableBloom COMMAND tidesdb_memtable_bloom_tests WORKING_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR}/memtable_bloom_scratch)
# the queued memtable byte budget suite writes its scratch database under its own directory, which its
# recovery case's child process reopens
file(MAKE_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR}/l0_queue_bytes_scratch)
add_test(NAME TidesDbL0QueueBytes COMMAND tidesdb_l0_queue_bytes_tests WORKING_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR}/l0_queue_bytes_scratch)
# the crash recovery suite starts children that die without closing a database under the working directory.
# its torn-write rounds need TidesDB's fault injection, which is off here; tidesdb-range-delete-clock.patch
# adds the ones that run without it
file(MAKE_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR}/crash_recovery_scratch)
add_test(NAME TidesDbCrashRecovery COMMAND tidesdb_crash_recovery_tests WORKING_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR}/crash_recovery_scratch)
# it took 116 s in Release beside load and 278 s under ASan+UBSan, and CI runners are up to 3.5x slower
set(crash_recovery_timeout 600)
if(LARDERKV_SANITIZE)
  set(crash_recovery_timeout 1500)
endif()
set_tests_properties(TidesDbCrashRecovery PROPERTIES TIMEOUT ${crash_recovery_timeout})
# the cache bypass suite writes its scratch database under the working directory
add_test(NAME TidesDbIterNoCacheFill COMMAND tidesdb_iter_no_cache_fill_tests WORKING_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR})

file(GLOB INTEGRATION_SOURCES CONFIGURE_DEPENDS ${CMAKE_CURRENT_SOURCE_DIR}/integration/*.cc)
if(INTEGRATION_SOURCES AND TARGET larderkv-server)
  add_executable(integration_tests ${INTEGRATION_SOURCES})
  target_link_libraries(integration_tests PRIVATE test_support GTest::gtest_main)
  target_compile_definitions(integration_tests PRIVATE LARDERKV_SERVER_BIN="$<TARGET_FILE:larderkv-server>")
  target_compile_definitions(integration_tests PRIVATE LARDERKV_EXPECTED_ALLOCATOR="${LARDERKV_ALLOCATOR_NAME}")
  add_dependencies(integration_tests larderkv-server)
  larderkv_defaults(integration_tests)
  # Throughput-bound tests whose work cannot shrink without losing what they check, slow under a
  # sanitizer (Debug, clang, everything instrumented). Seconds measured with taskset -c 0-3 (two SMT
  # pairs, like the 4-vCPU CI runner), sanitized, beside three other heavy tests; the CI runners are
  # about 1.7x slower again over the whole suite and up to 3.5x for one test:
  #   CollectionConcurrencyIT.ConcurrentCreatesCrossALeaseBoundary  39 s TSan (72000 HSETs: > one oid lease)
  #   CompactionIT.FlushDbPhysicallyReclaimsThatDbsKeys             40 s TSan, 37 s of it the 60000-key fill
  #   ScriptingIT.KillDuringEvalIsAllOrNothing                      41 s TSan (11 server starts, 6 scripts)
  #   ListZsetIT.LargeListAcrossManyFlushes                         22 s TSan in the full suite; 58 s in CI
  # In CI run 39108774940 the first two timed out at 60 s under ASan and TSan, the third under ASan (34 s
  # under TSan), and the last passed both with 2 s to spare.
  # CompactionIT.FlushedDbStaysEmptyThroughSplitMerges was added later and not measured this way.
  # KeysOffloadIT.* (issue #2) load 2M keys, about 14 s of each test's 20 s unsanitized.
  set(SLOW_INTEGRATION_TESTS
      CollectionConcurrencyIT.ConcurrentCreatesCrossALeaseBoundary
      CompactionIT.FlushDbPhysicallyReclaimsThatDbsKeys
      CompactionIT.FlushedDbStaysEmptyThroughSplitMerges
      ScriptingIT.KillDuringEvalIsAllOrNothing
      ListZsetIT.LargeListAcrossManyFlushes
      KeysOffloadIT.KeysDoesNotBlockSameWorker
      KeysOffloadIT.ExecDuringKeysDoesNotFreeze
      KeysOffloadIT.FlushAllDuringKeysDoesNotFreeze
      KeysOffloadIT.DbSizeAnswersFastDuringRecount
      KeysOffloadIT.DbSizeDoesNotBlockSameWorker
      KeyspaceCancelIT.FullSyncCancelsRunningKeys
      KeyspaceCancelIT.DisconnectCancelsKeysScan)
  # KeyspaceCancelIT.* (issue #2) load 2M-4M keys; the SIGTERM one writes 4 GB and took 103 s unsanitized
  set(VERY_SLOW_INTEGRATION_TESTS KeyspaceCancelIT.SigtermDuringRecountExitsFast)
  list(JOIN SLOW_INTEGRATION_TESTS ":" slow_filter)
  list(JOIN VERY_SLOW_INTEGRATION_TESTS ":" very_slow_filter)
  set(slow_timeout 120)
  set(very_slow_timeout 600)
  if(LARDERKV_SANITIZE)
    set(slow_timeout 300)
    set(very_slow_timeout 1500)
  endif()
  gtest_discover_tests(integration_tests DISCOVERY_MODE PRE_TEST TEST_FILTER "-${slow_filter}:${very_slow_filter}"
                       PROPERTIES TIMEOUT 60)
  gtest_discover_tests(integration_tests DISCOVERY_MODE PRE_TEST TEST_FILTER "${slow_filter}"
                       PROPERTIES TIMEOUT ${slow_timeout})
  gtest_discover_tests(integration_tests DISCOVERY_MODE PRE_TEST TEST_FILTER "${very_slow_filter}"
                       PROPERTIES TIMEOUT ${very_slow_timeout})
endif()

if(LARDERKV_FUZZ)
  add_executable(resp_parser_fuzz ${CMAKE_CURRENT_SOURCE_DIR}/fuzz/resp_parser_fuzz.cc)
  target_compile_options(resp_parser_fuzz PRIVATE -fsanitize=fuzzer)
  target_link_options(resp_parser_fuzz PRIVATE -fsanitize=fuzzer)
  target_link_libraries(resp_parser_fuzz PRIVATE larderkv_core)
  larderkv_defaults(resp_parser_fuzz)

  add_executable(replog_codec_fuzz ${CMAKE_CURRENT_SOURCE_DIR}/fuzz/replog_codec_fuzz.cc)
  target_compile_options(replog_codec_fuzz PRIVATE -fsanitize=fuzzer)
  target_link_options(replog_codec_fuzz PRIVATE -fsanitize=fuzzer)
  target_link_libraries(replog_codec_fuzz PRIVATE larderkv_core)
  larderkv_defaults(replog_codec_fuzz)
endif()

add_test(NAME engine_boundary
  COMMAND ${PROJECT_SOURCE_DIR}/scripts/check_engine_boundary.sh
  WORKING_DIRECTORY ${PROJECT_SOURCE_DIR})

find_package(Python3 3.10 COMPONENTS Interpreter)
if(Python3_FOUND)
  add_test(NAME bench_report
    COMMAND ${Python3_EXECUTABLE} -m unittest bench/compare/test_report.py
    WORKING_DIRECTORY ${PROJECT_SOURCE_DIR})
  add_test(NAME bench_uc_ackwriter
    COMMAND ${Python3_EXECUTABLE} -m unittest bench/compare/test_uc_ackwriter.py
    WORKING_DIRECTORY ${PROJECT_SOURCE_DIR})
  add_test(NAME bench_uc_loader
    COMMAND ${Python3_EXECUTABLE} -m unittest bench/compare/test_uc_loader.py bench/compare/test_uc_lsm.py
    WORKING_DIRECTORY ${PROJECT_SOURCE_DIR})
  add_test(NAME bench_uc_verdict
    COMMAND ${Python3_EXECUTABLE} -m unittest bench/compare/test_uc_verdict.py
    WORKING_DIRECTORY ${PROJECT_SOURCE_DIR})
  add_test(NAME bench_f1_matrix
    COMMAND ${Python3_EXECUTABLE} -m unittest bench/compare/test_f1_matrix.py
    WORKING_DIRECTORY ${PROJECT_SOURCE_DIR})
  add_test(NAME bench_uc_report
    COMMAND ${Python3_EXECUTABLE} -m unittest bench/compare/test_uc_report.py bench/compare/test_uc_report_fix.py bench/compare/test_uc_report_final.py
    WORKING_DIRECTORY ${PROJECT_SOURCE_DIR})
  add_test(NAME bench_report_cases
    COMMAND ${Python3_EXECUTABLE} -m unittest bench/compare/test_report_cases.py
    WORKING_DIRECTORY ${PROJECT_SOURCE_DIR})
endif()

add_test(NAME bench_workloads
  COMMAND bash bench/compare/test_workloads.sh
  WORKING_DIRECTORY ${PROJECT_SOURCE_DIR})

add_test(NAME bench_uc_cases
  COMMAND bash bench/compare/test_uc_cases.sh
  WORKING_DIRECTORY ${PROJECT_SOURCE_DIR})

add_test(NAME bench_uc_run
  COMMAND bash bench/compare/test_uc_run.sh
  WORKING_DIRECTORY ${PROJECT_SOURCE_DIR})

add_test(NAME bench_uc_cases_run
  COMMAND bash bench/compare/test_uc_cases_run.sh
  WORKING_DIRECTORY ${PROJECT_SOURCE_DIR})

add_test(NAME bench_workloads_cases
  COMMAND bash bench/compare/test_workloads_cases.sh
  WORKING_DIRECTORY ${PROJECT_SOURCE_DIR})

add_test(NAME bench_cases
  COMMAND bash bench/compare/test_cases.sh
  WORKING_DIRECTORY ${PROJECT_SOURCE_DIR})

option(LARDERKV_COMPAT "Run the Go compatibility suites (needs Go >= 1.22; first run downloads modules)" OFF)
find_program(GO_EXECUTABLE go)
if(LARDERKV_COMPAT AND NOT GO_EXECUTABLE)
  message(WARNING "LARDERKV_COMPAT is ON but no Go toolchain was found; compat_kvrocks is not registered")
elseif(LARDERKV_COMPAT AND TARGET larderkv-server)
  add_test(NAME compat_kvrocks COMMAND ${PROJECT_SOURCE_DIR}/scripts/compat.sh $<TARGET_FILE:larderkv-server>)
  set_tests_properties(compat_kvrocks PROPERTIES TIMEOUT 1800 LABELS compat)
endif()

file(GLOB STRESS_SOURCES CONFIGURE_DEPENDS ${CMAKE_CURRENT_SOURCE_DIR}/stress/*.cc)
if(STRESS_SOURCES)
  add_executable(stress_tests ${STRESS_SOURCES})
  target_link_libraries(stress_tests PRIVATE test_support GTest::gtest_main)
  larderkv_defaults(stress_tests)
  gtest_discover_tests(stress_tests DISCOVERY_MODE PRE_TEST PROPERTIES TIMEOUT 120 LABELS stress)
endif()

# kill -9 durability rounds restart the server many times: own executable, label and timeout. The crash
# and multinode suites share one resource lock: one heavy test at a time, the rest of ctest -j alongside.
file(GLOB CRASH_SOURCES CONFIGURE_DEPENDS ${CMAKE_CURRENT_SOURCE_DIR}/crash/*.cc)
if(CRASH_SOURCES AND TARGET larderkv-server)
  add_executable(crash_tests ${CRASH_SOURCES})
  target_link_libraries(crash_tests PRIVATE test_support tidesdb GTest::gtest_main)
  target_compile_definitions(crash_tests PRIVATE LARDERKV_SERVER_BIN="$<TARGET_FILE:larderkv-server>")
  add_dependencies(crash_tests larderkv-server)
  larderkv_defaults(crash_tests)
  gtest_discover_tests(crash_tests DISCOVERY_MODE PRE_TEST PROPERTIES TIMEOUT 300 LABELS crash RESOURCE_LOCK heavy_servers)
endif()

# L5 replication (M6a exit criterion): several servers per test, kill -9 loops and failovers
file(GLOB MULTINODE_SOURCES CONFIGURE_DEPENDS ${CMAKE_CURRENT_SOURCE_DIR}/multinode/*.cc)
if(MULTINODE_SOURCES AND TARGET larderkv-server)
  add_executable(multinode_tests ${MULTINODE_SOURCES})
  target_link_libraries(multinode_tests PRIVATE test_support GTest::gtest_main)
  target_compile_definitions(multinode_tests PRIVATE LARDERKV_SERVER_BIN="$<TARGET_FILE:larderkv-server>")
  add_dependencies(multinode_tests larderkv-server)
  larderkv_defaults(multinode_tests)
  gtest_discover_tests(multinode_tests DISCOVERY_MODE PRE_TEST PROPERTIES TIMEOUT 900 LABELS multinode RESOURCE_LOCK heavy_servers)
endif()
