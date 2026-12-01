# Cross toolchain: build on x86_64 Arch for the R36S (RK3326, Cortex-A35, Debian 13 / dArkOS4Clone).
# Sysroot: Debian trixie arm64 debs (+deps) unpacked into ~/r36s/lcs/sysroot (fetch.py).
set(CMAKE_SYSTEM_NAME Linux)
set(CMAKE_SYSTEM_PROCESSOR aarch64)

if(DEFINED ENV{R36S_SYSROOT})
    set(R36S_SYSROOT "$ENV{R36S_SYSROOT}")
else()
    set(R36S_SYSROOT "$ENV{HOME}/r36s-lcs/sysroot")
endif()
set(CMAKE_SYSROOT "${R36S_SYSROOT}")

set(triple aarch64-linux-gnu)
set(CMAKE_C_COMPILER clang)
set(CMAKE_CXX_COMPILER clang++)
set(CMAKE_C_COMPILER_TARGET ${triple})
set(CMAKE_CXX_COMPILER_TARGET ${triple})
set(CMAKE_AR llvm-ar)
set(CMAKE_RANLIB llvm-ranlib)

set(_flags "-mcpu=cortex-a35 -ffp-contract=off --gcc-toolchain=${R36S_SYSROOT}/usr")
set(CMAKE_C_FLAGS_INIT "${_flags}")
set(CMAKE_CXX_FLAGS_INIT "${_flags}")
set(CMAKE_EXE_LINKER_FLAGS_INIT "-fuse-ld=lld --gcc-toolchain=${R36S_SYSROOT}/usr")
set(CMAKE_SHARED_LINKER_FLAGS_INIT "-fuse-ld=lld --gcc-toolchain=${R36S_SYSROOT}/usr")

set(CMAKE_FIND_ROOT_PATH "${R36S_SYSROOT}")
set(CMAKE_FIND_ROOT_PATH_MODE_PROGRAM NEVER)
set(CMAKE_FIND_ROOT_PATH_MODE_LIBRARY ONLY)
set(CMAKE_FIND_ROOT_PATH_MODE_INCLUDE ONLY)
set(CMAKE_FIND_ROOT_PATH_MODE_PACKAGE ONLY)
set(CMAKE_LIBRARY_ARCHITECTURE ${triple})

set(ENV{PKG_CONFIG_SYSROOT_DIR} "${R36S_SYSROOT}")
set(ENV{PKG_CONFIG_LIBDIR} "${R36S_SYSROOT}/usr/lib/aarch64-linux-gnu/pkgconfig:${R36S_SYSROOT}/usr/share/pkgconfig")
set(ENV{PKG_CONFIG_PATH} "")
