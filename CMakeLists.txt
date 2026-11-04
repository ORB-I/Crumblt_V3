cmake_minimum_required(VERSION 3.20)

project(Crumblt
    VERSION 1.1.0
    DESCRIPTION "Crumblt Spatial OS Engine"
    LANGUAGES C CXX
)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_TLS_VERIFY OFF)

# Dependencies
include(FetchContent)

# 1. ENet (UDP Networking)
FetchContent_Declare(
    enet
    GIT_REPOSITORY https://github.com/lsalzman/enet.git
    GIT_TAG master
)
FetchContent_MakeAvailable(enet)

# ENet's upstream CMakeLists doesn't set target_include_directories on the target
target_include_directories(enet PUBLIC ${enet_SOURCE_DIR}/include)

# 2. EnTT (Entity Component System)
FetchContent_Declare(
    entt
    GIT_REPOSITORY https://github.com/skypjack/entt.git
    GIT_TAG v3.13.2
)
FetchContent_MakeAvailable(entt)

# 3. Wasmtime (WebAssembly Host Engine & Sandbox)
if(WIN32)
    FetchContent_Declare(
        wasmtime_bin
        URL https://github.com/bytecodealliance/wasmtime/releases/download/v25.0.0/wasmtime-v25.0.0-x86_64-mingw-c-api.zip
        TLS_VERIFY OFF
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

# 4. SDL3 (Windowing, Input & OpenGL Context)
set(SDL_TESTS OFF CACHE BOOL "" FORCE)
set(SDL_TEST_LIBRARY OFF CACHE BOOL "" FORCE)
set(SDL_EXAMPLES OFF CACHE BOOL "" FORCE)
set(SDL_DISABLE_INSTALL ON CACHE BOOL "" FORCE)

FetchContent_Declare(
    SDL3
    URL https://github.com/libsdl-org/SDL/releases/download/release-3.2.4/SDL3-3.2.4.zip
    TLS_VERIFY OFF
    DOWNLOAD_EXTRACT_TIMESTAMP TRUE
)
FetchContent_MakeAvailable(SDL3)

# 5. Dear ImGui (Docking Branch)
FetchContent_Declare(
    imgui
    GIT_REPOSITORY https://github.com/ocornut/imgui.git
    GIT_TAG docking
    GIT_SHALLOW TRUE
    GIT_PROGRESS TRUE
)
FetchContent_MakeAvailable(imgui)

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

# Shared Core Library (Math, utilities)
add_subdirectory(src/core)

# Headless Server Target
add_subdirectory(src/server)

# Client Target
add_subdirectory(src/client)

# Studio Target
add_subdirectory(src/studio)
