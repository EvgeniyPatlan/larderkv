include(FetchContent)
find_package(Threads REQUIRED)

# --- TidesDB (pinned: v10.2.2) ---
set(TIDESDB_BUILD_TESTS OFF CACHE BOOL "" FORCE)
set(TIDESDB_WARN_STRICT OFF CACHE BOOL "" FORCE)
set(TIDESDB_WITH_SNAPPY OFF CACHE BOOL "" FORCE)
set(TIDESDB_WITH_LZ4 ${LARDERKV_COMPRESSION} CACHE BOOL "" FORCE)
set(TIDESDB_WITH_ZSTD ${LARDERKV_COMPRESSION} CACHE BOOL "" FORCE)
# Applied in order by cmake/apply-patch-chain.sh, which skips what a re-run finds applied already, so a
# tree that holds only the first few patches gets the rest.
#  1. When the largest level is full, a level is added by moving the largest level's files down instead
#     of rewriting the whole family into it (6.8 GB of writes for a 60M-key strings family). The planner
#     loop this chain fixed first (only the largest level over capacity, a merge into a smaller level,
#     forever) is fixed upstream since v10.2.0 (f9c5b6d), so that patch is gone.
#  2. The block cache turns eviction tombstones back into empty buckets, and rebuilds a shard's table once
#     they pass a quarter of it. Without that, after enough churn a miss probes the whole table.
#  3. A compaction reads each input level below L1 as one merge source instead of one per file, and the
#     merge stops scanning every source for read failures after every entry.
#  4. Point reads fetch only what they ask for: every file is opened with readahead off
#     (POSIX_FADV_RANDOM, RocksDB's advise_random_on_open), and the scans that read in order --
#     recovery, compaction, iteration -- prefetch the ranges ahead of them instead of switching the
#     shared descriptor to sequential. A value-log read also asks for the value's stored length rather
#     than its decoded one. A cold 256 KiB GET read ~450 KiB from disk and now reads ~245 KiB; one
#     stored lz4 in ~110 KiB read ~380 KiB and now reads ~107 KiB.
set(TIDESDB_PATCHES
  "${CMAKE_CURRENT_LIST_DIR}/patches/tidesdb-deepen-by-moving-the-largest-level.patch"
  "${CMAKE_CURRENT_LIST_DIR}/patches/tidesdb-cache-clear-tombstones.patch"
  "${CMAKE_CURRENT_LIST_DIR}/patches/tidesdb-compaction-merge-level-runs.patch"
  "${CMAKE_CURRENT_LIST_DIR}/patches/tidesdb-random-read-hint.patch"
  "${CMAKE_CURRENT_LIST_DIR}/patches/tidesdb-range-covering-index.patch"
  "${CMAKE_CURRENT_LIST_DIR}/patches/tidesdb-compaction-partition-cursor.patch"
  "${CMAKE_CURRENT_LIST_DIR}/patches/tidesdb-btree-single-pass-leaves.patch"
  "${CMAKE_CURRENT_LIST_DIR}/patches/tidesdb-btree-builder-arena.patch"
  "${CMAKE_CURRENT_LIST_DIR}/patches/tidesdb-io-trim-syscalls.patch"
  "${CMAKE_CURRENT_LIST_DIR}/patches/tidesdb-compression-start-level.patch"
  "${CMAKE_CURRENT_LIST_DIR}/patches/tidesdb-wal-flusher-wake.patch"
  "${CMAKE_CURRENT_LIST_DIR}/patches/tidesdb-vlog-full-codec.patch"
  # the commit gate: a rotation waits for commits between their draw and their apply. a commit that a
  # backup's cut excludes (v10.2.2 parks those) leaves the gate before it parks and draws again, since the
  # cut's flush rotates and would wait on it for good
  "${CMAKE_CURRENT_LIST_DIR}/patches/tidesdb-commit-gate.patch"
  # a synchronous flush and a checkpoint wait for the memtables queued when they were called, not for
  # an empty queue that writers outrunning flush never leave
  "${CMAKE_CURRENT_LIST_DIR}/patches/tidesdb-flush-wait-called-generations.patch"
  # the flusher test's signal bound allows for a loaded host: a signal per appender stall plus one per ten appends
  "${CMAKE_CURRENT_LIST_DIR}/patches/tidesdb-wal-flusher-test-load.patch"
  # an iterator opens a level run's table cursors only as a seek or step reaches each table, and asks
  # the run's intervals from the tables it pinned rather than through their cursors
  "${CMAKE_CURRENT_LIST_DIR}/patches/tidesdb-lazy-level-cursors.patch"
  # memtable_whole_key_bloom: each memtable keeps a whole-key bloom in front of its skip list, so a point
  # read skips the memtables that cannot hold its key instead of descending each one's skip list
  "${CMAKE_CURRENT_LIST_DIR}/patches/tidesdb-memtable-bloom.patch"
  # a decoded btree node is built in one arena sized exactly to what it keeps, so the node cache is
  # charged about the node instead of a pooled chunk twice its size, and a compressed node decodes
  # into a thread buffer rather than a fresh allocation per cache miss
  "${CMAKE_CURRENT_LIST_DIR}/patches/tidesdb-node-arena-exact.patch"
  # memtable_l0_queue_max_bytes: a byte budget for the queued immutables beside the count limit, so a large
  # write buffer does not turn the count writers need through a merge into more memory than the host has
  "${CMAKE_CURRENT_LIST_DIR}/patches/tidesdb-l0-queue-byte-budget.patch"
  # tidesdb_iter_new_opts with bypass_cache: a one-pass bulk scan reads its sstable blocks straight from
  # disk, as compaction does, so it neither replaces the cache's hot set nor leaves a cache's worth of node
  # memory owned by the thread that ran it
  "${CMAKE_CURRENT_LIST_DIR}/patches/tidesdb-iter-no-cache-fill.patch"
  # a value-log reclaim keeps the segments a reader can still reach: a table a compaction retires
  # holds a floor at its lowest segment until its last reference drops, and a flushed memtable keeps
  # its floor until no reader pins it rather than only until its flush installs. a reclaim counted
  # only installed tables, so a scan holding a table whose values a compaction had just rewritten
  # elsewhere read unlinked segments and failed with TDB_ERR_IO
  "${CMAKE_CURRENT_LIST_DIR}/patches/tidesdb-vlog-reader-floor.patch"
  # a value-log reclaim purges every segment it retires from the id index in one pass, holding the index
  # lock a chunk of buckets at a time, and removes entries by shifting their probe run back instead of
  # leaving tombstones. a pass per segment under one hold kept every value read out for 0.3-0.75 s per
  # segment, and the tombstones alone doubled the index (134M to 268M buckets, +6.4 GB, a 6.5 s resize
  # under the lock). the index's size, resizes and purge timings are reported in tidesdb_db_stats_t
  "${CMAKE_CURRENT_LIST_DIR}/patches/tidesdb-vlog-index-purge-chunked.patch"
  # the backstop compaction scheduler's view of each family and of the value-log reclaim, for stats:
  # how often a tick claimed a family, found it busy, skipped it on the memo or planned nothing, the
  # jobs it queued and how they ended, and how long the current claim, job and reclaim have run
  "${CMAKE_CURRENT_LIST_DIR}/patches/tidesdb-compaction-sched-stats.patch"
  # a merge rewriting a value out of a draining value-log segment copies its stored block under a new id
  # when the value was stored through the family's chain, instead of decoding and re-encoding it, and zstd
  # keeps a compression context per thread. under zstd one such merge took 194 s instead of ~40 s, the log
  # grew 1.5 GB/min meanwhile and outgrew the 30 GB cgroup
  "${CMAKE_CURRENT_LIST_DIR}/patches/tidesdb-respill-copy.patch"
  # how much those rewrites cost, for stats: values and bytes rewritten out of draining segments, the
  # time spent on them, and the live bytes the drainable segments still hold
  "${CMAKE_CURRENT_LIST_DIR}/patches/tidesdb-respill-stats.patch"
  # a merge's rewrites publish their index entries 256 at a time under one write lock, not one per
  # value: every GET reads through that lock, and the per-value wait was most of a rewrite's cost
  "${CMAKE_CURRENT_LIST_DIR}/patches/tidesdb-respill-batch-index.patch"
  # a merge stages its input removals and output adds as one manifest group: the pending batch is
  # shared, so a flush committing in between made the removals durable without the outputs, and a
  # kill -9 then lost every key the inputs held
  "${CMAKE_CURRENT_LIST_DIR}/patches/tidesdb-manifest-atomic-groups.patch"
  # the flush wait suite checks a checkpoint by the commits acked before it, not by the generation
  # active at the call: a checkpoint finding that memtable empty rightly seals nothing, so a commit
  # landing there after it returns left the generation queued and the old check failed under tsan
  "${CMAKE_CURRENT_LIST_DIR}/patches/tidesdb-checkpoint-wait-empty-active.patch"
  # a failed manifest commit dropped the whole shared pending batch, other jobs' staged groups with
  # it, while the set kept them; the next commit now rewrites the log as a snapshot of the whole set
  # (and a close tries once), so those jobs' later commits no longer report success over lost changes
  "${CMAKE_CURRENT_LIST_DIR}/patches/tidesdb-manifest-failed-commit-snapshot.patch"
  # a durable manifest rollover fails when its rename cannot be made durable, instead of letting merges
  # unlink their inputs on it; failed clones and refused groups remove the files nothing names; and a
  # flush retract skips families dropped meanwhile, so the other families' outputs stay withdrawn.
  # v10.2.2 instead fails every later commit once a rename's directory sync failed, until a reopen;
  # this patch replaces that with the retry above, which the self-heal rebuild relies on
  "${CMAKE_CURRENT_LIST_DIR}/patches/tidesdb-manifest-groups-followup.patch"
  # the sequence clock recovered from the tables counts the range deletes they carry, not their keys alone:
  # after a kill -9 that left FLUSHDBs as the newest flushed writes, the deleted keys were back and later
  # acknowledged writes were hidden. a merge split over threads hands its range deletes on to its outputs, and a
  # flush or merge that could not copy them fails: both wrote tables without them, and deleted keys came back
  # (a FLUSHDB of 1.8M keys was undone at the defaults). a merge gathers the range deletes it carries in one
  # sweep instead of one at a time, which cost the square of their number
  "${CMAKE_CURRENT_LIST_DIR}/patches/tidesdb-range-delete-clock.patch"
  # a failed read or allocation at open was taken for a damaged table (cut to its header, skipped at L1,
  # its range deletes dropped) or a damaged MANIFEST (removed): the open fails, and no table is cut at
  # open. A drop removes its tables, and a flush or reclaim their values, only once its commit landed
  "${CMAKE_CURRENT_LIST_DIR}/patches/tidesdb-read-error-keeps-table.patch"
  # the same for logs and value log segments: a failed read, allocation or directory listing was taken
  # for their end, and what lay past it was lost. A torn tail still ends a log as before. And a start
  # reuses a value log segment with nothing in it instead of adding one each time (so a refused open
  # leaves no new file); v10.2.2 removes the older empty segments as it lists them, even in an open
  # that is then refused (they hold nothing), and this keeps the newest for the appends
  "${CMAKE_CURRENT_LIST_DIR}/patches/tidesdb-read-error-keeps-logs.patch"
  # a damaged manifest block that valid blocks follow self-heals instead of passing for a torn tail, whose
  # sweep deleted the tables named after it; nothing is appended past a real torn tail; and a block that cannot
  # be read fails the open (the file header is covered by tidesdb-selfheal-until-rebuilt.patch below)
  "${CMAKE_CURRENT_LIST_DIR}/patches/tidesdb-manifest-midlog-corruption.patch"
  # the rebuild after manifest damage keeps the names and configs the blocks before it hold, and the levels unless
  # a newer key could be hidden (those go to L1); it drops only entries whose file is gone (ENOENT). a family
  # registered past the damage still loses its name, and a key deleted by an unread merge may come back
  "${CMAKE_CURRENT_LIST_DIR}/patches/tidesdb-rebuild-keeps-prefix.patch"
  # a damaged manifest stays at its path until the rebuild's own commit replaces it, so an open killed or failed
  # before that heals again; a manifest header, an L1 table or a log that could not be read fails that open, and so
  # does a damaged table that the readable part of the manifest still names, before the rebuild commits; an empty
  # manifest beside tables or logged writes is rebuilt, as is one whose last block is damaged (not cut) and
  # named a family a log has writes of; families only a log has writes of are registered too, unless the readable
  # part of the manifest dropped them; a key log the rebuild cannot use is renamed so that no open sweeps it
  "${CMAKE_CURRENT_LIST_DIR}/patches/tidesdb-selfheal-until-rebuilt.patch"
  # an open option (refuse_unnamed_rebuild) that fails an open before it changes a file, the creation of a missing
  # LOCK apart, when a family with a key log or logged writes is not named: any over a damaged, empty or missing
  # manifest, one whose id it never handed out over a manifest that ends early. and wording of messages and docs
  "${CMAKE_CURRENT_LIST_DIR}/patches/tidesdb-refuse-unnamed-rebuild.patch"
  # a table below L1 that the manifest names and that cannot be opened ends the rebuild before it commits, as one
  # at L1 does: committed, a manifest that named it failed every later open, also once the file was moved away
  "${CMAKE_CURRENT_LIST_DIR}/patches/tidesdb-safety-followup.patch"
  # test only: the io_trim suite bounds what a klog reserves by its size, not by st_blocks, which on ext4 also
  # counts the block listing the extents once there are more than four; a split klog covers that
  "${CMAKE_CURRENT_LIST_DIR}/patches/tidesdb-iotrim-reserved-size.patch"
  # a memtable is not installed before an older one whose flush failed: the older one was read above it, so an
  # overwritten value or a deleted key was served, and a merge could make a delete's end final. a failed flush is
  # tried again without a rotation, every flush held by it follows, and a table that is not installed is removed
  "${CMAKE_CURRENT_LIST_DIR}/patches/tidesdb-failed-flush-order.patch"
  # a close whose flush fails lets go of the memtables and their log descriptors instead of leaking them
  "${CMAKE_CURRENT_LIST_DIR}/patches/tidesdb-held-flush-at-close.patch"
  # under a flush backlog the next rotation's log is prepared by a worker again, not by a committer; a failed
  # flush is retried also when its claim is released late; and the log says once that flushes are held
  "${CMAKE_CURRENT_LIST_DIR}/patches/tidesdb-failed-flush-followup.patch"
  # a flushed log whose unlink failed was replayed over what came after it: deleted keys came back, newer writes
  # were hidden and live separated values could not be read. it is emptied, and where that fails too no newer
  # memtable is installed past it, so a crash finds every newer log beside it
  "${CMAKE_CURRENT_LIST_DIR}/patches/tidesdb-unlinked-log.patch"
  # a value log id that a table or a log still names is not handed out again at open: after a power loss under
  # sync none cut a segment short, a key whose value was lost read the value a later write was given under its
  # id, another key's, with no error; it now reads as an error. a table's footer records the highest id it names
  "${CMAKE_CURRENT_LIST_DIR}/patches/tidesdb-vlog-id-reuse.patch"
  # a log that reads as zeros from its first byte to its last, which a power loss under sync none or interval
  # leaves of a log whose header nothing had synced before its first append preallocated, refused every open;
  # it is now made an empty log. a header of zeros with a byte behind it that is not one still refuses, naming it
  "${CMAKE_CURRENT_LIST_DIR}/patches/tidesdb-log-zero-header.patch"
  # a manifest that lost a commit that returned (cut back past its last family name, an earlier copy put
  # back) read clean, and the open swept the tables the lost blocks named, the only copy of their keys, or
  # was refused over the inputs a lost merge unlinked. a table no log accounts for that is newer than all
  # the manifest names, or what a merge wrote over named tables that are gone, now rebuilds the manifest
  # over the tables on disk, under sync none only when the last block is framed whole and does not read. a
  # table the readable blocks took out is set aside, not adopted, and a flush commit records the newest
  # sequence it names, so a copy a failed flush left is never taken for a lost commit. under sync interval
  # a flush syncs its log before it builds tables, so a power loss leaves none unaccounted. a backup copies
  # only the tables its copied manifest names (upstream since v10.2.0, whose backup is kept as it is)
  "${CMAKE_CURRENT_LIST_DIR}/patches/tidesdb-manifest-cut-tail.patch"
  # the db stats say whether flushes fail, for how long, how often and with what (flush_failing, _us, flush_failures,
  # flush_last_error): a failed flush keeps its memtable and log and so does every newer one, and the server refuses
  # writes once that has lasted too long (stop-writes-on-flush-error)
  "${CMAKE_CURRENT_LIST_DIR}/patches/tidesdb-flush-failing-stats.patch"
  # the value log's id index grows a 4096th at a time: it doubled in one step with the lock every read of a
  # separated value takes held, 3.4 s at 67M buckets with the old and new arrays alive together (a 6-12 GB jump).
  # it is now 4096 shards that each double on their own, in 24-byte entries instead of 48
  "${CMAKE_CURRENT_LIST_DIR}/patches/tidesdb-vlog-index-shards.patch"
  # under interval the value log was O_DSYNC, so every SET of a value separated at commit (1014+ byte payload)
  # waited for a device write while the log record naming it was not yet durable: about 700 SET/s. it now
  # follows the log's mode and is synced first wherever a reference to it becomes durable (the interval tick,
  # an explicit sync, a checkpoint, a flush's log sync, a flush or merge install); replay ends a log at a record whose value a
  # power loss kept off the device instead of serving a key that fails every read
  "${CMAKE_CURRENT_LIST_DIR}/patches/tidesdb-interval-vlog-sync.patch"
  # the fixes of the final review of the branch. a new value log segment's header (and its directory entry) is
  # synced before the segment grows when the value log is not O_DSYNC, and a segment of zeros, which a power loss
  # left of one before, opens as an empty one instead of refusing the start. a failed sync of the value log or
  # of a log sticks: the kernel reports a write-back error once, so every later barrier fails instead of
  # succeeding over data that never reached the disk, flushes fail and stop writes, and the interval tick logs it
  # the manifest keeps the newest sequence a flush commit named apart from the clock a close, a checkpoint and a
  # backup record, in a record older builds move nothing for, so an open still takes a table that a cut manifest
  # lost the commit of for a lost commit after those, rather than sweeping its keys
  # a clean close under interval syncs the value log and then the log, as the tick does
  # the segment a value log roll takes is made ahead by a tick once the active one is a quarter full, so its
  # header sync is off the commit path. since v10.2.2 a backup parks the commits drawn past its cut, so
  # no write lands between its flush and its record of the clock; the test arm for that is a guard only
  "${CMAKE_CURRENT_LIST_DIR}/patches/tidesdb-final-review-fixes.patch"
  # a read of a value whose bytes are gone (value log cut, segment missing, bad block) answered busy, and a
  # get retried busy 100000 times, re-reading the value log each time: 50 ms per GET of a lost key in a
  # release build, past the test client's timeout under TSan. a source now answers lost when nothing moved
  # while it read (the level-set generation for a table, the memtable's value-log floor for L0), and a get
  # fails with TDB_ERR_IO after 3 walks; a read that failed across a publish is still retried as busy.
  # v10.2.2 fails such reads at once too, but with no retry across a publish; a value that fails its
  # checksum fails the get with TDB_ERR_CORRUPTION at once, as v10.2.2 has it, and a value log busy with
  # the segment (unpinnable, or no descriptor free) is retried as v10.2.2 retries it, not taken for a loss
  "${CMAKE_CURRENT_LIST_DIR}/patches/tidesdb-lost-value-fails-fast.patch"
  # the segment made ahead, followed up: a segment file shorter than a header, which a crash leaves of one being
  # made, has the header an open writes into it synced, with its directory, before it takes appends; no segment is
  # made ahead beside an active one a roll has just made and is still empty; and a tick that cannot make one says
  # so, once and then at most once a minute
  "${CMAKE_CURRENT_LIST_DIR}/patches/tidesdb-vlog-spare-followups.patch"
  # a clean close leaves the memtables still queued in their logs, synced unless the mode is none (on up to 8
  # threads at once), for the next open to replay, instead of flushing each (a table build and three barriers);
  # a flush worker claims nothing once the database is closing, and a queued log that holds no record goes. a
  # stop after a start that replayed a backlog waited on all of those flushes
  "${CMAKE_CURRENT_LIST_DIR}/patches/tidesdb-close-leaves-queued-logs.patch"
  # test-only: the engine tests retry a column family claimed by a background flush or compaction until a 30 s
  # deadline rather than for 100 attempts a millisecond apart, which ran out under TSan
  "${CMAKE_CURRENT_LIST_DIR}/patches/tidesdb-test-locked-retry-deadline.patch"
  # a value-log reclaim's purge lets the readers and writers blocked on the index lock through between its
  # chunks: it released the lock and took it straight back, a sched_yield apart, before a woken caller ran,
  # so they waited out the whole pass. on a store of 28M values every worker of the server sat in a SET's
  # commit for 0.5-1.3 s once every few minutes. callers blocked on the lock are counted, and the purge
  # waits for the count to drain, up to 2 ms a chunk. the index lock also prefers a waiting writer on glibc:
  # left to prefer readers, a flush asking once per value whether to respill it held every append off while
  # it ran
  "${CMAKE_CURRENT_LIST_DIR}/patches/tidesdb-vlog-index-lock-fairness.patch")
# The patch step reruns only when its command changes, so the command carries a hash of the patches'
# contents, which the script ignores. Editing a patch then reconfigures (CMAKE_CONFIGURE_DEPENDS) and
# reruns the step, and on a tree patched with the old version the step fails, asking for a fresh fetch.
set(TIDESDB_PATCH_HASHES "")
foreach(patch IN LISTS TIDESDB_PATCHES)
  file(SHA256 "${patch}" patch_hash)
  string(APPEND TIDESDB_PATCH_HASHES "${patch_hash}")
endforeach()
string(SHA256 TIDESDB_PATCH_CHAIN_SHA256 "${TIDESDB_PATCH_HASHES}")
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS ${TIDESDB_PATCHES})
FetchContent_Declare(tidesdb
  GIT_REPOSITORY https://github.com/tidesdb/tidesdb.git
  GIT_TAG 35a474ec4d2b99b0dea027c55fa33b86848f7700 # v10.2.2
  # one argument per patch: each list element stays whole even if its path has spaces
  PATCH_COMMAND sh "${CMAKE_CURRENT_LIST_DIR}/apply-patch-chain.sh"
                "--chain-sha256=${TIDESDB_PATCH_CHAIN_SHA256}" ${TIDESDB_PATCHES})

# --- spdlog (bundled fmt) ---
set(SPDLOG_BUILD_EXAMPLE OFF CACHE BOOL "" FORCE)
FetchContent_Declare(spdlog
  GIT_REPOSITORY https://github.com/gabime/spdlog.git
  GIT_TAG v1.14.1)

# --- standalone Asio (header-only, no CMakeLists in repo) ---
FetchContent_Declare(asio
  GIT_REPOSITORY https://github.com/chriskohlhoff/asio.git
  GIT_TAG asio-1-30-2)

# --- mimalloc (pinned: v2.1.7): the process allocator, TidesDB's C code included ---
# The server executable links mimalloc's object file, so its malloc/free/calloc/... definitions come first in
# the global symbol scope and interpose libc's for every shared library the process loads (libtidesdb.so too).
set(LARDERKV_MIMALLOC_VERSION "2.1.7")
# What INFO's mem_allocator reports, and what the integration test expects.
if(LARDERKV_ALLOCATOR STREQUAL "mimalloc")
  set(LARDERKV_ALLOCATOR_NAME "mimalloc-${LARDERKV_MIMALLOC_VERSION}")
else()
  set(LARDERKV_ALLOCATOR_NAME "libc")
endif()
if(LARDERKV_ALLOCATOR STREQUAL "mimalloc")
  set(MI_OVERRIDE ON CACHE BOOL "" FORCE)
  set(MI_BUILD_TESTS OFF CACHE BOOL "" FORCE)
  set(MI_BUILD_SHARED OFF CACHE BOOL "" FORCE)
  set(MI_BUILD_STATIC OFF CACHE BOOL "" FORCE)
  set(MI_BUILD_OBJECT ON CACHE BOOL "" FORCE)
  FetchContent_Declare(mimalloc
    GIT_REPOSITORY https://github.com/microsoft/mimalloc.git
    GIT_TAG v${LARDERKV_MIMALLOC_VERSION})
  FetchContent_MakeAvailable(mimalloc)
endif()

FetchContent_MakeAvailable(tidesdb spdlog asio)

add_library(asio INTERFACE)
target_include_directories(asio SYSTEM INTERFACE ${asio_SOURCE_DIR}/asio/include)
target_compile_definitions(asio INTERFACE ASIO_STANDALONE ASIO_NO_DEPRECATED)
target_link_libraries(asio INTERFACE Threads::Threads)

if(LARDERKV_BUILD_TESTS)
  set(INSTALL_GTEST OFF CACHE BOOL "" FORCE)
  FetchContent_Declare(googletest
    GIT_REPOSITORY https://github.com/google/googletest.git
    GIT_TAG v1.15.2)
  set(RC_ENABLE_GTEST ON CACHE BOOL "" FORCE)
  FetchContent_Declare(rapidcheck
    GIT_REPOSITORY https://github.com/emil-e/rapidcheck.git
    GIT_TAG 2c3c4365aca21ef4e612768fdc95b1ce8b39a651)
  FetchContent_MakeAvailable(googletest rapidcheck)
endif()
