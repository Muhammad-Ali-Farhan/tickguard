# Cross-compile for QNX 8.0 with q++ and LLVM libc++.
# Requires: source ~/qnx800/qnxsdp-env.sh   Select arch with -DQNX_ARCH=x86_64|aarch64le
set(CMAKE_SYSTEM_NAME QNX)
set(CMAKE_SYSTEM_VERSION 8.0.0)

if(NOT DEFINED QNX_ARCH)
  set(QNX_ARCH x86_64)
endif()
# try_compile re-reads this file without the cache, so forward QNX_ARCH explicitly.
list(APPEND CMAKE_TRY_COMPILE_PLATFORM_VARIABLES QNX_ARCH)

if(QNX_ARCH STREQUAL "x86_64")
  set(CMAKE_SYSTEM_PROCESSOR x86_64)
elseif(QNX_ARCH STREQUAL "aarch64le")
  set(CMAKE_SYSTEM_PROCESSOR aarch64)
else()
  message(FATAL_ERROR "QNX_ARCH must be x86_64 or aarch64le, got '${QNX_ARCH}'")
endif()

if(NOT DEFINED ENV{QNX_HOST} OR NOT DEFINED ENV{QNX_TARGET})
  message(FATAL_ERROR "QNX environment not set: source ~/qnx800/qnxsdp-env.sh first")
endif()

set(CMAKE_C_COMPILER   "$ENV{QNX_HOST}/usr/bin/qcc")
set(CMAKE_CXX_COMPILER "$ENV{QNX_HOST}/usr/bin/q++")
set(CMAKE_C_COMPILER_TARGET   "gcc_nto${QNX_ARCH}")
set(CMAKE_CXX_COMPILER_TARGET "gcc_nto${QNX_ARCH}_cxx")   # _cxx = libc++

set(CMAKE_FIND_ROOT_PATH "$ENV{QNX_TARGET}" "$ENV{QNX_TARGET}/${QNX_ARCH}")
set(CMAKE_FIND_ROOT_PATH_MODE_PROGRAM NEVER)
set(CMAKE_FIND_ROOT_PATH_MODE_LIBRARY ONLY)
set(CMAKE_FIND_ROOT_PATH_MODE_INCLUDE ONLY)
