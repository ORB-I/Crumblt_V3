# Cross-compile Crumblt for Windows on ARM (aarch64-w64-mingw32) from an x64 host
# using llvm-mingw (https://github.com/mstorsjo/llvm-mingw).
#
# Usage (PowerShell):
#   $env:LLVM_MINGW_ROOT = 'C:/path/to/llvm-mingw'
#   cmake -S . -B build/arm64 -G Ninja \
#     "-DCMAKE_TOOLCHAIN_FILE=cmake/toolchains/llvm-mingw-aarch64.cmake" \
#     "-DCMAKE_BUILD_TYPE=Release" "-DCRUMBLT_BUILD_TESTS=OFF"
#
# NOTE: Qt 6 is required; point CMAKE_PREFIX_PATH at an aarch64 Qt 6 kit for
# the target platform (or configure with CMAKE_FIND_ROOT_PATH_MODE_PACKAGE BOTH
# and an x64 kit for testing only).
#
# LLVM_MINGW_ROOT must point at the unpacked x86_64-host llvm-mingw directory
# that contains bin/, include/ and the aarch64-w64-mingw32 sysroot. Use the
# environment variable (not just -D): CMake's compiler test sub-builds read the
# toolchain file too and do not inherit arbitrary cache variables.

set(CMAKE_SYSTEM_NAME Windows)
set(CMAKE_SYSTEM_PROCESSOR aarch64)

if(NOT LLVM_MINGW_ROOT)
    if(DEFINED ENV{LLVM_MINGW_ROOT} AND NOT "$ENV{LLVM_MINGW_ROOT}" STREQUAL "")
        set(LLVM_MINGW_ROOT "$ENV{LLVM_MINGW_ROOT}")
    else()
        message(FATAL_ERROR "Set LLVM_MINGW_ROOT to the unpacked x86_64-host llvm-mingw directory.")
    endif()
endif()
file(TO_CMAKE_PATH "${LLVM_MINGW_ROOT}" LLVM_MINGW_ROOT)

set(_crumblt_triple aarch64-w64-mingw32)
set(CMAKE_C_COMPILER "${LLVM_MINGW_ROOT}/bin/${_crumblt_triple}-clang.exe")
set(CMAKE_CXX_COMPILER "${LLVM_MINGW_ROOT}/bin/${_crumblt_triple}-clang++.exe")
set(CMAKE_RC_COMPILER "${LLVM_MINGW_ROOT}/bin/${_crumblt_triple}-windres.exe")
set(CMAKE_AR "${LLVM_MINGW_ROOT}/bin/${_crumblt_triple}-ar.exe" CACHE FILEPATH "" FORCE)
set(CMAKE_RANLIB "${LLVM_MINGW_ROOT}/bin/${_crumblt_triple}-ranlib.exe" CACHE FILEPATH "" FORCE)

# Link the C/C++ runtime statically so the ARM64 executables do not depend on
# llvm-mingw's libc++.dll/libunwind.dll (ARM64X hybrids that may not load on
# older Windows-on-ARM installs). SDL3 and wasmtime stay as dynamic DLLs and
# are bundled next to the executables.
set(CMAKE_EXE_LINKER_FLAGS_INIT "-static")

set(CMAKE_FIND_ROOT_PATH "${LLVM_MINGW_ROOT}/${_crumblt_triple}")
set(CMAKE_FIND_ROOT_PATH_MODE_PROGRAM NEVER)
set(CMAKE_FIND_ROOT_PATH_MODE_LIBRARY ONLY)
set(CMAKE_FIND_ROOT_PATH_MODE_INCLUDE ONLY)
set(CMAKE_FIND_ROOT_PATH_MODE_PACKAGE ONLY)
