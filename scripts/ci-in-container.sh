#!/usr/bin/env bash
# Runs the CI jobs inside the docker/ci.Dockerfile image; started by scripts/docker-ci.sh.
# /src is the read-only checkout, logs go to /logs. Builds happen in a copy of the tracked files.
set -u
git config --global --add safe.directory /src
# /work is made by the image, owned by the unprivileged user the jobs run as (TidesDB refuses root)
mkdir -p /work
git -C /src ls-files -z | (cd /src && xargs -0 cp --parents -t /work)
cd /work
J=$(nproc)
JOBS=" ${JOBS:-debug release asan tsan coverage format boundary tidy fuzz compat} "
FUZZ_SECONDS=${FUZZ_SECONDS:-120}
DIFF_SEEDS=${DIFF_SEEDS:-1-200}
# ctest runs every label (multinode, crash included); the crash suite is shortened as in ci.yml.
export LARDERKV_CRASH_ROUNDS=${LARDERKV_CRASH_ROUNDS:-8}
declare -A R
run() {
  [[ "$JOBS" == *" $1 "* ]] || return 0
  local name=$1
  shift
  echo "=== $name"
  if ("$@") >"/logs/$name.log" 2>&1; then R[$name]=PASS; else R[$name]=FAIL; fi
  echo "$name: ${R[$name]}"
  tail -3 "/logs/$name.log"
}
preset() { cmake --preset "$1" -DLARDERKV_WERROR=ON && cmake --build --preset "$1" -j"$J"; }

for p in debug release asan; do
  run "$p" bash -c "$(declare -f preset); J=$J; preset $p && ctest --preset $p -j$J"
done
run tsan bash -c "$(declare -f preset); J=$J; preset tsan && setarch \$(uname -m) -R ctest --preset tsan -j$J"
run coverage env LARDERKV_CMAKE_ARGS=-DLARDERKV_WERROR=ON scripts/coverage.sh
run format bash -c 'clang-format-18 --dry-run --Werror $(git -C /src ls-files "*.h" "*.cc")'
run boundary scripts/check_engine_boundary.sh
run tidy bash -c "cmake -S . -B build/tidy -G Ninja -DCMAKE_BUILD_TYPE=Debug -DCMAKE_EXPORT_COMPILE_COMMANDS=ON \
  -DCMAKE_C_COMPILER=clang-18 -DCMAKE_CXX_COMPILER=clang++-18 && cmake --build build/tidy -j$J && \
  run-clang-tidy-18 -p build/tidy -quiet '^/work/src/'"
run fuzz bash -c "cmake --preset fuzz -DLARDERKV_WERROR=ON && cmake --build --preset fuzz -j$J --target resp_parser_fuzz replog_codec_fuzz && \
  mkdir -p corpus corpus_replog && build/fuzz/tests/resp_parser_fuzz corpus -max_total_time=$FUZZ_SECONDS -max_len=65536 && \
  build/fuzz/tests/replog_codec_fuzz corpus_replog -max_total_time=$FUZZ_SECONDS -max_len=65536"
if [[ "$JOBS" == *" compat "* && ! -x build/release/src/larderkv-server ]]; then
  JOBS+="compat-build "
  run compat-build bash -c "cmake --preset release -DLARDERKV_WERROR=ON && cmake --build --preset release -j$J --target larderkv-server"
fi
# The cluster nodes bind 0.0.0.0 here; the controller reaches them at this container's address (M7a D26).
run compat env LARDERKV_REF_ADDR="$REF_ADDR" LARDERKV_DIFF_SEEDS="$DIFF_SEEDS" \
  LARDERKV_CONTROLLER_ADDR="${CONTROLLER_ADDR:-}" LARDERKV_CONTROLLER_REQUIRED="${CONTROLLER_ADDR:+1}" \
  LARDERKV_CONTROLLER_NODE_HOST="$(hostname -i | awk '{print $1}')" \
  scripts/compat.sh build/release/src/larderkv-server --diff

echo "=== summary"
rc=0
for k in "${!R[@]}"; do
  echo "$k: ${R[$k]}"
  [[ ${R[$k]} == PASS ]] || rc=1
done
# as root (an older image) the logs are handed to the host user; as that user they are its already
[[ -n "${HOST_UID:-}" && $(id -u) == 0 ]] && chown -R "$HOST_UID" /logs
exit $rc
