# SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
# Isolated Ubuntu 24.04 AOSP 16 (android16-qpr2-release) build environment for QivPlayer.
FROM ubuntu:24.04

ENV DEBIAN_FRONTEND=noninteractive \
    LANG=C.UTF-8 \
    LC_ALL=C.UTF-8 \
    USE_CCACHE=1 \
    CCACHE_EXEC=/usr/bin/ccache

RUN apt-get update && apt-get install -y --no-install-recommends \
    bc \
    bison \
    build-essential \
    ca-certificates \
    ccache \
    cpio \
    curl \
    e2fsprogs \
    erofs-utils \
    flex \
    g++-multilib \
    gcc-multilib \
    git \
    git-lfs \
    gnupg \
    gperf \
    lib32ncurses-dev \
    lib32z1-dev \
    libc6-dev-i386 \
    libgl1-mesa-dev \
    libncurses-dev \
    libncurses6 \
    libssl-dev \
    libx11-dev \
    libxml2-utils \
    lz4 \
    m4 \
    ninja-build \
    pigz \
    python-is-python3 \
    python3 \
    python3-mako \
    rsync \
    unzip \
    x11proto-core-dev \
    xsltproc \
    zip \
    zlib1g-dev \
    && rm -rf /var/lib/apt/lists/*

RUN curl -fsSL https://storage.googleapis.com/git-repo-downloads/repo -o /usr/local/bin/repo \
    && chmod 0755 /usr/local/bin/repo

WORKDIR /aosp
