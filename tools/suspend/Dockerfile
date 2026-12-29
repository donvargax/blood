# This tree's compiler, ready for another image to copy in place of building it. From the
# repository root:
#
#   docker build -f tools/suspend/Dockerfile -t blood-suspend .
#
# /opt/blood-suspend holds `blood`, the library pass `blood_suspend.so` beside it, `share`,
# `std-store` and `src` (std, pkg and package.blood, for a consumer that patches or vendors them).
# x86-64 Linux, LLVM 20: the pass is loaded into lld, so a consumer links with this image's LLVM.
# About 9 GiB of memory at the peak and ten minutes.
FROM ubuntu:24.04@sha256:541f4bc68ba6724c7bbf055e3f8e9fd1be134f690a5521a22e7904249ed82f09 AS llvm
RUN apt-get update && apt-get install -y --no-install-recommends ca-certificates clang-20 lld-20 libc6-dev && \
    rm -rf /var/lib/apt/lists/*
ENV PATH=/usr/lib/llvm-20/bin:$PATH

# The stock release that builds this tree.
FROM llvm AS stock
RUN apt-get update && apt-get install -y --no-install-recommends curl && mkdir /opt/stock && \
    curl -sSfL https://github.com/anomalyco/blood/releases/download/v0.0.25/blood-0.0.25-linux-x86_64.tar.gz | \
    tar -xz -C /opt/stock

FROM stock AS build
RUN apt-get install -y --no-install-recommends g++ llvm-20-dev
WORKDIR /src
COPY . .
RUN out=/opt/blood-suspend && mkdir -p $out/src && \
    BLOOD_CACHE_DIR=/tmp/cache /opt/stock/blood --db /tmp/db build -o $out/blood && \
    cp -R /opt/stock/share $out/share && \
    BLOOD_CACHE_DIR=/tmp/cache-std $out/blood build --std-store $out/std-store && \
    g++ $(llvm-config --cxxflags) -fPIC -shared -O2 -Wno-deprecated-declarations \
        -o $out/blood_suspend.so tools/suspend/pass/blood_suspend_lib.cpp && \
    cp -R std pkg package.blood $out/src/ && \
    cp LICENSE LICENSE-suspend THIRD-PARTY-NOTICES.md UNICODE-LICENSE.txt $out/

FROM llvm
LABEL org.opencontainers.image.source=https://github.com/donvargax/blood
COPY --from=build /opt/blood-suspend /opt/blood-suspend
ENV PATH=/opt/blood-suspend:$PATH
