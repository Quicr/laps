#---------------------------------------------------------------------
# Cross-compile lapsRelay for OpenWrt routers with a MediaTek MT7621
# (mipsel_24kc, soft float), such as the GL.iNet Mango 2 (GL-MG1300).
#
# The binary is fully static, so it does not depend on the musl, libstdc++
# or OpenSSL versions in the router's firmware.
#
# Use "make image-openwrt-mt7621", which writes build-openwrt-mt7621/lapsRelay
#---------------------------------------------------------------------

# OpenWrt only publishes x86_64 toolchains
FROM --platform=linux/amd64 debian:13-slim AS builder

RUN apt-get update && apt-get install -y --no-install-recommends \
    make cmake git ca-certificates curl perl python3 xz-utils zstd file qemu-user-static

ARG OPENWRT_VERSION=24.10.5
ARG TOOLCHAIN_SHA256=28dab135db783d3f7ce27c4619a5eed74743d27c4d1244a40ced40df4c78110e
ARG OPENSSL_VERSION=3.5.5
ARG OPENSSL_SHA256=b28c91532a8b65a1f983b4c28b7488174e4a01008e29ce8e69bd789f28bc2a89
ARG BUILD_JOBS=4

# Toolchain
WORKDIR /opt/openwrt
RUN curl -fsSL -o /tmp/toolchain.tar.zst \
        "https://downloads.openwrt.org/releases/${OPENWRT_VERSION}/targets/ramips/mt7621/openwrt-toolchain-${OPENWRT_VERSION}-ramips-mt7621_gcc-13.3.0_musl.Linux-x86_64.tar.zst" \
    && echo "${TOOLCHAIN_SHA256}  /tmp/toolchain.tar.zst" | sha256sum -c - \
    && tar --zstd -xf /tmp/toolchain.tar.zst --strip-components=1 \
    && mv toolchain-* toolchain \
    && rm /tmp/toolchain.tar.zst

ENV STAGING_DIR=/opt/openwrt/toolchain
ENV PATH="/opt/openwrt/toolchain/bin:${PATH}"
ENV TARGET_FLAGS="-mips32r2 -mtune=24kc -msoft-float"

# OpenSSL (static)
WORKDIR /tmp/openssl
RUN curl -fsSL -o /tmp/openssl.tar.gz \
        "https://github.com/openssl/openssl/releases/download/openssl-${OPENSSL_VERSION}/openssl-${OPENSSL_VERSION}.tar.gz" \
    && echo "${OPENSSL_SHA256}  /tmp/openssl.tar.gz" | sha256sum -c - \
    && tar -xf /tmp/openssl.tar.gz --strip-components=1 \
    && ./Configure linux-mips32 --cross-compile-prefix=mipsel-openwrt-linux-musl- \
        --prefix=/opt/openssl --libdir=lib --openssldir=/etc/ssl \
        no-shared no-async no-tests no-apps no-docs no-engine no-legacy \
        ${TARGET_FLAGS} -O2 -latomic \
    && make -j"${BUILD_JOBS}" build_libs \
    && make install_dev

# laps
WORKDIR /ws

COPY ./cmake ./cmake
COPY ./dependencies ./dependencies
COPY ./CMakeLists.txt ./version_config.h.in ./
COPY ./src ./src

RUN cmake -S . -B build \
        -DCMAKE_TOOLCHAIN_FILE=/ws/cmake/openwrt-mipsel.cmake \
        -DCMAKE_POLICY_VERSION_MINIMUM=3.5 \
        -DCMAKE_BUILD_TYPE=Release \
        -DOPENSSL_ROOT_DIR=/opt/openssl \
        -DOPENSSL_USE_STATIC_LIBS=ON \
        -DBUILD_TESTING=OFF \
        -DLAPS_BUILD_TESTS=OFF \
    && cmake --build build -j "${BUILD_JOBS}" --target lapsRelay

RUN mipsel-openwrt-linux-musl-strip -o /lapsRelay build/src/lapsRelay \
    && file /lapsRelay \
    && qemu-mipsel-static /lapsRelay --help

FROM scratch
COPY --from=builder /lapsRelay /lapsRelay
