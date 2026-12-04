# Toolchain image mirroring the GitHub Actions ubuntu-24.04 jobs in .github/workflows/ci.yml.
# Used by scripts/docker-ci.sh.
FROM ubuntu:24.04
ENV DEBIAN_FRONTEND=noninteractive
RUN apt-get update && apt-get install -y --no-install-recommends \
      ca-certificates git cmake ninja-build build-essential python3 curl util-linux \
      clang-18 llvm-18 libclang-rt-18-dev clang-tidy-18 clang-format-18 \
      liblz4-dev libzstd-dev \
    && rm -rf /var/lib/apt/lists/*
ARG GO_VERSION=1.22.12
RUN curl -fsSL "https://go.dev/dl/go${GO_VERSION}.linux-amd64.tar.gz" | tar -C /usr/local -xz
ENV PATH=/usr/local/go/bin:$PATH
# TidesDB refuses to open a database as root (TDB_ERR_ROOT_EXECUTION, no opt-out), so the jobs run as an
# unprivileged user. scripts/docker-ci.sh builds the image with the host's uid and gid, so the logs it writes
# to the bind-mounted /logs, and the build tree in /work, belong to the host user. ubuntu:24.04 ships a user
# "ubuntu" at 1000, which is taken out of the way first.
ARG CI_UID=1000
ARG CI_GID=1000
RUN userdel -r ubuntu 2>/dev/null || true; \
    if [ "$CI_UID" = 0 ]; then echo "CI_UID must not be 0: TidesDB refuses to run as root" >&2; exit 1; fi; \
    (getent group "$CI_GID" >/dev/null || groupadd -g "$CI_GID" ci) && \
    useradd -m -u "$CI_UID" -g "$CI_GID" -s /bin/bash ci && \
    mkdir -p /work && chown "$CI_UID:$CI_GID" /work
USER ci
