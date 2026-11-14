# Cross-compile for QNX SDP 8.0 with qcc.
#
#   source ~/qnx800/qnxsdp-env.sh
#   cmake -B build-qnx -DCMAKE_TOOLCHAIN_FILE=cmake/qnx-toolchain.cmake -DQNX_ARCH=x86_64
#
# QNX_ARCH: x86_64 (QEMU x86_64) or aarch64le (QEMU aarch64, Raspberry Pi 4).

set(CMAKE_SYSTEM_NAME QNX)
set(CMAKE_SYSTEM_VERSION 8.0.0)

set(QNX_ARCH "x86_64" CACHE STRING "QNX target architecture: x86_64 or aarch64le")
set_property(CACHE QNX_ARCH PROPERTY STRINGS x86_64 aarch64le)
set(CMAKE_SYSTEM_PROCESSOR ${QNX_ARCH})

if(NOT DEFINED ENV{QNX_HOST} OR NOT DEFINED ENV{QNX_TARGET})
    message(FATAL_ERROR "QNX_HOST/QNX_TARGET not set: source qnxsdp-env.sh from your QNX SDP 8.0 installation first")
endif()

set(CMAKE_C_COMPILER $ENV{QNX_HOST}/usr/bin/qcc)
set(CMAKE_C_COMPILER_TARGET gcc_nto${QNX_ARCH})
set(CMAKE_SYSROOT $ENV{QNX_TARGET})

set(CMAKE_FIND_ROOT_PATH_MODE_PROGRAM NEVER)
set(CMAKE_FIND_ROOT_PATH_MODE_LIBRARY ONLY)
set(CMAKE_FIND_ROOT_PATH_MODE_INCLUDE ONLY)
