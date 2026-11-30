#!/usr/bin/env bash
# LarderKV vs Kvrocks comparison benchmark (notes spec 2026-10-18).
# Usage: bench/compare/run.sh [--quick|--medium|--large [--no-w7-sweep]] [--cases] [--smoke] [--relaxed-mode none|interval] [--dirty] [--out DIR]
#   --relaxed-mode defaults to none; --out defaults to build/bench/<UTC timestamp> and must not hold a non-empty data/
#   --large runs W7 (256 KiB values) only; with --smoke on 512 keys and 10/30 s phases
#   --cases runs the Kvrocks common cases C1-C8 (cases.sh), medium unless --quick; with --smoke only the diff and probes
#   env (defaults): SERVER_CPUS 0-3, SERVER_MEM 8g (large 4g), CLIENT_CPUS 8-15, THREADS 4, CLIENTS 50,
#     WARMUP/DURATION 60/180 (quick 10/30; medium as full), QUIESCE_MAX 600 (quick 60), all in seconds
# shellcheck source-path=SCRIPTDIR disable=SC2034  # ROOT, SIZE and DIRTY are read by lib.sh and the phases Task 4 adds
set -euo pipefail
HERE=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
# lib.sh defaults SERVER_MEM to 8g; --large defaults to 4g unless the caller set it
SERVER_MEM_ENV=${SERVER_MEM:-}
ROOT=$(cd "$HERE/../.." && pwd)
# shellcheck source=workloads.sh
source "$HERE/workloads.sh"
# shellcheck source=lib.sh
source "$HERE/lib.sh"
# shellcheck source=workloads_cases.sh
source "$HERE/workloads_cases.sh"
# shellcheck source=cases.sh
source "$HERE/cases.sh"

SIZE=full RELAXED=none DIRTY=0 SMOKE=0 OUT_ARG="" W7_SWEEP=1 CASES_MODE=0
while (($#)); do
  case $1 in
    --quick) SIZE=quick ;;
    --medium) SIZE=medium ;;
    --large) SIZE=large ;;
    --no-w7-sweep) W7_SWEEP=0 ;;
    --cases) CASES_MODE=1 ;;
    --smoke) SMOKE=1 ;;
    --relaxed-mode) RELAXED=${2:?--relaxed-mode needs a value}; shift ;;
    --dirty) DIRTY=1 ;;
    --out) OUT_ARG=${2:?--out needs a value}; shift ;;
    -h|--help) sed -n 2,8p "$0"; exit 0 ;;
    *) echo "unknown option: $1" >&2; exit 2 ;;
  esac
  shift
done
[[ $RELAXED == none || $RELAXED == interval ]] || { echo "--relaxed-mode must be none or interval" >&2; exit 2; }
if ((CASES_MODE)); then
  if [[ $SIZE == large ]]; then echo "--cases cannot be combined with --large" >&2; exit 2; fi
  if [[ $SIZE != quick ]]; then SIZE=medium; fi
fi
# --large --smoke is a real W7 run on a tiny dataset, not the start-and-probe smoke
if [[ $SIZE == large ]] && ((SMOKE)); then SIZE=large-smoke SMOKE=0; fi
if ((!W7_SWEEP)) && [[ $SIZE != large* ]]; then echo "--no-w7-sweep needs --large" >&2; exit 2; fi

# Starts each server at both levels, checks parity and runs every workload's probe once (no memtier).
run_smoke() {
  local server level w line
  for server in larderkv kvrocks; do
    for level in relaxed strict; do
      start_server "$server" "$level" "$OUT/data/$server"
      parity_check "$server" "$level"
      for w in $WORKLOADS; do
        while read -r line; do
          # shellcheck disable=SC2086
          reply=$(cli $line)
          if [[ $reply == ERR* || $reply == WRONGTYPE* ]]; then log "probe $server $w [$line]: $reply"; return 1; fi
        done < <(wl_probe "$w")
      done
      stop_server
    done
  done
  log "smoke ok: $OUT"
}

if [[ $SIZE == quick || $SIZE == large-smoke ]]; then WARMUP=${WARMUP:-10} DURATION=${DURATION:-30} QUIESCE_MAX=${QUIESCE_MAX:-60}
else WARMUP=${WARMUP:-60} DURATION=${DURATION:-180} QUIESCE_MAX=${QUIESCE_MAX:-600}; fi
THREADS=${THREADS:-4}
CLIENTS=${CLIENTS:-50}

# Refuses when free disk is under 2 x (3 x logical) + 32 GiB (spec §8, raised after the quick run). DISK_FREE_OVERRIDE is a test hook.
disk_check() {
  local need free
  # Kvrocks measured ~8x end/logical in the quick run and its WAL retention is a fixed overhead: 3x for the one server
  # whose data is on disk at a time (run_full empties it before the next), plus 32 GiB
  need=$(( $(wl_logical_bytes) * 3 + 32 * 1024 * 1024 * 1024 ))
  # W7 holds one server's data at a time: 2x logical covers the load plus M32's rewrites, plus 8 GiB and fio's file
  # (80 GiB at large with its 8 GiB fio file)
  if [[ $SIZE == large* ]]; then
    need=$(( $(wl_logical_bytes) * 2 + 8 * 1024 * 1024 * 1024 + $(size_bytes "${FIO_SIZE:-0}") ))
  fi
  free=${DISK_FREE_OVERRIDE:-$(df --output=avail -B1 "$OUT" | tail -1)}
  if (( free < need )); then log "not enough disk: need $need bytes, $free free under $OUT"; return 1; fi
}

# meta.json: the shared fields plus run.sh's own; META_EXTRA adds fields (W7's).
META_EXTRA=()
write_meta() {
  local common
  mapfile -t common < <(meta_common_fields)
  write_meta_kv "$OUT/meta.json" "${common[@]}" \
    "size=$SIZE" "relaxed_mode=$RELAXED" "#warmup_s=$WARMUP" "#duration_s=$DURATION" \
    "#threads=$THREADS" "#clients=$CLIENTS" "#w6_del_target_per_s=$W6_DEL_RATE" "#w6_del_clients=$W6_DEL_CLIENTS" \
    "${META_EXTRA[@]}"
}

# wl_load supplies its own --threads/--clients (ruling T2-R1)
# shellcheck disable=SC2317  # callbacks are invoked indirectly by wl_load / wl_run
_load_cb() { memtier "$CUR/load/$LOAD_NAME-$LOAD_N" "$@" || return; LOAD_N=$((LOAD_N + 1)); }

load_all() {
  local ds start
  start=$(date +%s)
  for ds in $DATASETS; do
    LOAD_NAME=$ds LOAD_N=1
    log "loading $ds"
    wl_load "$ds" _load_cb || { log "load of $ds failed; see $CUR/load/"; return 1; }
  done
  load_check || return 1
  LOAD_SECONDS=$(( $(date +%s) - start ))
}

# Checks the loaded data against "<want> <command>" lines from $1 (default wl_verify_cmds; --cases passes
# wc_verify_cmds). Kvrocks' DBSIZE is a cache that stays 0 until a DBSIZE SCAN has run; poll only that line for the
# scan to land.
load_check() {
  local verify=${1:-wl_verify_cmds} line want got i tries
  if [[ $SERVER_NAME == kvrocks* ]]; then cli DBSIZE SCAN >/dev/null; fi
  while read -r want line; do
    tries=1
    if [[ $SERVER_NAME == kvrocks* && $line == DBSIZE ]]; then tries=900; fi
    for ((i = 0; i < tries; i++)); do
      # shellcheck disable=SC2086
      got=$(cli $line)
      [[ $got =~ ^[0-9]+$ ]] && (( got >= want )) && break
      if ((i + 1 < tries)); then sleep 2; fi
    done
    if ! [[ $got =~ ^[0-9]+$ ]] || (( got < want )); then log "load check failed: $line = [$got], want >= $want"; return 1; fi
  done < <("$verify")
}

# shellcheck disable=SC2317
_run_cb() { RUN_ARGS=("$@"); }
# shellcheck disable=SC2317
_del_cb() { DEL_ARGS=("$@"); }

# Warm-up then the timed run of one workload; records .json, .stats.jsonl, .status.
run_workload() {
  local level=$1 w=$2 base="$CUR/$1/$2" line reply del_pid=""
  mkdir -p "$OUT/$CUR/$level"
  while read -r line; do
    # shellcheck disable=SC2086
    reply=$(cli $line 2>&1)
    if [[ $reply == ERR* || $reply == WRONGTYPE* ]]; then echo "probe: $reply" >"$OUT/$base.status"; return; fi
  done < <(wl_probe "$w")
  settle "$OUT/$base.settle" || { echo "could not read the server's cgroup to wait for it to settle" >"$OUT/$base.status"; return; }
  wl_run "$w" _run_cb
  local common=(--threads="$THREADS" --clients="$CLIENTS" --pipeline=1 "${MEMTIER_RUN_FLAGS[@]}")
  memtier "$base.warmup" "${common[@]}" --test-time="$WARMUP" "${RUN_ARGS[@]}" || true
  if [[ $w == W6 ]]; then
    wl_run_w6_del _del_cb
    memtier "$CUR/$level/W6-del" --test-time="$DURATION" "${DEL_ARGS[@]}" & del_pid=$!
  fi
  measure_memtier "$base" "${common[@]}" --test-time="$DURATION" "${RUN_ARGS[@]}"
  if [[ -n $del_pid ]] && ! wait "$del_pid"; then
    echo "W6 DEL memtier failed; see $CUR/$level/W6-del.log" >>"$OUT/$base.status"
    if [[ $(head -1 "$OUT/$base.status") == ok ]]; then sed -i 1d "$OUT/$base.status"; fi
  fi
  if [[ $(docker inspect -f '{{.State.Running}}' "$SERVER_CONTAINER" 2>/dev/null) != true ]]; then
    echo "server stopped during the run (OOM-killed: $(docker inspect -f '{{.State.OOMKilled}}' "$SERVER_CONTAINER"))" >"$OUT/$base.status"
    return 1
  fi
}

# Records why a server's run failed, then stops it so it cannot keep the server cores during the other run.
_server_failed() {
  echo "$1" >"$OUT/$CUR/run.failed"
  log "$CUR: $1"
  stop_server
}

run_server() {
  local server=$1 level w after
  CUR=$server
  local data="$OUT/data/$server"
  start_server "$server" relaxed "$data" || { _server_failed "server did not start (relaxed)"; return 1; }
  parity_check "$server" relaxed || { _server_failed "parity check failed (relaxed); see $server/config.txt"; return 1; }
  load_all || { _server_failed "load failed or the load check did not pass; see $server/load/"; return 1; }
  settle "$OUT/$server/settle-load" || { _server_failed "could not read the server's cgroup"; return 1; }
  after=$(_du "$data")
  # relaxed and strict deliberately share one data dir (spec §5 step 4)
  for level in relaxed strict; do
    if [[ $level == strict ]]; then
      stop_server
      start_server "$server" strict "$data" || { _server_failed "server did not start (strict)"; return 1; }
      parity_check "$server" strict || { _server_failed "parity check failed (strict); see $server/config.txt"; return 1; }
      settle "$OUT/$server/settle-restart" || { _server_failed "could not read the server's cgroup"; return 1; }
    fi
    for w in $WORKLOADS; do
      log "$server $level $w"
      run_workload "$level" "$w" || { log "$server died; skipping its remaining workloads"; break 2; }
    done
  done
  stop_server
  printf '{"after_load_bytes": %s, "end_bytes": %s, "load_seconds": %s, "logical_bytes": %s}\n' \
    "$after" "$(_du "$data")" "$LOAD_SECONDS" "$(wl_logical_bytes)" >"$OUT/$server/disk.json"
}

run_full() {
  wl_sizes "$SIZE"
  disk_check
  docker pull -q "$KVROCKS_IMAGE" >/dev/null; docker pull -q "$MEMTIER_IMAGE" >/dev/null; docker pull -q "$CLI_IMAGE" >/dev/null
  write_meta
  local server
  for server in larderkv kvrocks; do
    run_server "$server" || log "$server: run failed, continuing"
    remove_data || true  # one server's data at a time; disk.json already holds its sizes
  done
  local rc=0
  python3 "$HERE/report.py" "$OUT" || rc=$?
  log "report: $OUT/report.md"
  exit $rc
}

# ---- W7 (--large): 256 KiB values on a miss-heavy cache (notes design 2026-11-09) ----
W7_SERVERS="larderkv kvrocks kvrocks-blob"
CLIENT_BOUND_PCT=85

# The phases in run order. The workers-16 pass at R32 runs right after R32, on the same data, before M32 rewrites it.
w7_phase_list() {
  local p
  for p in $W7_PHASES; do
    echo "$p"
    if [[ $p == R32 ]] && ((W7_SWEEP)); then echo R32w16; fi
  done
}

# Stops a background sampler started with "&" (same as stop_sampler; separate name for the W7 ones).
_stop_bg() { local p; for p in "$@"; do stop_sampler "$p"; done; }

# One W7 phase on a freshly restarted server: settle, warm-up, then the timed run with every W7 measurement.
# Writes <server>/large/<phase>.{json,status,settle,cpu,io0,io1,io1s,io2,settle-after,info0,info1,stats.jsonl,
# client.jsonl,diskstats}. A status of "ok" can carry warning lines after it (a failed page-cache drop).
run_w7_phase() {
  local phase=$1 base="$CUR/large/$1" mc="larderkv-bench-memtier-$TS-w7-$CUR-$1" spid dpid cpid cpu0 cpu1 ds
  mkdir -p "$OUT/$CUR/large"
  ds=$OUT/$base.diskstats
  settle "$OUT/$base.settle" || { echo "could not read the server's cgroup to wait for it to settle" >"$OUT/$base.status"; return; }
  wl_run_w7 "$phase" _run_cb || return
  memtier "$base.warmup" --test-time="$WARMUP" "${RUN_ARGS[@]}" || true
  cli INFO >"$OUT/$base.info0" 2>&1 || true
  # the files are created here: a sampler stopped right after its fork has not opened them yet
  : >"$OUT/$base.stats.jsonl"; : >"$OUT/$base.client.jsonl"
  # the warm-up's dirty pages are written back now, not charged to the timed window
  sync
  stats_sampler "$SERVER_CONTAINER" >>"$OUT/$base.stats.jsonl" & spid=$!
  stats_sampler "$mc" >>"$OUT/$base.client.jsonl" & cpid=$!
  : >"$ds"
  diskstats_sampler >>"$ds" & dpid=$!
  cg_io_snapshot >"$OUT/$base.io0"
  cpu0=$(cg_sample) || cpu0=""
  # aqu-sz and r_await are computed between these markers only
  printf 'M start %s\n' "$(date +%s%3N)" >>"$ds"
  if MEMTIER_CNAME=$mc memtier "$base" --test-time="$DURATION" "${RUN_ARGS[@]}"; then
    echo ok >"$OUT/$base.status"
  else
    echo "memtier exited $?; see $base.log" >"$OUT/$base.status"
  fi
  printf 'M end %s\n' "$(date +%s%3N)" >>"$ds"
  cpu1=$(cg_sample) || cpu1=""
  cg_io_snapshot >"$OUT/$base.io1"
  # write amp also counts the window's dirty pages, which a relaxed server writes back after it (charged to its cgroup)
  sync
  cg_io_snapshot >"$OUT/$base.io1s"
  _stop_bg "$spid" "$cpid" "$dpid"
  if [[ -n $cpu0 && -n $cpu1 ]]; then echo $(( ${cpu1%% *} - ${cpu0%% *} )) >"$OUT/$base.cpu"; fi
  cli INFO >"$OUT/$base.info1" 2>&1 || true
  if ((EVICT_FAILED)); then echo "warning: the data dir could not be dropped from the page cache" >>"$OUT/$base.status"; fi
  # and the flush and compaction debt the window left: "write amp incl. settle"
  settle "$OUT/$base.settle-after" || true
  cg_io_snapshot >"$OUT/$base.io2"
  if [[ $(docker inspect -f '{{.State.Running}}' "$SERVER_CONTAINER" 2>/dev/null) != true ]]; then
    echo "server stopped during the run (OOM-killed: $(docker inspect -f '{{.State.OOMKilled}}' "$SERVER_CONTAINER"))" >"$OUT/$base.status"
    return 1
  fi
}

# Load once, then for each phase: restart (start_server drops the data dir from the page cache) and run it.
run_server_large() {
  local server=$1 phase after data
  data="$OUT/data/$server" CUR=$server SERVER_WORKERS=4
  start_server "$server" relaxed "$data" || { _server_failed "server did not start"; return 1; }
  parity_check "$server" relaxed load || { _server_failed "parity check failed; see $server/config.txt"; return 1; }
  load_all || { _server_failed "load failed or the load check did not pass; see $server/load/"; return 1; }
  settle "$OUT/$server/settle-load" || { _server_failed "could not read the server's cgroup"; return 1; }
  after=$(_du "$data")
  for phase in $(w7_phase_list); do
    SERVER_WORKERS=4
    if [[ $phase == *w16 ]]; then SERVER_WORKERS=16; fi
    stop_server
    start_server "$server" relaxed "$data" || { _server_failed "server did not start ($phase)"; return 1; }
    parity_check "$server" relaxed "$phase" || { _server_failed "parity check failed ($phase); see $server/config.txt"; return 1; }
    log "$server W7 $phase"
    run_w7_phase "$phase" || { log "$server died; skipping its remaining phases"; break; }
  done
  stop_server
  printf '{"after_load_bytes": %s, "end_bytes": %s, "load_seconds": %s, "logical_bytes": %s}\n' \
    "$after" "$(_du "$data")" "$LOAD_SECONDS" "$(wl_logical_bytes)" >"$OUT/$server/disk.json"
}

run_large() {
  wl_sizes "$SIZE"
  SERVER_MEM=${SERVER_MEM_ENV:-4g} BLOCK_CACHE_MB=1024 THREADS=$W7_THREADS CLIENTS=$W7_CLIENTS W7_LARGE=1 COMPRESSION=no
  FIO_QDS=${FIO_QDS:-1 2 4 8 16 32}
  if [[ $SIZE == large ]]; then FIO_RUNTIME=${FIO_RUNTIME:-30} FIO_SIZE=${FIO_SIZE:-8g}
  else FIO_RUNTIME=${FIO_RUNTIME:-5} FIO_SIZE=${FIO_SIZE:-1g}; fi
  size_bytes "$FIO_SIZE" >/dev/null || exit 2
  disk_check
  docker pull -q "$KVROCKS_IMAGE" >/dev/null; docker pull -q "$MEMTIER_IMAGE" >/dev/null; docker pull -q "$CLI_IMAGE" >/dev/null
  run_fio  # before any server: the disk's own 256 KiB random-read curve
  META_EXTRA=("#w7_value_size=$W7_VALUE_SIZE" "#w7_keys=$W7_KEYS" "w7_phases=$(w7_phase_list | xargs)"
              "#w7_sweep=$W7_SWEEP" "#block_cache_mb=$BLOCK_CACHE_MB" "compression=$COMPRESSION" "#client_cpu_count=$(cpu_count "$CLIENT_CPUS")"
              "#client_bound_pct=$CLIENT_BOUND_PCT" "fio_image=$FIO_IMAGE" "fio_status=$FIO_STATUS"
              "fio_qds=$FIO_QDS" "#fio_runtime_s=$FIO_RUNTIME" "fio_size=$FIO_SIZE" "w7_servers=$W7_SERVERS"
              "w7_client=--large sets memtier to $W7_THREADS threads x $W7_CLIENTS clients; THREADS and CLIENTS are ignored"
              "w7_kvrocks_extra=${KVROCKS_LARGE_CONF[*]}")
  write_meta
  local server
  for server in $W7_SERVERS; do
    run_server_large "$server" || log "$server: run failed, continuing"
    remove_data || true  # one server's data at a time
  done
  local rc=0
  python3 "$HERE/report.py" "$OUT" || rc=$?
  log "report: $OUT/report.md"
  exit $rc
}

# sourcing run.sh (the tests do) defines the helpers without running anything
if [[ ${BASH_SOURCE[0]} == "$0" ]]; then
  bench_init "$OUT_ARG"
  build_larderkv_image
  if ((CASES_MODE)); then
    if ((SMOKE)); then run_cases_smoke; exit; fi
    run_cases
  fi
  if ((SMOKE)); then run_smoke; exit; fi
  if [[ $SIZE == large* ]]; then run_large; fi
  run_full
fi
