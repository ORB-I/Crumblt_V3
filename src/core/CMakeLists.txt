add_library(crumblt-core STATIC
    src/math.cpp
    src/room_state.cpp
    src/snapshot.cpp
    include/crumblt/core/math.hpp
    include/crumblt/core/room_state.hpp
    include/crumblt/core/logger.hpp
    include/crumblt/core/ecs.hpp
    include/crumblt/core/ecs/components.hpp
    include/crumblt/core/ecs/snapshot.hpp
)

target_link_libraries(crumblt-core
    PUBLIC
        EnTT::EnTT
)

target_include_directories(crumblt-core
    PUBLIC
        $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
        $<INSTALL_INTERFACE:include>
)

target_compile_features(crumblt-core PUBLIC cxx_std_20)
