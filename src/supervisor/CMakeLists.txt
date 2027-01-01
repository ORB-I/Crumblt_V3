# Supervisor core library (everything except main.cpp) so tests can
# instantiate and exercise the real HTTP/auth/room routes on loopback.
add_library(crumblt-supervisor-lib STATIC
    src/http_server.cpp
    src/http_server_parse.cpp
    src/http_server.hpp
    src/process.cpp
    src/supervisor_main_helpers.cpp
    src/supervisor_app.cpp
    src/tunnel.cpp
    src/tunnel.hpp
    src/process.hpp
)
target_include_directories(crumblt-supervisor-lib PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(crumblt-supervisor-lib PUBLIC crumblt-core)
if(WIN32)
    target_link_libraries(crumblt-supervisor-lib PUBLIC ws2_32 winmm bcrypt)
endif()
target_compile_features(crumblt-supervisor-lib PUBLIC cxx_std_20)
crumblt_apply_warnings(crumblt-supervisor-lib)

add_executable(crumblt-supervisor
    src/main.cpp
)
target_link_libraries(crumblt-supervisor PRIVATE crumblt-supervisor-lib)
target_compile_features(crumblt-supervisor PRIVATE cxx_std_20)
crumblt_apply_warnings(crumblt-supervisor)
