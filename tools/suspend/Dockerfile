# This tree's compiler, ready for another image to copy in place of building it. From the
# repository root:
#
#   docker build -f tools/suspend/Dockerfile -t blood-suspend .
#
# /opt/blood-suspend holds `blood`, `share`,
# `std-store`, `src` (std, pkg and package.blood, for a consumer that patches or vendors them) and
# `v1/pkgs/native` (the pinned AWS-LC archive of crypto.awslc and tls.awslc: a consumer copies it to
# $BLOOD_CACHE_DIR/v1/pkgs/native to build them with no network).
# x86-64 Linux, Clang and LLD 23 (23.1.8 or later) from apt.llvm.org.
# About 9 GiB of memory at the peak and ten minutes.
FROM ubuntu:24.04@sha256:541f4bc68ba6724c7bbf055e3f8e9fd1be134f690a5521a22e7904249ed82f09 AS llvm
ADD https://apt.llvm.org/llvm-snapshot.gpg.key /usr/share/keyrings/llvm.asc
RUN chmod a+r /usr/share/keyrings/llvm.asc && \
    apt-get update && apt-get install -y --no-install-recommends ca-certificates && \
    echo 'deb [signed-by=/usr/share/keyrings/llvm.asc] https://apt.llvm.org/noble/ llvm-toolchain-noble-23 main' \
        > /etc/apt/sources.list.d/llvm23.list
# 23.1.8 is the checks' minimum too: LLVM 23.1.6 miscompiles some loops.
RUN apt-get update && apt-get install -y --no-install-recommends ca-certificates clang-23 lld-23 libc6-dev && \
    dpkg --compare-versions "$(dpkg-query -W -f='${Version}' clang-23)" ge '1:23.1.8~' && \
    rm -rf /var/lib/apt/lists/*
ENV PATH=/usr/lib/llvm-23/bin:$PATH

# The stock release that builds this tree.
FROM llvm AS stock
RUN apt-get update && apt-get install -y --no-install-recommends curl && mkdir /opt/stock && \
    curl -sSfL https://github.com/anomalyco/blood/releases/download/v0.0.28/blood-0.0.28-linux-x86_64.tar.gz | \
    tar -xz -C /opt/stock

FROM stock AS build
WORKDIR /src
COPY . .
# Stock Blood rejects std's own definitions of the two pthread mutex calls (std/rt/smlock.blood);
# this tree's compiler accepts them. So stock builds the compiler from a temporary copy with every
# pthread_ export annotation in that file removed (the function bodies stay), and that compiler builds
# the std store from the tree as it is, hooks included.
RUN cp -R /src /tmp/boot-src && sed -i '/^@c_fn("pthread_/d' /tmp/boot-src/std/rt/smlock.blood && \
    mkdir /tmp/boot && cp -R /opt/stock/share /tmp/boot/share && \
    cd /tmp/boot-src && BLOOD_CACHE_DIR=/tmp/cache-boot /opt/stock/blood --db /tmp/db-boot build -o /tmp/boot/blood && \
    rm -rf /tmp/boot-src /tmp/cache-boot /tmp/db-boot
RUN out=/opt/blood-suspend && mkdir -p $out/src && \
    cp /tmp/boot/blood $out/blood && \
    cp -R /opt/stock/share $out/share && \
    BLOOD_CACHE_DIR=/tmp/cache-std $out/blood build --std-store $out/std-store && \
    cp -R std pkg package.blood $out/src/ && \
    BLOOD_CACHE_DIR=/tmp/cache-native $out/blood pkg lock && \
    BLOOD_CACHE_DIR=/tmp/cache-native $out/blood pkg fetch && \
    mkdir -p $out/v1/pkgs && cp -R /tmp/cache-native/v1/pkgs/native $out/v1/pkgs/ && \
    chmod -R a+rX $out/v1 && \
    cp LICENSE LICENSE-suspend THIRD-PARTY-NOTICES.md UNICODE-LICENSE.txt $out/

FROM llvm
LABEL org.opencontainers.image.source=https://github.com/donvargax/blood
COPY --from=build /opt/blood-suspend /opt/blood-suspend
ENV PATH=/opt/blood-suspend:$PATH
