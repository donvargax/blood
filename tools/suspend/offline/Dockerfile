# Builds and runs probe/ inside a suspend image, as a consumer with no network would (see the
# README's "Image"). From the repository root:
#
#   docker build --network none --build-arg IMAGE=ghcr.io/donvargax/blood-suspend:COMMIT tools/suspend/offline
ARG IMAGE
FROM ${IMAGE}
ENV BLOOD_CACHE_DIR=/tmp/blood-cache
COPY probe /app/probe
COPY workspace.blood /app/
WORKDIR /app
RUN mkdir -p $BLOOD_CACHE_DIR/v1/pkgs && cp -R /opt/blood-suspend/v1/pkgs/native $BLOOD_CACHE_DIR/v1/pkgs/ && \
    cp -R /opt/blood-suspend/src/pkg/crypto /opt/blood-suspend/src/pkg/tls /opt/blood-suspend/src/pkg/verify . && \
    blood build probe.main -o /tmp/probe && /tmp/probe && \
    ! ldd /tmp/probe | grep -E 'libcrypto|libssl' && echo "HMAC and TLS client passed"
