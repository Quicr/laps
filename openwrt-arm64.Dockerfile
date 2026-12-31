#---------------------------------------------------------------------
# Build lapsRelay for 64-bit ARM OpenWrt routers, such as the
# GL.iNet Slate 7 Pro (GL-BE10000).
#
# OpenWrt uses musl, as Alpine does. The binary is fully static, so it does not
# depend on the musl, libstdc++ or OpenSSL versions in the router's firmware.
#
# Use "make image-openwrt-arm64", which writes build-openwrt-arm64/lapsRelay
#---------------------------------------------------------------------

FROM alpine:3.20.3 AS builder

RUN apk add --no-cache alpine-sdk cmake linux-headers python3 openssl-dev openssl-libs-static file

ARG BUILD_JOBS=4

WORKDIR /ws

COPY ./cmake ./cmake
COPY ./dependencies ./dependencies
COPY ./CMakeLists.txt ./version_config.h.in ./
COPY ./src ./src

RUN cmake -S . -B build \
        -DCMAKE_POLICY_VERSION_MINIMUM=3.5 \
        -DCMAKE_BUILD_TYPE=Release \
        -DCMAKE_EXE_LINKER_FLAGS=-static \
        -DOPENSSL_USE_STATIC_LIBS=ON \
        -DBUILD_TESTING=OFF \
        -DLAPS_BUILD_TESTS=OFF \
    && cmake --build build -j "${BUILD_JOBS}" --target lapsRelay

RUN strip -o /lapsRelay build/src/lapsRelay \
    && file /lapsRelay \
    && /lapsRelay --help

FROM scratch
COPY --from=builder /lapsRelay /lapsRelay
