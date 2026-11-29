# Native ARMv7 musl tools: static radio binaries, firmware extraction and Python checks.
FROM --platform=linux/arm/v7 alpine:3.20
RUN apk add --no-cache bash build-base linux-headers pkgconf perl curl tar xz bzip2 lzop e2fsprogs-extra \
    python3 rust cargo libnl3-dev libnl3-static openssl-dev openssl-libs-static
