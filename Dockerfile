FROM --platform=linux/arm64 ubuntu:24.04

ENV DEBIAN_FRONTEND=noninteractive

RUN apt-get update && apt-get install -y --no-install-recommends \
    build-essential \
    gcc-arm-linux-gnueabi \
    g++-arm-linux-gnueabi \
    bc \
    bison \
    flex \
    libssl-dev \
    cpio \
    unzip \
    rsync \
    git \
    wget \
    curl \
    ca-certificates \
    python3 \
    python3-dev \
    libncurses-dev \
    lzma \
    xz-utils \
    file \
    patch \
    perl \
    gawk \
    pkg-config \
    cmake \
    kmod \
    sudo \
    locales \
    && rm -rf /var/lib/apt/lists/* \
    && locale-gen en_US.UTF-8

ENV LANG=en_US.UTF-8
ENV LC_ALL=en_US.UTF-8

# Ubuntu 24.04 ships with uid 1000 user 'ubuntu'; ensure /workspace exists and is writable
RUN mkdir -p /workspace && chown -R ubuntu:ubuntu /workspace

WORKDIR /workspace
CMD ["sleep", "infinity"]
