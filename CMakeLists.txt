cmake_minimum_required(VERSION 3.20)

project(Crumblt
    VERSION 2.0.1
    DESCRIPTION "Crumblt Spatial OS Engine"
    LANGUAGES C CXX
)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
# Verify download certificates
set(CMAKE_TLS_VERIFY ON)

# Platform: TLS is Windows SChannel and the Wasmtime fetch is Windows-only.
if(NOT WIN32)
    message(WARNING "Crumblt is currently Windows-only (SChannel TLS, Wasmtime MinGW build). Configure will likely fail on this platform; proceeding anyway.")
endif()

# Dependencies
include(FetchContent)

# 1. ENet (UDP Networking)
FetchContent_Declare(
    enet
    GIT_REPOSITORY https://github.com/lsalzman/enet.git
    GIT_TAG 5aa1b688acc939f315307eb5e59df109638dbcdd
)
FetchContent_MakeAvailable(enet)

# ENet's upstream CMakeLists doesn't set target_include_directories on the target
target_include_directories(enet PUBLIC ${enet_SOURCE_DIR}/include)

# 2. EnTT (Entity Component System)
FetchContent_Declare(
    entt
    GIT_REPOSITORY https://github.com/skypjack/entt.git
    GIT_TAG 78213075654a688e9da6bc49f7f873d25c26d12c # v3.13.2
)
FetchContent_MakeAvailable(entt)

# 3. Jolt Physics (capsule/character collision and movement)
# Use baseline x86-64 instructions and cross-platform-deterministic math so the
# server, client replay and ARM64 build agree on the same simulation results.
set(DOUBLE_PRECISION OFF CACHE BOOL "" FORCE)
set(OVERRIDE_CXX_FLAGS OFF CACHE BOOL "" FORCE)
set(CROSS_PLATFORM_DETERMINISTIC ON CACHE BOOL "" FORCE)
set(JPH_BUILD_SHARED_LIBS OFF CACHE BOOL "" FORCE)
set(INTERPROCEDURAL_OPTIMIZATION OFF CACHE BOOL "" FORCE)
set(FLOATING_POINT_EXCEPTIONS_ENABLED OFF CACHE BOOL "" FORCE)
set(CPP_EXCEPTIONS_ENABLED OFF CACHE BOOL "" FORCE)
set(CPP_RTTI_ENABLED OFF CACHE BOOL "" FORCE)
set(USE_SSE4_1 OFF CACHE BOOL "" FORCE)
set(USE_SSE4_2 OFF CACHE BOOL "" FORCE)
set(USE_AVX OFF CACHE BOOL "" FORCE)
set(USE_AVX2 OFF CACHE BOOL "" FORCE)
set(USE_AVX512 OFF CACHE BOOL "" FORCE)
set(USE_LZCNT OFF CACHE BOOL "" FORCE)
set(USE_TZCNT OFF CACHE BOOL "" FORCE)
set(USE_F16C OFF CACHE BOOL "" FORCE)
set(USE_FMADD OFF CACHE BOOL "" FORCE)
set(ENABLE_ALL_WARNINGS OFF CACHE BOOL "" FORCE)
set(GENERATE_DEBUG_SYMBOLS OFF CACHE BOOL "" FORCE)
set(DEBUG_RENDERER_IN_DEBUG_AND_RELEASE OFF CACHE BOOL "" FORCE)
set(DEBUG_RENDERER_IN_DISTRIBUTION OFF CACHE BOOL "" FORCE)
set(PROFILER_IN_DEBUG_AND_RELEASE OFF CACHE BOOL "" FORCE)
set(PROFILER_IN_DISTRIBUTION OFF CACHE BOOL "" FORCE)
set(ENABLE_OBJECT_STREAM OFF CACHE BOOL "" FORCE)
set(ENABLE_INSTALL OFF CACHE BOOL "" FORCE)
set(JPH_USE_DX12 OFF CACHE BOOL "" FORCE)
set(JPH_USE_VK OFF CACHE BOOL "" FORCE)
set(JPH_USE_MTL OFF CACHE BOOL "" FORCE)
set(JPH_USE_CPU_COMPUTE OFF CACHE BOOL "" FORCE)
set(USE_STATIC_MSVC_RUNTIME_LIBRARY OFF CACHE BOOL "" FORCE)

FetchContent_Declare(
    jolt
    GIT_REPOSITORY https://github.com/jrouwe/JoltPhysics.git
    GIT_TAG cf16769bb0ede9c45d57d06068ff0689e9702f5c # v5.7.0
    GIT_SHALLOW TRUE
    GIT_PROGRESS TRUE
    SOURCE_SUBDIR Build
)
FetchContent_MakeAvailable(jolt)

# 4. Wasmtime (WebAssembly Host Engine & Sandbox)
# Windows selection matches the toolchain that links it:
# - ARM64 uses the v52 aarch64 Windows C API package (LLVM import lib).
# - MSVC (e.g. CI) uses the official v25 x86_64 Windows C API package, not the
#   MinGW import archive.
# - MinGW x86_64 uses the v25 MinGW C API package.
if(WIN32)
    if(CMAKE_SYSTEM_PROCESSOR MATCHES "^(aarch64|arm64|ARM64)$")
        FetchContent_Declare(
            wasmtime_bin
            URL https://github.com/bytecodealliance/wasmtime/releases/download/v52.0.1/wasmtime-v52.0.1-aarch64-windows-c-api.zip
            URL_HASH SHA256=9D9EC846D20109CB2C9DD39A209FCE16BB98991B063673D831B8B83E093D7C66
            DOWNLOAD_EXTRACT_TIMESTAMP TRUE
        )
        FetchContent_MakeAvailable(wasmtime_bin)

        add_library(wasmtime INTERFACE)
        target_include_directories(wasmtime INTERFACE ${wasmtime_bin_SOURCE_DIR}/include)
        target_link_libraries(wasmtime INTERFACE
            ${wasmtime_bin_SOURCE_DIR}/lib/wasmtime.dll.lib
            ws2_32
            advapi32
            userenv
            bcrypt
            ntdll
        )
    elseif(MSVC)
        FetchContent_Declare(
            wasmtime_bin
            URL https://github.com/bytecodealliance/wasmtime/releases/download/v25.0.0/wasmtime-v25.0.0-x86_64-windows-c-api.zip
            URL_HASH SHA256=870788D74A5B779BA6C3338BEF82F814FE2CBAFE23E24311572A1DAA79365080
            DOWNLOAD_EXTRACT_TIMESTAMP TRUE
        )
        FetchContent_MakeAvailable(wasmtime_bin)

        add_library(wasmtime INTERFACE)
        target_include_directories(wasmtime INTERFACE ${wasmtime_bin_SOURCE_DIR}/include)
        target_link_libraries(wasmtime INTERFACE
            ${wasmtime_bin_SOURCE_DIR}/lib/wasmtime.dll.lib
            ws2_32
            advapi32
            userenv
            bcrypt
            ntdll
        )
    else()
        FetchContent_Declare(
            wasmtime_bin
            URL https://github.com/bytecodealliance/wasmtime/releases/download/v25.0.0/wasmtime-v25.0.0-x86_64-mingw-c-api.zip
            URL_HASH SHA256=3730DB3AB5899FA5A20141FC1A455F2C15B051464B6723893B35264D94DB2485
            DOWNLOAD_EXTRACT_TIMESTAMP TRUE
        )
        FetchContent_MakeAvailable(wasmtime_bin)

        add_library(wasmtime INTERFACE)
        target_include_directories(wasmtime INTERFACE ${wasmtime_bin_SOURCE_DIR}/include)
        target_link_libraries(wasmtime INTERFACE
            ${wasmtime_bin_SOURCE_DIR}/lib/libwasmtime.dll.a
            ws2_32
            advapi32
            userenv
            bcrypt
            ntdll
        )
    endif()
endif()

# 5. SDL3 (Windowing, Input & OpenGL Context)
set(SDL_TESTS OFF CACHE BOOL "" FORCE)
set(SDL_TEST_LIBRARY OFF CACHE BOOL "" FORCE)
set(SDL_EXAMPLES OFF CACHE BOOL "" FORCE)
set(SDL_DISABLE_INSTALL ON CACHE BOOL "" FORCE)

FetchContent_Declare(
    SDL3
    URL https://github.com/libsdl-org/SDL/releases/download/release-3.2.4/SDL3-3.2.4.zip
    URL_HASH SHA256=369C242D44BA0647873A8981CB071EE82C51D45F91F449BEE97171BFAD98422B
    DOWNLOAD_EXTRACT_TIMESTAMP TRUE
)
FetchContent_MakeAvailable(SDL3)

find_package(OpenGL REQUIRED)

# Copy wasmtime.dll to binary output directory on build
if(WIN32)
    add_custom_target(copy_wasmtime_dll ALL
        COMMAND ${CMAKE_COMMAND} -E copy_if_different
            ${wasmtime_bin_SOURCE_DIR}/lib/wasmtime.dll
            ${CMAKE_BINARY_DIR}/src/server/wasmtime.dll
        COMMAND ${CMAKE_COMMAND} -E copy_if_different
            ${wasmtime_bin_SOURCE_DIR}/lib/wasmtime.dll
            ${CMAKE_BINARY_DIR}/src/client/wasmtime.dll
        COMMAND ${CMAKE_COMMAND} -E copy_if_different
            ${wasmtime_bin_SOURCE_DIR}/lib/wasmtime.dll
            ${CMAKE_BINARY_DIR}/src/studio/wasmtime.dll
        COMMENT "Copying wasmtime.dll to output directories..."
    )
endif()

# ---- Build hardening ----
option(CRUMBLT_WARNINGS_AS_ERRORS "Treat warnings as errors" OFF)
option(CRUMBLT_SANITIZERS "Enable ASan+UBSan (GNU/Clang Debug)" OFF)
option(CRUMBLT_ALLOW_PLAINTEXT_REMOTE "Allow http/ws to non-loopback hosts (dev only)" OFF)
option(CRUMBLT_BUILD_TESTS "Build unit tests" ON)
# Qt 6 Widgets is required for the Studio and Client UIs.
find_package(Qt6 6.5 REQUIRED COMPONENTS Widgets OpenGLWidgets OpenGL)
message(STATUS "Crumblt UI: Qt ${Qt6_VERSION} Widgets (${Qt6_DIR})")

function(crumblt_apply_warnings target)
    if(MSVC)
        target_compile_options(${target} PRIVATE /W4)
        if(CRUMBLT_WARNINGS_AS_ERRORS)
            target_compile_options(${target} PRIVATE /WX)
        endif()
    elseif(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
        target_compile_options(${target} PRIVATE -Wall -Wextra -Wpedantic)
        if(CRUMBLT_WARNINGS_AS_ERRORS)
            target_compile_options(${target} PRIVATE -Werror)
        endif()
    endif()
endfunction()

if(CRUMBLT_SANITIZERS AND CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    add_compile_options(-fsanitize=address,undefined -fno-omit-frame-pointer)
    add_link_options(-fsanitize=address,undefined)
endif()

# Shared Core Library (Math, utilities)
add_subdirectory(third_party/luau)
add_subdirectory(src/core)

# Headless Server Target
add_subdirectory(src/server)

# Client Target
add_subdirectory(src/client)

# Studio Target
add_subdirectory(src/studio)

# Room Supervisor Target
add_subdirectory(src/supervisor)

# Launcher Targets (client + studio updaters)
add_subdirectory(src/launcher)

if(CRUMBLT_BUILD_TESTS)
    enable_testing()
    add_subdirectory(tests)
endif()

# ---- Install ----
include(GNUInstallDirs)
if(TARGET crumblt-client)
    install(TARGETS crumblt-server crumblt-supervisor crumblt-client
        RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR})
endif()
if(TARGET crumblt-studio)
    install(TARGETS crumblt-studio RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR})
endif()
if(WIN32 AND TARGET copy_wasmtime_dll)
    install(FILES ${wasmtime_bin_SOURCE_DIR}/lib/wasmtime.dll DESTINATION ${CMAKE_INSTALL_BINDIR})
endif()
install(FILES ${CMAKE_CURRENT_SOURCE_DIR}/README.md ${CMAKE_CURRENT_SOURCE_DIR}/LICENSE DESTINATION ${CMAKE_INSTALL_DATADIR}/doc/crumblt)
