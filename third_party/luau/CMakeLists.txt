# Pinned Luau 0.641 (vendored source, no network fetch at configure time).
file(GLOB LUAU_VM_SOURCES ${CMAKE_CURRENT_SOURCE_DIR}/VM/src/*.cpp)
file(GLOB LUAU_COMPILER_SOURCES ${CMAKE_CURRENT_SOURCE_DIR}/Compiler/src/*.cpp)
file(GLOB LUAU_AST_SOURCES ${CMAKE_CURRENT_SOURCE_DIR}/Ast/src/*.cpp)
add_library(crumblt-luau STATIC ${LUAU_VM_SOURCES} ${LUAU_COMPILER_SOURCES} ${LUAU_AST_SOURCES})
target_include_directories(crumblt-luau PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}/Common/include
    ${CMAKE_CURRENT_SOURCE_DIR}/VM/include
    ${CMAKE_CURRENT_SOURCE_DIR}/Compiler/include
    ${CMAKE_CURRENT_SOURCE_DIR}/Ast/include)
target_compile_features(crumblt-luau PUBLIC cxx_std_17)
# Luau sources are upstream C++17; keep our warning policy for our files only.
set_target_properties(crumblt-luau PROPERTIES CXX_VISIBILITY_PRESET hidden)
# llvm-mingw's libc++ does not include <cstdlib> transitively through Luau's
# headers, so malloc/abs/atoi need to be declared explicitly for that toolchain.
if(CMAKE_CXX_COMPILER_ID MATCHES "Clang" AND NOT MSVC)
    target_compile_options(crumblt-luau PRIVATE -include cstdlib)
endif()
