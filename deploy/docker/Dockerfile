# Aster runtime image: BusyBox (musl) + static aster + aster-bench.
#
# Build: ./scripts/docker-build.sh

# syntax=docker/dockerfile:1.7

ARG BUSYBOX_IMAGE=busybox:1.37.0-musl

FROM ${BUSYBOX_IMAGE}

LABEL org.opencontainers.image.title="Aster" \
      org.opencontainers.image.description="Peer-to-peer vector database (BusyBox musl runtime)" \
      org.opencontainers.image.source="https://github.com/cenkcorapci/Aster" \
      org.opencontainers.image.licenses="AGPL-3.0"

RUN addgroup -g 1000 aster \
 && adduser -D -H -u 1000 -G aster aster \
 && mkdir -p /data /results \
 && chown aster:aster /data /results

# With the mode, since a later chmod would store the files twice.
COPY --chmod=755 aster /usr/local/bin/aster
COPY --chmod=755 aster-bench /usr/local/bin/aster-bench
COPY --chmod=755 su-exec /usr/local/sbin/su-exec
COPY --chmod=755 entrypoint.sh /entrypoint.sh

ENV ASTER_DATA_DIR=/data \
    ASTER_BIN=/usr/local/bin/aster \
    ASTER_BENCH_BIN=/usr/local/bin/aster-bench \
    ASTER_MODE=demo

VOLUME ["/data", "/results"]
WORKDIR /data

USER root
ENTRYPOINT ["/entrypoint.sh"]
CMD []
