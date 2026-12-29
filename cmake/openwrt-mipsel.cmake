# CMake toolchain for OpenWrt mipsel_24kc (MediaTek MT7621). See openwrt.Dockerfile.
set(CMAKE_SYSTEM_NAME Linux)
set(CMAKE_SYSTEM_PROCESSOR mipsel)

set(CMAKE_C_COMPILER mipsel-openwrt-linux-musl-gcc)
set(CMAKE_CXX_COMPILER mipsel-openwrt-linux-musl-g++)

set(CMAKE_C_FLAGS_INIT "-mips32r2 -mtune=24kc -msoft-float")
set(CMAKE_CXX_FLAGS_INIT "-mips32r2 -mtune=24kc -msoft-float")
set(CMAKE_EXE_LINKER_FLAGS_INIT "-static")

# 32-bit MIPS has no 64-bit atomic instructions, so these come from libatomic.
set(CMAKE_C_STANDARD_LIBRARIES "-latomic")
# OpenWrt's GCC specs leave libgcc_eh (exception unwinding) out of static links.
set(CMAKE_CXX_STANDARD_LIBRARIES "-latomic -lgcc_eh")

set(CMAKE_FIND_ROOT_PATH /opt/openwrt/toolchain /opt/openssl)
set(CMAKE_FIND_ROOT_PATH_MODE_PROGRAM NEVER)
set(CMAKE_FIND_ROOT_PATH_MODE_LIBRARY BOTH)
set(CMAKE_FIND_ROOT_PATH_MODE_INCLUDE BOTH)
