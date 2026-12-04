# Frame-pointer LarderKV server image for profile.sh: larderkv.Dockerfile with -fno-omit-frame-pointer, so that
# perf --call-graph fp can walk the stacks. Built from the committed tree only; profile.sh injects this file at the root.
FROM ubuntu:24.04 AS build
ENV DEBIAN_FRONTEND=noninteractive
RUN apt-get update && apt-get install -y --no-install-recommends \
      ca-certificates git cmake ninja-build build-essential python3 liblz4-dev libzstd-dev \
    && rm -rf /var/lib/apt/lists/*
WORKDIR /src
COPY . .
ARG LARDERKV_ALLOCATOR=mimalloc
RUN cmake --preset release -DCMAKE_C_FLAGS=-fno-omit-frame-pointer -DCMAKE_CXX_FLAGS=-fno-omit-frame-pointer \
      -DLARDERKV_ALLOCATOR="$LARDERKV_ALLOCATOR" -DLARDERKV_BUILD_TESTS=OFF -DLARDERKV_BUILD_BENCH=OFF \
    && cmake --build --preset release --target larderkv-server -j"$(nproc)"

FROM ubuntu:24.04
RUN apt-get update && apt-get install -y --no-install-recommends liblz4-1 libzstd1 \
    && rm -rf /var/lib/apt/lists/*
COPY --from=build /src/build/release/src/larderkv-server /usr/local/bin/larderkv-server
COPY --from=build /src/build/release/_deps/tidesdb-build/libtidesdb.so* /usr/local/lib/
RUN ldconfig
# TidesDB refuses to open a database as root (TDB_ERR_ROOT_EXECUTION), so the server runs as uid 1000, the
# usual host user. ubuntu:24.04's own user "ubuntu" holds that uid, and is the user here. start_server makes
# the data directory 0777, so a host directory of any owner can be written
RUN mkdir -p /data && chown ubuntu:ubuntu /data
USER ubuntu
VOLUME /data
ENTRYPOINT ["/usr/local/bin/larderkv-server"]
