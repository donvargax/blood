# Builds and runs probe/ inside a live-edit image, as a consumer with no network would (see
# tools/live-edit/README.md). From the repository root:
#
#   docker build --network none --build-arg IMAGE=ghcr.io/donvargax/blood-live-edit:COMMIT tools/live-edit/offline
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
